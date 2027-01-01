#include "Lighting/StaticLocalShadowCache.h"

#include "Render/Lighting/LocalShadowAtlas.h"
#include "Render/Renderer/RenderScene.h"
#include "RenderContracts/RenderWorkBudget.h"
#include "Resources/RenderRetirementQueue.h"
#include "Resources/RenderSubmissionTracker.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <utility>

namespace RVX
{
namespace
{
    // Retained by the physical execution as well as the cache. Failed queue
    // admission, graph abandonment and teardown cannot separate texture and charge.
    struct ShadowAllocation final : RefCounted
    {
        std::shared_ptr<RenderWorkLease> lease = std::make_shared<RenderWorkLease>();
        RHITextureRef texture;
        uint64 bytes = 0;
    };

    // Telemetry only. An unrelated or previous Graphics submission cannot
    // qualify the current graph, even if its fence has already completed.
    struct ShadowSubmission final : IRenderGraphExecutionTerminalObserver
    {
        GPUCompletionToken token{};
        std::atomic<bool> submitted{false};
        std::atomic<bool> rejected{false};

        void OnRenderGraphSubmitted(const GPUCompletionToken& actual) noexcept override
        {
            token = actual;
            submitted.store(true, std::memory_order_release);
        }
        void OnRenderGraphAborted() noexcept override { rejected.store(true, std::memory_order_release); }
        void OnRenderGraphDeviceLost() noexcept override { rejected.store(true, std::memory_order_release); }
        void OnRenderGraphRetired() noexcept override {}

        bool Matches(const GPUCompletionToken& completion, const RenderSubmissionTracker& tracker,
                     uint64 baseline) const
        {
            if (!submitted.load(std::memory_order_acquire) || rejected.load(std::memory_order_acquire) ||
                !completion.count || completion.count != token.count ||
                tracker.Query(completion) == GPUCompletionStatus::Lost)
                return false;
            bool graphics = false;
            for (uint8 i = 0; i < completion.count; ++i)
            {
                const auto p = completion.points[i];
                if (p != token.points[i] || p.value != tracker.GetLastSubmittedValue(p.domain))
                    return false;
                if (p.domain == GPUQueueDomain::Graphics) graphics = p.value > baseline;
            }
            return graphics;
        }
    };

    bool MatchesTexture(const RHITexture& texture, const RHITextureDesc& desc)
    {
        return texture.GetResourceInstanceId().IsValid() && texture.GetWidth() == desc.width &&
            texture.GetHeight() == desc.height && texture.GetArraySize() == desc.arraySize &&
            texture.GetDepth() == 1 && texture.GetMipLevels() == 1 &&
            texture.GetSampleCount() == RHISampleCount::Count1 &&
            texture.GetDimension() == RHITextureDimension::Texture2D &&
            texture.GetFormat() == RHIFormat::D32_FLOAT && texture.GetUsage() == desc.usage;
    }
}

struct StaticLocalShadowCache::Impl
{
    struct Slot
    {
        Ref<ShadowAllocation> owner;
        StaticLocalShadowKey key;
        // All uninitialized RenderScenes expose the same static empty table.
        std::shared_ptr<const RenderScene> emptyOwner;
        RenderFrameIdentity frame{};
        RenderViewIdentity view{};
        uint64 generation = 0;
        uint64 sourceFrame = 0;
        GPUCompletionToken lastUse{};
        std::shared_ptr<ShadowSubmission> receipt;

        bool Matches(const LocalShadowAtlasPlan& plan, const StaticLocalShadowKey& current) const
        {
            const auto& next = plan.GetFrameIdentity();
            return owner && owner->lease->IsValid() && sourceFrame && sourceFrame < next.frameSequence &&
                frame.sceneRevision == next.sceneRevision && frame.surfaceGeneration == next.surfaceGeneration &&
                frame.configurationRevision == next.configurationRevision && view == plan.GetViewIdentity() &&
                generation == plan.GetAtlasGeneration() && key.digest == current.digest && key.objects &&
                &key.objects->GetObjects() == &current.objects->GetObjects() &&
                (!emptyOwner || emptyOwner == current.objects) &&
                MatchesTexture(*owner->texture, plan.GetTextureContract().descriptor);
        }
    };

    enum class Phase : uint8 { Idle, Acquired, Recorded, Submitted };
    IRHIDevice& device;
    RenderSubmissionTracker& tracker;
    RenderRetirementQueue& retirement;
    std::shared_ptr<RenderWorkBudget> budget;
    const uint64 epoch;
    const uint32 capacity;
    std::array<Slot, RVX_MAX_FRAME_COUNT> slots{};
    Phase phase = Phase::Idle;
    uint32 active = 0;
    uint64 lastFrame = 0;
    uint64 lastGraph = 0;
    uint64 lastGeneration = 0;
    uint64 baseline = 0;
    size_t firstPass = 0;
    std::shared_ptr<const StaticLocalShadowBinding> binding;

    Impl(IRHIDevice& d, RenderSubmissionTracker& t, RenderRetirementQueue& r,
         std::shared_ptr<RenderWorkBudget> b, uint32 count)
        : device(d), tracker(t), retirement(r), budget(std::move(b)),
          epoch(budget ? budget->GetSnapshot().epoch : 0),
          capacity(count <= RVX_MAX_FRAME_COUNT ? count : 0) {}

    bool Available() const
    {
        if (!capacity || !budget || device.QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready ||
            tracker.GetTopology().completionMode != RHIQueueCompletionMode::NativeTimeline)
            return false;
        const auto snapshot = budget->GetSnapshot();
        uint64 room = snapshot.limits.device;
        for (uint64 bytes : {snapshot.used.resident, snapshot.used.retiring, snapshot.used.staging})
        {
            if (bytes > room) return false;
            room -= bytes;
        }
        return snapshot.epoch == epoch;
    }

    void Retire(Slot& slot, bool lost = false) noexcept
    {
        if (slot.owner && !lost)
        {
            if (slot.receipt && slot.receipt->submitted.load(std::memory_order_acquire))
                slot.lastUse = slot.receipt->token;
            const auto& owner = slot.owner;
            if (owner->lease->IsValid())
                static_cast<void>(owner->lease->TryResize({.retiring = owner->bytes}));
            if (slot.lastUse.count && tracker.Query(slot.lastUse) == GPUCompletionStatus::Pending)
            {
                // The graph also owns the allocation through retirement. If the
                // queue is unavailable, that reference still protects the lease.
                static_cast<void>(retirement.Enqueue({slot.lastUse, Ref<RefCounted>(owner),
                                                      owner->bytes, owner->lease}));
            }
        }
        slot = {};
    }

    void Clear(bool lost = false) noexcept
    {
        binding.reset();
        phase = Phase::Idle;
        for (auto& slot : slots) Retire(slot, lost);
    }

    Ref<ShadowAllocation> Allocate(const LocalShadowAtlasTextureContract& contract)
    {
        const auto& desc = contract.descriptor;
        const uint64 bytes = (std::max)(contract.estimatedAllocationBytes,
                                       device.GetTextureMemoryRequirements(desc).size);
        if (!bytes || bytes == (std::numeric_limits<uint64>::max)()) return {};
        Ref<ShadowAllocation> owner(new ShadowAllocation);
        owner->bytes = bytes;
        if (budget->TryAcquire(RenderWorkClass::Shadow, {.resident = bytes}, *owner->lease) !=
                RenderBudgetResult::Accepted || !Available())
            return {};
        owner->texture = device.CreateTexture(desc);
        if (!owner->texture || !MatchesTexture(*owner->texture, desc) || !owner->lease->IsValid())
            return {};
        for (const auto& slot : slots)
            if (slot.owner && slot.owner->texture->GetResourceInstanceId() ==
                              owner->texture->GetResourceInstanceId())
                return {};
        return owner;
    }
};

StaticLocalShadowCache::StaticLocalShadowCache(IRHIDevice& device, RenderSubmissionTracker& tracker,
    RenderRetirementQueue& retirement, std::shared_ptr<RenderWorkBudget> budget, uint32 slotCount)
    : m_impl(std::make_unique<Impl>(device, tracker, retirement, std::move(budget), slotCount)) {}

StaticLocalShadowCache::~StaticLocalShadowCache()
{
    Shutdown(false);
}

std::shared_ptr<const StaticLocalShadowBinding> StaticLocalShadowCache::Acquire(
    RenderGraph& graph, const LocalShadowAtlasPlan& plan, uint64 frame, uint32 frameSlot,
    const StaticLocalShadowKey& key)
{
    if (!m_impl || frameSlot >= m_impl->capacity) return {};
    auto& cache = *m_impl;
    const uint64 graphId = graph.GetGraphIdentity();
    const uint64 recording = graph.GetRecordingGeneration();
    if (cache.phase != Impl::Phase::Idle || !graphId || !recording ||
        (graphId == cache.lastGraph && recording == cache.lastGeneration) || frame <= cache.lastFrame)
        return {};

    const auto& contract = plan.GetTextureContract();
    if (!cache.Available() || !plan.IsValid() || plan.GetFrameIdentity().frameSequence != frame ||
        !key.objects || key.digest == Hash::SHA256Digest{} || !contract.textureRequired ||
        contract.pageCapacity < 2 || plan.GetPages().size() != contract.pageCapacity ||
        contract.pageCapacity > cache.device.GetCapabilities().maxTextureArrayLayers ||
        contract.pageResolution > cache.device.GetCapabilities().maxTextureSize2D)
    {
        cache.Clear();
        return {};
    }

    try
    {
        // The RHI can rotate at a different cadence from RenderContext.
        // Even the synchronized slot must prove completion of its last use.
        cache.active = frameSlot;
        auto& slot = cache.slots[cache.active];
        if (slot.owner)
        {
            const auto status = cache.tracker.Query(slot.lastUse);
            if (status == GPUCompletionStatus::Pending)
            {
                if (!slot.Matches(plan, key)) cache.Clear();
                return {};
            }
            if (status != GPUCompletionStatus::Completed || !slot.lastUse.count ||
                !slot.receipt || slot.receipt->rejected.load(std::memory_order_acquire))
            {
                cache.Clear();
                return {};
            }
        }
        // Invalidate the complete cohort on a cut, owner change or new key.
        // No old slot can be resurrected by switching A -> B -> A.
        for (const auto& prior : cache.slots)
        {
            if (prior.owner && !prior.Matches(plan, key))
            {
                cache.Clear();
                break;
            }
        }
        const bool reuse = slot.owner.Get() != nullptr;
        if (!reuse)
        {
            auto frozen = std::make_shared<const RenderScene>(key.objects->CaptureDrawObjects());
            if (&frozen->GetObjects() != &key.objects->GetObjects()) return {};
            slot.owner = cache.Allocate(contract);
            if (!slot.owner) return {};
            if (frozen->GetObjects().empty()) slot.emptyOwner = key.objects;
            slot.key = {key.digest, std::move(frozen)};
            slot.generation = plan.GetAtlasGeneration();
            slot.view = plan.GetViewIdentity();
        }

        auto binding = std::make_shared<StaticLocalShadowBinding>();
        auto receipt = std::make_shared<ShadowSubmission>();
        binding->frameSequence = frame;
        binding->atlasPlanIdentity = plan.GetIdentityHash();
        binding->atlasGeneration = plan.GetAtlasGeneration();
        binding->instanceId = slot.owner->texture->GetResourceInstanceId().value;
        binding->layers = contract.pageCapacity;
        binding->reservedBytes = slot.owner->bytes;
        binding->reused = reuse;
        binding->sourceFrame = reuse ? slot.sourceFrame : 0;
        if (!graph.ObserveExecution(receipt) ||
            !graph.RetainImportedResourceOwner(Ref<RefCounted>(slot.owner)))
        {
            cache.Retire(slot);
            return {};
        }
        const auto initial = reuse ? MakeRHITextureAccessSnapshot(RHIResourceState::ShaderResource)
            : MakeRHITextureAccessSnapshot(RHIResourceState::Undefined, RHIShaderStage::None,
                                           GPUQueueDomain::Graphics, RHIContentValidity::Invalid);
        binding->atlas = graph.ImportTexture(slot.owner->texture, initial,
            {"StaticLocalShadowAtlas", RGImportedResourceClass::Persistent});
        if (!binding->atlas.IsValid())
        {
            cache.Retire(slot);
            return {};
        }
        graph.SetExportAccess(binding->atlas, MakeRHIAccessSnapshot(RHIResourceState::ShaderResource));
        slot.receipt = std::move(receipt);
        slot.frame = plan.GetFrameIdentity();
        cache.lastGraph = graphId;
        cache.lastGeneration = recording;
        cache.lastFrame = frame;
        cache.firstPass = graph.GetRecordedPassCount();
        cache.baseline = cache.tracker.GetLastSubmittedValue(GPUQueueDomain::Graphics);
        cache.binding = binding;
        cache.phase = Impl::Phase::Acquired;
        return binding;
    }
    catch (const std::bad_alloc&)
    {
        cache.Clear();
        return {};
    }
}

bool StaticLocalShadowCache::FinalizeGraph(const RenderGraph& graph, bool success)
{
    if (!m_impl || !m_impl->binding) return false;
    auto& cache = *m_impl;
    const auto& binding = *cache.binding;
    if (!success || cache.phase != Impl::Phase::Acquired || !cache.Available() ||
        graph.GetGraphIdentity() != cache.lastGraph || graph.GetRecordingGeneration() != cache.lastGeneration ||
        !graph.GetCompileStats().compileValid || graph.GetRecordedPassCount() <= cache.firstPass)
    {
        cache.Clear();
        return false;
    }
    try
    {
        // A common whole-array export is only valid when every layer was
        // initialized. The executor folds the individual DSV states on export.
        if (graph.GetRealizedAccess(binding.atlas) != MakeRHITextureAccessSnapshot(RHIResourceState::ShaderResource))
        {
            cache.Clear();
            return false;
        }
        size_t rendered = 0;
        bool executed = false;
        for (size_t i = cache.firstPass; i < graph.GetRecordedPassCount(); ++i)
        {
            const auto name = graph.GetRecordedPassName(i);
            if (!graph.DidPassSucceed(i, name)) continue;
            executed = true;
            if (name == "LocalShadowAtlasPage") ++rendered;
        }
        if (!executed || rendered != (binding.reused ? 0u : binding.layers))
        {
            cache.Clear();
            return false;
        }
        cache.phase = Impl::Phase::Recorded;
        return true;
    }
    catch (const std::bad_alloc&)
    {
        cache.Clear();
        return false;
    }
}

bool StaticLocalShadowCache::NotifySubmission(const GPUCompletionToken& completion)
{
    if (!m_impl || !m_impl->binding) return false;
    auto& cache = *m_impl;
    auto& slot = cache.slots[cache.active];
    if (cache.phase != Impl::Phase::Recorded || !cache.Available() ||
        !slot.receipt->Matches(completion, cache.tracker, cache.baseline))
    {
        cache.Clear();
        return false;
    }
    slot.lastUse = completion;
    cache.phase = Impl::Phase::Submitted;
    return true;
}

bool StaticLocalShadowCache::FinalizePresentation(uint64 frame, bool accepted)
{
    if (!m_impl || !m_impl->binding) return false;
    auto& cache = *m_impl;
    auto& slot = cache.slots[cache.active];
    if (!accepted || frame != cache.binding->frameSequence || cache.phase != Impl::Phase::Submitted ||
        !cache.Available() || !slot.owner->lease->IsValid() ||
        slot.receipt->rejected.load(std::memory_order_acquire) ||
        cache.tracker.Query(slot.lastUse) == GPUCompletionStatus::Lost)
    {
        cache.Clear();
        return false;
    }
    // The next Acquire must still observe this exact token completed.
    if (!cache.binding->reused) slot.sourceFrame = frame;
    cache.binding.reset();
    cache.phase = Impl::Phase::Idle;
    return true;
}

void StaticLocalShadowCache::Discard() noexcept
{
    if (m_impl) m_impl->Clear();
}

void StaticLocalShadowCache::Shutdown(bool deviceLost) noexcept
{
    if (!m_impl) return;
    m_impl->Clear(deviceLost);
    m_impl.reset();
}
}
