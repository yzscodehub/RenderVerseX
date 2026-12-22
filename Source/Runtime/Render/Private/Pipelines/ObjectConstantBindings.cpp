#include "Render/Pipelines/ObjectConstantBindings.h"

#include "Core/Log.h"
#include "Render/Renderer/RenderClipConvention.h"
#include "Resources/FrameConstantUploadArena.h"
#include "Resources/RenderOwnerSnapshotRetirement.h"
#include "Resources/RenderSubmissionTracker.h"

#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

// ARM64EC can also define _M_X64. Keep non-x64 targets on the scalar path.
#if !defined(_M_ARM64EC) && !defined(__arm64ec__) && \
    (defined(_M_X64) || (defined(__x86_64__) && defined(__SSE2__)))
#define RVX_X64_MATRIX_SSE2 1
#include <emmintrin.h>
#endif

namespace RVX
{
namespace
{
    constexpr uint64 RVX_CONSTANT_BUFFER_ALIGNMENT = 256;
    constexpr uint64 RVX_MAX_DRAW_CONSTANTS_PER_FRAME = 8192;
    constexpr uint64 AlignConstantBufferSize(uint64 size)
    {
        return (size + RVX_CONSTANT_BUFFER_ALIGNMENT - 1) & ~(RVX_CONSTANT_BUFFER_ALIGNMENT - 1);
    }

    bool IsFiniteObjectMatrix(const Mat4& matrix) noexcept
    {
#if defined(RVX_X64_MATRIX_SSE2)
        // Binary32 NaN and infinity share an all-ones exponent. Keep the
        // four columns distinct until after testing their exponent fields.
        static_assert(sizeof(matrix[0]) == sizeof(__m128i));
        static_assert(sizeof(float32) == 4 && std::numeric_limits<float32>::is_iec559);
        const __m128i exponent = _mm_set1_epi32(0x7f800000);
        __m128i invalid = _mm_setzero_si128();
        for (int column = 0; column != 4; ++column)
        {
            __m128i bits;
            std::memcpy(&bits, &matrix[column], sizeof(bits));
            const __m128i exceptional = _mm_cmpeq_epi32(_mm_and_si128(bits, exponent), exponent);
            invalid = _mm_or_si128(invalid, exceptional);
        }
        return _mm_movemask_epi8(invalid) == 0;
#else
        for (int column = 0; column != 4; ++column)
        {
            for (int row = 0; row != 4; ++row)
            {
                if (!std::isfinite(matrix[column][row]))
                    return false;
            }
        }
        return true;
#endif
    }

    ObjectConstants MakeObjectConstants(
        const Mat4& world, const Mat4& normal, const Mat4& previousWorld,
        const Mat4& previousClip, RHIBackendType backend, bool historyValid,
        bool receivesShadow, const SkinningPaletteSliceBinding& slice)
    {
        // Velocity is semantic NDC. Undo Vulkan's raster clip-Y inversion
        // exactly once in the velocity shader before GTAO/TAA consume it.
        return {world, normal, historyValid ? previousClip * previousWorld : Mat4Identity(),
                Vec4(historyValid ? 1.0f : 0.0f, receivesShadow ? 1.0f : 0.0f,
                     backend == RHIBackendType::Vulkan ? -1.0f : 1.0f, 0.0f),
                Vec4(slice.matrixCount != 0 ? 1.0f : 0.0f, static_cast<float>(slice.matrixCount),
                     static_cast<float>(slice.currentOffset), static_cast<float>(slice.previousOffset))};
    }
}

// Stage the complete slot, including the scalar path's zero-filled tail.
struct ObjectConstantBindings::RigidUploadSlot
{
    explicit RigidUploadSlot(const ObjectConstants& payload) : constants(payload) {}

    ObjectConstants constants;
    std::array<uint8, AlignConstantBufferSize(sizeof(ObjectConstants)) - sizeof(ObjectConstants)> padding{};
};

ObjectConstantBindings::ObjectConstantBindings() = default;
ObjectConstantBindings::~ObjectConstantBindings() { Shutdown(); }

void ObjectConstantBindings::Shutdown() noexcept
{
    m_objectDescriptorSet.Reset();
    m_objectPageDescriptorCache.clear();
    std::vector<RigidUploadSlot>{}.swap(m_rigidStaging);
    if (m_objectConstantUploadArena)
    {
        m_objectConstantUploadArena->Shutdown();
        m_objectConstantUploadArena.reset();
    }
    m_pendingOwnerRetirements.clear();
    m_objectConstantBuffer.Reset();
    m_objectInstanceFallbackBuffer.Reset();
    m_objectSkinningCurrentFallbackBuffer.Reset();
    m_objectSkinningPreviousFallbackBuffer.Reset();
    m_objectDescriptorSkinningPalettes = {};
    m_objectLayout.Reset();
    m_device = nullptr;
    m_objectConstantStride = 0;
    m_objectConstantCursor = 0;
    m_currentObjectConstantOffset = 0;
}

void ObjectConstantBindings::BeginFrame() noexcept
{
    m_objectConstantCursor = 0;
    m_currentObjectConstantOffset = 0;
    if (m_objectConstantUploadArena) m_objectConstantUploadArena->PollCompletions();
}
void ObjectConstantBindings::SetSubmissionTracker(RenderSubmissionTracker* tracker) noexcept
{
    if (m_objectConstantUploadArena) m_objectConstantUploadArena->SetSubmissionTracker(tracker);
}
std::shared_ptr<const void> ObjectConstantBindings::PinRecordedObjectPage(RHIBuffer* buffer)
{
    return m_objectConstantUploadArena ? m_objectConstantUploadArena->PinRecordedPage(buffer) : nullptr;
}
bool ObjectConstantBindings::IsRecordedObjectPageReusable(
    RHIBuffer* buffer, const std::shared_ptr<const void>& pin) const noexcept
{
    return m_objectConstantUploadArena &&
           m_objectConstantUploadArena->IsRecordedPageReusable(buffer, pin);
}
bool ObjectConstantBindings::NotifySubmission(const GPUCompletionToken& completion) noexcept
{
    return !m_objectConstantUploadArena || m_objectConstantUploadArena->NotifySubmission(completion);
}
void ObjectConstantBindings::ReleaseUnsubmittedFrame() noexcept
{
    if (m_objectConstantUploadArena) m_objectConstantUploadArena->ReleaseUnsubmittedFrame();
}
void ObjectConstantBindings::RetireOwnerSnapshots(const GPUCompletionToken& completion,
                                                RenderRetirementQueue& retirement)
{
    FlushRenderOwnerRetirements(m_pendingOwnerRetirements, completion, retirement);
}
bool ObjectConstantBindings::InitializeDescriptorSet()
{
    m_objectDescriptorSet = CreateObjectDescriptorSet();
    return static_cast<bool>(m_objectDescriptorSet);
}

bool ObjectConstantBindings::Initialize(IRHIDevice* device, RHIDescriptorSetLayout* objectLayout)
{
    if (device == nullptr) return false;
    m_device = device;
    m_objectLayout = RHIDescriptorSetLayoutRef(objectLayout);
    m_objectConstantStride = AlignConstantBufferSize(sizeof(ObjectConstants));

    RHIBufferDesc cbDesc;
    cbDesc.size = m_objectConstantStride * RVX_MAX_DRAW_CONSTANTS_PER_FRAME;
    cbDesc.usage = RHIBufferUsage::Constant;
    cbDesc.memoryType = RHIMemoryType::Upload;
    cbDesc.debugName = "ObjectConstantBuffer";

    m_objectConstantBuffer = m_device->CreateBuffer(cbDesc);
    if (!m_objectConstantBuffer)
    {
        RVX_CORE_ERROR("PipelineCache: Failed to create object constant buffer");
        return false;
    }

    // The legacy buffer remains available to compatibility callers, while
    // graph-recorded Direct and Tier1 work uses completion-tracked pages.
    m_objectConstantUploadArena = std::make_unique<FrameConstantUploadArena>();
    if (!m_objectConstantUploadArena->Initialize(
            m_device,
            m_objectConstantStride,
            static_cast<uint32>(RVX_MAX_DRAW_CONSTANTS_PER_FRAME),
            "ObjectConstantUpload"))
    {
        m_objectConstantUploadArena.reset();
        RVX_CORE_ERROR("PipelineCache: Failed to initialize paged object constant upload arena");
        return false;
    }

    return true;
}

bool ObjectConstantBindings::UpdateObjectInstanceBuffer(RHIBuffer* instanceBuffer)
{
    if (!m_objectDescriptorSet || !m_objectConstantBuffer)
    {
        return false;
    }

    RHIDescriptorSetLayout* objectLayout = GetObjectSetLayout();
    if (!objectLayout)
    {
        return false;
    }

    RHIBuffer* instanceBinding = instanceBuffer;
    if (!instanceBinding)
    {
        if (!EnsureObjectInstanceFallbackBuffer())
        {
            return false;
        }
        instanceBinding = m_objectInstanceFallbackBuffer.Get();
    }

    SkinningPaletteBufferBinding skinningPalettes;
    if (!ResolveSkinningPaletteBuffers(
            m_objectDescriptorSkinningPalettes, skinningPalettes))
    {
        return false;
    }

    RHIDescriptorSetDesc desc;
    desc.layout = objectLayout;
    desc.debugName = "DefaultObjectDescriptorSet";
    desc.BindBuffer(0, m_objectConstantBuffer.Get(), 0, m_objectConstantStride);
    if (FindRHIBindingLayoutEntry(*objectLayout, 1))
    {
        if (!instanceBinding)
        {
            return false;
        }
        desc.BindBuffer(1, instanceBinding);
    }
    if (FindRHIBindingLayoutEntry(*objectLayout, 2))
    {
        desc.BindBuffer(2, skinningPalettes.currentPaletteBuffer.Get());
    }
    if (FindRHIBindingLayoutEntry(*objectLayout, 3))
    {
        desc.BindBuffer(3, skinningPalettes.previousPaletteBuffer.Get());
    }

    RHIDescriptorSetRef replacement = m_device->CreateDescriptorSet(desc);
    if (!replacement)
    {
        return false;
    }

    QueueRenderOwnerRetirement(
        m_objectDescriptorSet, m_pendingOwnerRetirements);
    m_objectDescriptorSet = std::move(replacement);
    return true;
}

RHIDescriptorSetRef ObjectConstantBindings::CreateObjectConstantPageDescriptor(
    uint64 pageIdentity,
    RHIBuffer* constantBuffer,
    RHIBuffer* instanceBuffer,
    RHIBuffer* currentPaletteBuffer,
    RHIBuffer* previousPaletteBuffer,
    bool cacheFallbackInstance)
{
    if (pageIdentity == 0 || constantBuffer == nullptr ||
        currentPaletteBuffer == nullptr || previousPaletteBuffer == nullptr ||
        m_device == nullptr)
    {
        return {};
    }
    RHIDescriptorSetLayout* objectLayout = GetObjectSetLayout();
    if (objectLayout == nullptr)
    {
        return {};
    }

    const ObjectPageDescriptorKey key{
        pageIdentity, instanceBuffer, currentPaletteBuffer, previousPaletteBuffer};
    if (cacheFallbackInstance)
    {
        if (const auto existing = m_objectPageDescriptorCache.find(key);
            existing != m_objectPageDescriptorCache.end())
        {
            return existing->second;
        }
    }

    RHIDescriptorSetDesc descriptorDesc;
    descriptorDesc.layout = objectLayout;
    descriptorDesc.debugName = "PagedObjectConstantDescriptorSet";
    descriptorDesc.BindBuffer(0, constantBuffer, 0, m_objectConstantStride);
    if (FindRHIBindingLayoutEntry(*objectLayout, 1))
    {
        if (instanceBuffer == nullptr)
        {
            return {};
        }
        descriptorDesc.BindBuffer(1, instanceBuffer);
    }
    if (FindRHIBindingLayoutEntry(*objectLayout, 2))
    {
        descriptorDesc.BindBuffer(2, currentPaletteBuffer);
    }
    if (FindRHIBindingLayoutEntry(*objectLayout, 3))
    {
        descriptorDesc.BindBuffer(3, previousPaletteBuffer);
    }
    RHIDescriptorSetRef descriptorSet = m_device->CreateDescriptorSet(descriptorDesc);
    if (!descriptorSet)
    {
        return {};
    }
    if (cacheFallbackInstance)
    {
        m_objectPageDescriptorCache.emplace(key, descriptorSet);
    }
    return descriptorSet;
}

bool ObjectConstantBindings::CreateObjectConstantBinding(
    const Mat4& worldMatrix,
    const Mat4& normalMatrix,
    const Mat4& previousWorldMatrix,
    const Mat4& previousViewProjectionMatrix,
    bool previousWorldViewProjectionValid,
    bool receivesShadow,
    const SkinningPaletteBufferBinding& skinningPalettes,
    const SkinningPaletteSliceBinding& skinningSlice,
    RHIBuffer* instanceBuffer,
    ObjectConstantBinding& outBinding)
{
    outBinding = {};
    if (!m_objectConstantUploadArena)
    {
        return false;
    }

    RHIDescriptorSetLayout* const objectLayout = GetObjectSetLayout();
    if (objectLayout == nullptr)
    {
        return false;
    }

    const bool requiresInstanceBuffer =
        FindRHIBindingLayoutEntry(*objectLayout, 1) != nullptr;
    RHIBufferRef resolvedInstanceBuffer;
    if (requiresInstanceBuffer)
    {
        if (instanceBuffer != nullptr)
        {
            resolvedInstanceBuffer = RHIBufferRef(instanceBuffer);
        }
        else
        {
            if (!EnsureObjectInstanceFallbackBuffer())
            {
                return false;
            }
            resolvedInstanceBuffer = m_objectInstanceFallbackBuffer;
        }

        if (!resolvedInstanceBuffer)
        {
            return false;
        }
    }

    SkinningPaletteBufferBinding resolvedSkinningPalettes;
    if (!ResolveSkinningPaletteBuffers(skinningPalettes,
                                       resolvedSkinningPalettes))
    {
        return false;
    }

    ObjectConstants constants{};
    if (!BuildObjectConstants(worldMatrix,
                              normalMatrix,
                              previousWorldMatrix,
                              previousViewProjectionMatrix,
                              previousWorldViewProjectionValid,
                              receivesShadow,
                              skinningPalettes,
                              skinningSlice,
                              constants))
    {
        return false;
    }

    FrameConstantUploadAllocation allocation;
    if (!m_objectConstantUploadArena->Allocate(
            &constants, sizeof(constants), allocation))
    {
        return false;
    }
    RHIDescriptorSetRef descriptorSet = CreateObjectConstantPageDescriptor(
        allocation.pageIdentity,
        allocation.buffer.Get(),
        resolvedInstanceBuffer.Get(),
        resolvedSkinningPalettes.currentPaletteBuffer.Get(),
        resolvedSkinningPalettes.previousPaletteBuffer.Get(),
        instanceBuffer == nullptr && !skinningPalettes.HasPalettes());
    if (!descriptorSet)
    {
        // This page cannot safely be handed to a later frame after descriptor
        // creation failed during recording.  Keep it in the recording set so
        // ReleaseUnsubmittedFrame() frees it only if the enclosing frame aborts.
        return false;
    }

    outBinding.constantBuffer = std::move(allocation.buffer);
    outBinding.instanceBuffer = std::move(resolvedInstanceBuffer);
    outBinding.skinningPalettes = std::move(resolvedSkinningPalettes);
    outBinding.descriptorSet = std::move(descriptorSet);
    outBinding.pageIdentity = allocation.pageIdentity;
    outBinding.dynamicOffsets = {allocation.dynamicOffset};
    outBinding.requiresInstanceBuffer = requiresInstanceBuffer;
    return outBinding.IsValid();
}

bool ObjectConstantBindings::CreateRigidObjectConstantBindings(
    std::span<const RigidObjectConstantInput> inputs,
    const Mat4& previousViewProjectionMatrix,
    std::vector<ObjectConstantBinding>& outBindings)
{
    outBindings.clear();
    RHIDescriptorSetLayout* const layout = GetObjectSetLayout();
    if (!m_objectConstantUploadArena || !layout || inputs.empty() ||
        inputs.size() > std::numeric_limits<uint32>::max() ||
        inputs.size() > outBindings.max_size() ||
        !IsFiniteObjectMatrix(previousViewProjectionMatrix))
    {
        return false;
    }

    try
    {
        const bool requiresInstance = FindRHIBindingLayoutEntry(*layout, 1) != nullptr;
        SkinningPaletteBufferBinding palettes;
        if ((requiresInstance && !EnsureObjectInstanceFallbackBuffer()) ||
            !ResolveSkinningPaletteBuffers({}, palettes))
        {
            return false;
        }
        RHIBuffer* const instance = requiresInstance ? m_objectInstanceFallbackBuffer.Get() : nullptr;
        const auto backend = m_device ? m_device->GetBackendType() : RHIBackendType::None;
        const Mat4 previousClip = ApplyBackendClipConvention(previousViewProjectionMatrix, backend);
        static_assert(sizeof(RigidUploadSlot) == AlignConstantBufferSize(sizeof(ObjectConstants)));
        const size_t pageSlots = m_objectConstantUploadArena->GetSlotsPerPage();
        std::vector<RigidUploadSlot> slots;
        if (inputs.size() <= pageSlots)
        {
            // Contention and unusually large batches use local storage. Never
            // hold this lock across matrix work, mapping or a backend call.
            std::unique_lock lock(m_stagingMutex, std::try_to_lock);
            if (lock)
                slots.swap(m_rigidStaging);
        }
        slots.reserve(inputs.size());
        for (const auto& input : inputs)
        {
            if (!IsFiniteObjectMatrix(input.worldMatrix) ||
                !IsFiniteObjectMatrix(input.normalMatrix) ||
                !IsFiniteObjectMatrix(input.previousWorldMatrix))
                return false;
            // Rigid rows always have the empty skinning slice. Only the
            // scalar path accepts user-provided palette ranges to validate.
            slots.emplace_back(MakeObjectConstants(
                input.worldMatrix, input.normalMatrix, input.previousWorldMatrix,
                previousClip, backend, input.previousWorldViewProjectionValid, input.receivesShadow, {}));
            if (!IsFiniteObjectMatrix(slots.back().constants.previousWorldViewProjection))
            {
                return false;
            }
        }

        std::vector<ObjectConstantBinding> bindings;
        // Borrow only empty storage. The caller sees no rows until every page succeeds.
        bindings.swap(outBindings);
        bindings.reserve(inputs.size());
        std::vector<FrameConstantUploadAllocation> allocations;
        if (!m_objectConstantUploadArena->AllocateBatch(
                slots.data(), sizeof(RigidUploadSlot), static_cast<uint32>(inputs.size()),
                allocations) || allocations.size() != inputs.size())
        {
            return false;
        }

        // AllocateBatch has synchronously copied every slot. Keep capacity
        // for at most one page and rebuild the contents on every invocation.
        // An earlier failure just discards the local staging storage.
        if (slots.capacity() <= pageSlots)
        {
            slots.clear();
            std::unique_lock lock(m_stagingMutex, std::try_to_lock);
            if (lock && m_rigidStaging.capacity() < slots.capacity())
                slots.swap(m_rigidStaging);
        }

        // Each page is contiguous. Keep published ranges reserved even if a
        // later descriptor fails. Only the enclosing frame may release them.
        uint64 pageIdentity = 0;
        RHIDescriptorSetRef descriptor;
        for (auto& allocation : allocations)
        {
            if (!allocation.IsValid())
                return false;
            if (pageIdentity != allocation.pageIdentity)
            {
                pageIdentity = allocation.pageIdentity;
                descriptor = CreateObjectConstantPageDescriptor(
                    pageIdentity, allocation.buffer.Get(), instance,
                    palettes.currentPaletteBuffer.Get(), palettes.previousPaletteBuffer.Get(), true);
                if (!descriptor)
                    return false;
            }
            auto& binding = bindings.emplace_back();
            binding.constantBuffer = std::move(allocation.buffer);
            if (requiresInstance)
                binding.instanceBuffer = m_objectInstanceFallbackBuffer;
            binding.skinningPalettes = palettes;
            binding.descriptorSet = descriptor;
            binding.pageIdentity = pageIdentity;
            binding.dynamicOffsets = {allocation.dynamicOffset};
            binding.requiresInstanceBuffer = requiresInstance;
            if (!binding.IsValid())
                return false;
        }
        outBindings = std::move(bindings);
        return true;
    }
    catch (...)
    {
        // Allocation and RHI failures cannot publish a partial binding set.
        return false;
    }
}

bool ObjectConstantBindings::EnsureObjectInstanceFallbackBuffer()
{
    if (m_objectInstanceFallbackBuffer)
    {
        return true;
    }

    if (!m_device)
    {
        return false;
    }

    RHIBufferDesc desc;
    desc.size = 256;
    desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
    desc.memoryType = RHIMemoryType::Upload;
    desc.stride = 16;
    desc.debugName = "ObjectInstanceFallbackBuffer";

    m_objectInstanceFallbackBuffer = m_device->CreateBuffer(desc);
    if (!m_objectInstanceFallbackBuffer)
    {
        RVX_CORE_ERROR("PipelineCache: Failed to create object instance fallback buffer");
        return false;
    }

    return true;
}

bool ObjectConstantBindings::EnsureObjectSkinningPaletteFallbackBuffers()
{
    if (m_objectSkinningCurrentFallbackBuffer &&
        m_objectSkinningPreviousFallbackBuffer)
    {
        return true;
    }

    if (!m_device)
    {
        return false;
    }

    const auto createIdentityPalette = [this](const char* debugName) -> RHIBufferRef
    {
        RHIBufferDesc desc;
        desc.size = sizeof(Mat4);
        desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        desc.memoryType = RHIMemoryType::Upload;
        desc.stride = sizeof(Mat4);
        desc.debugName = debugName;

        RHIBufferRef buffer = m_device->CreateBuffer(desc);
        if (!buffer)
        {
            return {};
        }

        // Rigid objects never read b2/b3: a non-zero skinning slice is
        // rejected unless its caller supplied an explicit palette pair.  Some
        // valid descriptor-only/mock RHIs intentionally do not expose host
        // mapping during cache initialization, so preserve the usable SRV pair
        // in that case. Backends that do support the upload receive the exact
        // identity matrix; a failed publish remains fail-closed.
        RHIMappedWriteAccess mapped = buffer->MapWriteRange(0, sizeof(Mat4));
        if (mapped.IsValid())
        {
            const Mat4 identity = Mat4Identity();
            std::memcpy(mapped.GetData(), &identity, sizeof(identity));
            if (!buffer->CommitMappedWriteRange(std::move(mapped)).committed)
            {
                return {};
            }
        }
        return buffer;
    };

    if (!m_objectSkinningCurrentFallbackBuffer)
    {
        m_objectSkinningCurrentFallbackBuffer = createIdentityPalette(
            "ObjectSkinningCurrentPaletteFallback");
    }
    if (!m_objectSkinningPreviousFallbackBuffer)
    {
        m_objectSkinningPreviousFallbackBuffer = createIdentityPalette(
            "ObjectSkinningPreviousPaletteFallback");
    }

    return m_objectSkinningCurrentFallbackBuffer &&
           m_objectSkinningPreviousFallbackBuffer;
}

bool ObjectConstantBindings::ResolveSkinningPaletteBuffers(
    const SkinningPaletteBufferBinding& requested,
    SkinningPaletteBufferBinding& outResolved) const
{
    outResolved = {};
    if (!requested.IsWellFormed())
    {
        return false;
    }

    if (requested.HasPalettes())
    {
        outResolved = requested;
    }
    else
    {
        outResolved.currentPaletteBuffer = m_objectSkinningCurrentFallbackBuffer;
        outResolved.previousPaletteBuffer = m_objectSkinningPreviousFallbackBuffer;
    }

    return outResolved.IsWellFormed() && outResolved.HasPalettes();
}

bool ObjectConstantBindings::BuildObjectConstants(
    const Mat4& worldMatrix,
    const Mat4& normalMatrix,
    const Mat4& previousWorldMatrix,
    const Mat4& previousViewProjectionMatrix,
    bool previousWorldViewProjectionValid,
    bool receivesShadow,
    const SkinningPaletteBufferBinding& skinningPalettes,
    const SkinningPaletteSliceBinding& skinningSlice,
    ObjectConstants& outConstants) const
{
    constexpr uint32 kMaxExactlyRepresentablePaletteIndex = 1u << 24u;
    if (!skinningPalettes.IsWellFormed() || !skinningSlice.IsWellFormed() ||
        (skinningSlice.matrixCount != 0 && !skinningPalettes.HasPalettes()))
    {
        return false;
    }
    if (skinningSlice.matrixCount > kMaxExactlyRepresentablePaletteIndex ||
        skinningSlice.currentOffset > kMaxExactlyRepresentablePaletteIndex ||
        skinningSlice.previousOffset > kMaxExactlyRepresentablePaletteIndex ||
        (skinningSlice.matrixCount != 0 &&
         (skinningSlice.currentOffset + skinningSlice.matrixCount >
              kMaxExactlyRepresentablePaletteIndex ||
          skinningSlice.previousOffset + skinningSlice.matrixCount >
              kMaxExactlyRepresentablePaletteIndex)))
    {
        return false;
    }

    const bool skinned = skinningSlice.matrixCount != 0;
    const bool historyValid = previousWorldViewProjectionValid &&
        (!skinned || skinningSlice.previousValid);
    const RHIBackendType backend = m_device ? m_device->GetBackendType() :
        RHIBackendType::None;

    outConstants = MakeObjectConstants(
        worldMatrix, normalMatrix, previousWorldMatrix,
        historyValid ? ApplyBackendClipConvention(previousViewProjectionMatrix, backend) : Mat4Identity(),
        backend, historyValid, receivesShadow, skinningSlice);
    return true;
}

RHIDescriptorSetRef ObjectConstantBindings::CreateObjectDescriptorSet()
{
    if (!m_objectLayout || !m_objectConstantBuffer)
        return {};

    if (FindRHIBindingLayoutEntry(*m_objectLayout, 1) && !EnsureObjectInstanceFallbackBuffer())
    {
        return {};
    }
    if (!EnsureObjectSkinningPaletteFallbackBuffers())
    {
        return {};
    }

    SkinningPaletteBufferBinding skinningPalettes;
    if (!ResolveSkinningPaletteBuffers({}, skinningPalettes))
    {
        return {};
    }

    RHIDescriptorSetDesc descSetDesc;
    descSetDesc.layout = m_objectLayout.Get();
    descSetDesc.debugName = "DefaultObjectDescriptorSet";
    descSetDesc.BindBuffer(0, m_objectConstantBuffer.Get(), 0, m_objectConstantStride);
    if (FindRHIBindingLayoutEntry(*m_objectLayout, 1))
    {
        descSetDesc.BindBuffer(1, m_objectInstanceFallbackBuffer.Get());
    }
    if (FindRHIBindingLayoutEntry(*m_objectLayout, 2))
    {
        descSetDesc.BindBuffer(2, skinningPalettes.currentPaletteBuffer.Get());
    }
    if (FindRHIBindingLayoutEntry(*m_objectLayout, 3))
    {
        descSetDesc.BindBuffer(3, skinningPalettes.previousPaletteBuffer.Get());
    }

    RHIDescriptorSetRef descriptorSet = m_device->CreateDescriptorSet(descSetDesc);
    if (descriptorSet)
    {
        m_objectDescriptorSkinningPalettes = std::move(skinningPalettes);
    }
    return descriptorSet;
}

uint64 ObjectConstantBindings::AllocateObjectConstantSlot()
{
    if (m_objectConstantStride == 0)
        m_objectConstantStride = AlignConstantBufferSize(sizeof(ObjectConstants));

    if (m_objectConstantCursor >= RVX_MAX_DRAW_CONSTANTS_PER_FRAME)
    {
        RVX_VERIFY(false,
                   "PipelineCache: legacy object constant buffer exhausted for this frame (max {} draws). "
                   "Recording must use completion-tracked object pages.",
                   RVX_MAX_DRAW_CONSTANTS_PER_FRAME);
        m_currentObjectConstantOffset = std::numeric_limits<uint64>::max();
        return m_currentObjectConstantOffset;
    }

    const uint64 offset = m_objectConstantCursor * m_objectConstantStride;
    ++m_objectConstantCursor;
    m_currentObjectConstantOffset = offset;
    return offset;
}

bool ObjectConstantBindings::UpdateObjectConstants(const Mat4& worldMatrix,
                                          const Mat4& normalMatrix,
                                          const Mat4& previousWorldMatrix,
    const Mat4& previousViewProjectionMatrix,
    bool previousWorldViewProjectionValid,
    bool receivesShadow,
    const SkinningPaletteBufferBinding& skinningPalettes,
    const SkinningPaletteSliceBinding& skinningSlice)
{
    if (!m_objectConstantBuffer)
        return false;

    ObjectConstants constants{};
    if (!BuildObjectConstants(worldMatrix,
                              normalMatrix,
                              previousWorldMatrix,
                              previousViewProjectionMatrix,
                              previousWorldViewProjectionValid,
                              receivesShadow,
                              skinningPalettes,
                              skinningSlice,
                              constants))
    {
        return false;
    }

    SkinningPaletteBufferBinding resolvedSkinningPalettes;
    if (!ResolveSkinningPaletteBuffers(skinningPalettes,
                                       resolvedSkinningPalettes))
    {
        return false;
    }

    if (!m_objectDescriptorSet ||
        m_objectDescriptorSkinningPalettes.currentPaletteBuffer.Get() !=
            resolvedSkinningPalettes.currentPaletteBuffer.Get() ||
        m_objectDescriptorSkinningPalettes.previousPaletteBuffer.Get() !=
            resolvedSkinningPalettes.previousPaletteBuffer.Get())
    {
        RHIDescriptorSetLayout* const objectLayout = GetObjectSetLayout();
        if (!objectLayout || !m_objectDescriptorSet)
        {
            return false;
        }

        RHIDescriptorSetDesc descriptorDesc;
        descriptorDesc.layout = objectLayout;
        descriptorDesc.debugName = "DefaultObjectDescriptorSet";
        descriptorDesc.bindings = m_objectDescriptorSet->GetDescriptorSnapshot();
        const auto replacePalette = [&descriptorDesc](uint32 binding,
                                                       RHIBuffer* buffer)
        {
            for (RHIDescriptorBinding& entry : descriptorDesc.bindings)
            {
                if (entry.binding == binding && entry.arrayElement == 0)
                {
                    entry.buffer = buffer;
                    entry.offset = 0;
                    entry.range = RVX_WHOLE_SIZE;
                    entry.textureView = nullptr;
                    entry.sampler = nullptr;
                    entry.accelerationStructure = nullptr;
                    return;
                }
            }
            descriptorDesc.BindBuffer(binding, buffer);
        };
        replacePalette(2, resolvedSkinningPalettes.currentPaletteBuffer.Get());
        replacePalette(3, resolvedSkinningPalettes.previousPaletteBuffer.Get());
        RHIDescriptorSetRef replacement = m_device->CreateDescriptorSet(descriptorDesc);
        if (!replacement)
        {
            return false;
        }
        QueueRenderOwnerRetirement(m_objectDescriptorSet, m_pendingOwnerRetirements);
        m_objectDescriptorSet = std::move(replacement);
        m_objectDescriptorSkinningPalettes = resolvedSkinningPalettes;
    }

    const uint64 offset = AllocateObjectConstantSlot();
    if (offset == std::numeric_limits<uint64>::max())
    {
        return false;
    }
    void* mapped = m_objectConstantBuffer->Map();
    if (mapped == nullptr)
    {
        return false;
    }

    std::memcpy(static_cast<uint8*>(mapped) + offset, &constants, sizeof(ObjectConstants));
    m_objectConstantBuffer->Unmap();
    return true;
}
} // namespace RVX
