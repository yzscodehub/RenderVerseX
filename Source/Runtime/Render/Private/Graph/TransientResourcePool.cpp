/** @file TransientResourcePool.cpp @brief Completion-safe transient resource pooling */

#include "Render/Graph/TransientResourcePool.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "RenderGraphInternal.h"
#include "Resources/RenderRetirementQueue.h"
#include "Resources/RenderSubmissionTracker.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <functional>
#include <unordered_map>

namespace RVX
{
    namespace
    {
        constexpr uint32 RVX_TRANSIENT_EVICTION_INTERVAL = 60;
        constexpr uint32 RVX_TRANSIENT_EVICTION_AGE = 3;
        std::atomic<uint64> s_nextTransientPoolIdentity{1};

        struct SlotCharge
        {
            uint64 bytes = 0;
            bool estimated = false;
        };

        // The RHI can return its own fallback. Only a report below the logical
        // payload is replaced by a pool-side estimate.
        SlotCharge MeasureSlot(IRHIDevice& device, const RHITextureDesc& desc)
        {
            if (!desc.width || !desc.height || !desc.depth || !desc.arraySize ||
                !desc.mipLevels || desc.mipLevels > static_cast<uint32>(std::bit_width(
                    std::max({desc.width, desc.height, desc.depth}))) ||
                (desc.dimension == RHITextureDimension::TextureCube &&
                 desc.arraySize > std::numeric_limits<uint32>::max() / 6u))
                return {};

            const uint64 block = IsCompressedFormat(desc.format) ? 4u : 1u;
            uint64 stride = SaturatingMultiplyRenderGraphEstimatedMemory(
                GetFormatBytesPerPixel(desc.format), GetTexturePhysicalLayerCount(desc));
            stride = SaturatingMultiplyRenderGraphEstimatedMemory(
                stride, static_cast<uint32>(desc.sampleCount));
            uint64 size = 0;
            for (uint32 mip = 0; mip < desc.mipLevels; ++mip)
            {
                const uint64 width = std::max(1u, desc.width >> mip);
                const uint64 height = std::max(1u, desc.height >> mip);
                const uint64 depth = std::max(1u, desc.depth >> mip);
                uint64 level = SaturatingMultiplyRenderGraphEstimatedMemory(
                    (width + block - 1) / block, (height + block - 1) / block);
                level = SaturatingMultiplyRenderGraphEstimatedMemory(level, depth);
                level = SaturatingMultiplyRenderGraphEstimatedMemory(level, stride);
                size = SaturatingAddRenderGraphEstimatedMemory(size, level);
            }
            if (!size || size == RVX_RENDER_GRAPH_ESTIMATED_MEMORY_SATURATED)
                return {};
            const uint64 native = device.GetTextureMemoryRequirements(desc).size;
            return {std::max(native, size), native < size};
        }

        SlotCharge MeasureSlot(IRHIDevice& device, const RHIBufferDesc& desc)
        {
            if (!desc.size || desc.size == RVX_RENDER_GRAPH_ESTIMATED_MEMORY_SATURATED)
                return {};
            const uint64 native = device.GetBufferMemoryRequirements(desc).size;
            return {std::max(native, desc.size), native < desc.size};
        }

        bool IsCompletionSatisfied(GPUCompletionStatus status)
        {
            return status == GPUCompletionStatus::Completed ||
                   status == GPUCompletionStatus::CompatibilityWaitIdle;
        }

        bool SameBufferAllocation(const RHIBufferDesc& left, const RHIBufferDesc& right) noexcept
        {
            return left.size == right.size && left.usage == right.usage &&
                   left.memoryType == right.memoryType && left.stride == right.stride;
        }

        uint32 AdvanceLeaseGeneration(uint32 generation)
        {
            ++generation;
            return generation == 0 ? 1 : generation;
        }

        bool IsGraphicsTextureBoundary(const RHITextureAccessSnapshot& snapshot)
        {
            const RHIAccessSnapshot& access = snapshot.uniformAccess;
            if (!snapshot.subresourceOverrides.empty() ||
                access.domain != GPUQueueDomain::Graphics)
            {
                return false;
            }

            const RHIResourceState state = ProjectRHIResourceState(access);
            return state == RHIResourceState::Common ||
                (state == RHIResourceState::Undefined &&
                 access.contentValidity == RHIContentValidity::Invalid);
        }
    } // namespace

    class TransientResourceLeaseControl
    {
    public:
        virtual ~TransientResourceLeaseControl() = default;
        virtual bool CommitTexture(
            uint64 poolIdentity,
            uint64 slotId,
            uint32 generation,
            const GPUCompletionToken& completion,
            const RHITextureAccessSnapshot& finalAccess) = 0;
        virtual bool CanCommitTexture(
            uint64 poolIdentity,
            uint64 slotId,
            uint32 generation,
            const GPUCompletionToken& completion) const = 0;
        virtual bool CommitBuffer(
            uint64 poolIdentity,
            uint64 slotId,
            uint32 generation,
            const GPUCompletionToken& completion,
            const RHIBufferAccessSnapshot& finalAccess) = 0;
        virtual bool CanCommitBuffer(
            uint64 poolIdentity,
            uint64 slotId,
            uint32 generation,
            const GPUCompletionToken& completion) const = 0;
        virtual bool AbortTexture(uint64 poolIdentity,
                                  uint64 slotId,
                                  uint32 generation,
                                  bool automatic) = 0;
        virtual bool AbortBuffer(uint64 poolIdentity,
                                 uint64 slotId,
                                 uint32 generation,
                                 bool automatic) = 0;
        virtual bool LoseTexture(uint64 poolIdentity,
                                 uint64 slotId,
                                 uint32 generation) = 0;
        virtual bool LoseBuffer(uint64 poolIdentity,
                                uint64 slotId,
                                uint32 generation) = 0;
        virtual RHITextureViewRef GetOrCreateTextureView(
            uint64 poolIdentity,
            uint64 slotId,
            uint32 generation,
            const RHITextureViewDesc& desc) = 0;
    };

    class TransientResourcePool::Impl final
        : public TransientResourceLeaseControl
    {
    public:
        struct TextureViewKey
        {
            RHIResourceInstanceId resourceInstanceId;
            RHIFormat format = RHIFormat::Unknown;
            RHITextureDimension dimension = RHITextureDimension::Texture2D;
            RHISubresourceRange subresourceRange;
            RHITextureViewType type = RHITextureViewType::ShaderResource;

            bool operator==(const TextureViewKey& other) const
            {
                return resourceInstanceId == other.resourceInstanceId &&
                       format == other.format &&
                       dimension == other.dimension && type == other.type &&
                       subresourceRange.baseMipLevel ==
                           other.subresourceRange.baseMipLevel &&
                       subresourceRange.mipLevelCount ==
                           other.subresourceRange.mipLevelCount &&
                       subresourceRange.baseArrayLayer ==
                           other.subresourceRange.baseArrayLayer &&
                       subresourceRange.arrayLayerCount ==
                           other.subresourceRange.arrayLayerCount &&
                       subresourceRange.aspect ==
                           other.subresourceRange.aspect;
            }
        };

        struct TextureViewKeyHash
        {
            size_t operator()(const TextureViewKey& key) const
            {
                size_t hash = std::hash<uint64>{}(
                    key.resourceInstanceId.value);
                const auto combine = [&hash](size_t value)
                {
                    hash ^= value + 0x9e3779b97f4a7c15ULL +
                            (hash << 6) + (hash >> 2);
                };
                combine(std::hash<uint32>{}(
                    static_cast<uint32>(key.format)));
                combine(std::hash<uint32>{}(
                    static_cast<uint32>(key.dimension)));
                combine(std::hash<uint32>{}(
                    static_cast<uint32>(key.type)));
                combine(std::hash<uint32>{}(
                    key.subresourceRange.baseMipLevel));
                combine(std::hash<uint32>{}(
                    key.subresourceRange.mipLevelCount));
                combine(std::hash<uint32>{}(
                    key.subresourceRange.baseArrayLayer));
                combine(std::hash<uint32>{}(
                    key.subresourceRange.arrayLayerCount));
                combine(std::hash<uint32>{}(static_cast<uint32>(
                    key.subresourceRange.aspect)));
                return hash;
            }
        };

        // The charge stays with the physical slot across abort, completion and
        // reuse. Declare it before the RHI reference so unwinding releases it last.
        struct BudgetedSlot
        {
            std::shared_ptr<RenderWorkLease> deviceLease;
            RenderWorkClass workClass = RenderWorkClass::Texture;
            SlotCharge charge{};
        };

        struct PooledTexture : BudgetedSlot
        {
            RHITextureRef texture;
            RHITextureDesc desc;
            RHITextureAccessSnapshot accessSnapshot;
            GPUCompletionToken availableAfter;
            uint64 descHash = 0;
            uint32 lastUsedFrame = 0;
            uint64 memorySize = 0;
            uint64 slotId = 0;
            uint32 generation = 0;
            TransientResourceLeaseState state =
                TransientResourceLeaseState::Free;
            std::unordered_map<TextureViewKey,
                               RHITextureViewRef,
                               TextureViewKeyHash> views;
        };

        struct PooledBuffer : BudgetedSlot
        {
            RHIBufferRef buffer;
            RHIBufferDesc desc;
            RHIBufferAccessSnapshot accessSnapshot;
            GPUCompletionToken availableAfter;
            uint64 descHash = 0;
            uint32 lastUsedFrame = 0;
            uint64 memorySize = 0;
            uint64 slotId = 0;
            uint32 generation = 0;
            TransientResourceLeaseState state =
                TransientResourceLeaseState::Free;
        };

        uint64& ChargeTotal(SlotCharge charge) noexcept
        {
            return charge.estimated ? stats.budgetEstimatedBytes : stats.budgetRequirementBytes;
        }

        void RecordAllocation(SlotCharge charge) noexcept
        {
            if (budget)
            {
                ChargeTotal(charge) += charge.bytes;
                stats.budgetReserveSkips = SaturatingAddRenderGraphEstimatedMemory(
                    stats.budgetReserveSkips, frameCapacity - 1u);
            }
        }

        bool Admit(BudgetedSlot& slot, RenderWorkClass kind, SlotCharge charge)
        {
            if (!budget)
                return true;
            RenderWorkLease lease;
            const auto acquire = [&]()
            {
                return budget->TryAcquire(kind, {.resident = charge.bytes}, lease);
            };
            auto result = !charge.bytes || charge.bytes == RVX_RENDER_GRAPH_ESTIMATED_MEMORY_SATURATED
                ? RenderBudgetResult::Invalid : acquire();
            // A free slot of another descriptor or class must not prevent the
            // next mandatory allocation. Never wait or retire a pending token.
            const auto trim = [&](auto& entries, uint32& inFlight, auto retire)
            {
                for (auto it = entries.begin(); it != entries.end() && result == RenderBudgetResult::Busy;)
                {
                    auto& candidate = it->second;
                    if (candidate.state == TransientResourceLeaseState::InFlight &&
                        submissionTracker && candidate.availableAfter.count != 0 &&
                        IsCompletionSatisfied(submissionTracker->Query(candidate.availableAfter)))
                    {
                        candidate.state = TransientResourceLeaseState::Free;
                        candidate.availableAfter = {};
                        --inFlight;
                        ++stats.completionRetirementCount;
                    }
                    if (candidate.state != TransientResourceLeaseState::Free)
                    {
                        ++it;
                        continue;
                    }
                    retire(candidate);
                    it = entries.erase(it);
                    result = acquire();
                }
            };
            if (result == RenderBudgetResult::Busy)
            {
                trim(texturePool, stats.inFlightTextureLeases,
                     [this](PooledTexture& entry) { RetireTexture(entry, {}); });
                trim(bufferPool, stats.inFlightBufferLeases,
                     [this](PooledBuffer& entry) { RetireBuffer(entry, {}); });
            }
            if (result != RenderBudgetResult::Accepted || budget->GetSnapshot().epoch != budgetEpoch)
            {
                ++stats.budgetRejections;
                return false;
            }
            try
            {
                slot.deviceLease = std::make_shared<RenderWorkLease>(std::move(lease));
            }
            catch (const std::bad_alloc&)
            {
                return false;
            }
            slot.workClass = kind;
            slot.charge = charge;
            return true;
        }

        PooledTexture* FindTexture(uint64 slotId)
        {
            for (auto& [hash, pooled] : texturePool)
            {
                static_cast<void>(hash);
                if (pooled.slotId == slotId)
                    return &pooled;
            }
            return nullptr;
        }

        PooledBuffer* FindBuffer(uint64 slotId)
        {
            for (auto& [hash, pooled] : bufferPool)
            {
                static_cast<void>(hash);
                if (pooled.slotId == slotId)
                    return &pooled;
            }
            return nullptr;
        }

        const PooledTexture* FindTexture(uint64 slotId) const
        {
            for (const auto& [hash, pooled] : texturePool)
            {
                static_cast<void>(hash);
                if (pooled.slotId == slotId)
                    return &pooled;
            }
            return nullptr;
        }

        const PooledBuffer* FindBuffer(uint64 slotId) const
        {
            for (const auto& [hash, pooled] : bufferPool)
            {
                static_cast<void>(hash);
                if (pooled.slotId == slotId)
                    return &pooled;
            }
            return nullptr;
        }

        bool ValidateIdentity(uint64 candidate) const
        {
            return active && candidate == poolIdentity;
        }

        bool ValidateCompletion(const GPUCompletionToken& completion)
        {
            GPUCompletionToken normalized;
            return completion.count != 0 &&
                   MergeGPUCompletionToken(normalized, completion);
        }

        bool CanCommitTexture(
            uint64 candidatePoolIdentity,
            uint64 slotId,
            uint32 generation,
            const GPUCompletionToken& completion) const override
        {
            const PooledTexture* pooled = FindTexture(slotId);
            GPUCompletionToken normalized;
            return active && candidatePoolIdentity == poolIdentity && pooled &&
                   pooled->generation == generation &&
                   pooled->state == TransientResourceLeaseState::Recording &&
                   completion.count != 0 &&
                   MergeGPUCompletionToken(normalized, completion);
        }

        bool CanCommitBuffer(
            uint64 candidatePoolIdentity,
            uint64 slotId,
            uint32 generation,
            const GPUCompletionToken& completion) const override
        {
            const PooledBuffer* pooled = FindBuffer(slotId);
            GPUCompletionToken normalized;
            return active && candidatePoolIdentity == poolIdentity && pooled &&
                   pooled->generation == generation &&
                   pooled->state == TransientResourceLeaseState::Recording &&
                   completion.count != 0 &&
                   MergeGPUCompletionToken(normalized, completion);
        }

        bool CommitTexture(
            uint64 candidatePoolIdentity,
            uint64 slotId,
            uint32 generation,
            const GPUCompletionToken& completion,
            const RHITextureAccessSnapshot& finalAccess) override
        {
            PooledTexture* pooled = FindTexture(slotId);
            if (!ValidateIdentity(candidatePoolIdentity) || !pooled ||
                pooled->generation != generation ||
                pooled->state != TransientResourceLeaseState::Recording ||
                !ValidateCompletion(completion))
            {
                ++stats.leaseValidationFailureCount;
                return false;
            }
            pooled->state = TransientResourceLeaseState::InFlight;
            pooled->availableAfter = completion;
            pooled->accessSnapshot = finalAccess;
            if (stats.recordingTextureLeases > 0)
                --stats.recordingTextureLeases;
            if (stats.texturesInUse > 0)
                --stats.texturesInUse;
            ++stats.inFlightTextureLeases;
            ++stats.leaseCommitCount;
            return true;
        }

        bool CommitBuffer(
            uint64 candidatePoolIdentity,
            uint64 slotId,
            uint32 generation,
            const GPUCompletionToken& completion,
            const RHIBufferAccessSnapshot& finalAccess) override
        {
            PooledBuffer* pooled = FindBuffer(slotId);
            if (!ValidateIdentity(candidatePoolIdentity) || !pooled ||
                pooled->generation != generation ||
                pooled->state != TransientResourceLeaseState::Recording ||
                !ValidateCompletion(completion))
            {
                ++stats.leaseValidationFailureCount;
                return false;
            }
            pooled->state = TransientResourceLeaseState::InFlight;
            pooled->availableAfter = completion;
            pooled->accessSnapshot = finalAccess;
            if (stats.recordingBufferLeases > 0)
                --stats.recordingBufferLeases;
            if (stats.buffersInUse > 0)
                --stats.buffersInUse;
            ++stats.inFlightBufferLeases;
            ++stats.leaseCommitCount;
            return true;
        }

        bool AbortTexture(uint64 candidatePoolIdentity,
                          uint64 slotId,
                          uint32 generation,
                          bool automatic) override
        {
            PooledTexture* pooled = FindTexture(slotId);
            if (!ValidateIdentity(candidatePoolIdentity) || !pooled ||
                pooled->generation != generation ||
                pooled->state != TransientResourceLeaseState::Recording)
            {
                if (!automatic)
                    ++stats.leaseValidationFailureCount;
                return automatic;
            }
            pooled->state = TransientResourceLeaseState::Free;
            pooled->availableAfter = {};
            if (stats.recordingTextureLeases > 0)
                --stats.recordingTextureLeases;
            if (stats.texturesInUse > 0)
                --stats.texturesInUse;
            ++stats.leaseAbortCount;
            return true;
        }

        bool AbortBuffer(uint64 candidatePoolIdentity,
                         uint64 slotId,
                         uint32 generation,
                         bool automatic) override
        {
            PooledBuffer* pooled = FindBuffer(slotId);
            if (!ValidateIdentity(candidatePoolIdentity) || !pooled ||
                pooled->generation != generation ||
                pooled->state != TransientResourceLeaseState::Recording)
            {
                if (!automatic)
                    ++stats.leaseValidationFailureCount;
                return automatic;
            }
            pooled->state = TransientResourceLeaseState::Free;
            pooled->availableAfter = {};
            if (stats.recordingBufferLeases > 0)
                --stats.recordingBufferLeases;
            if (stats.buffersInUse > 0)
                --stats.buffersInUse;
            ++stats.leaseAbortCount;
            return true;
        }

        bool LoseTexture(uint64 candidatePoolIdentity,
                         uint64 slotId,
                         uint32 generation) override
        {
            PooledTexture* pooled = FindTexture(slotId);
            if (!ValidateIdentity(candidatePoolIdentity) || !pooled ||
                pooled->generation != generation ||
                pooled->state != TransientResourceLeaseState::Recording)
            {
                ++stats.leaseValidationFailureCount;
                return false;
            }
            pooled->state = TransientResourceLeaseState::Evicting;
            if (stats.recordingTextureLeases > 0)
                --stats.recordingTextureLeases;
            if (stats.texturesInUse > 0)
                --stats.texturesInUse;
            ++stats.leaseDeviceLostCount;
            return true;
        }

        bool LoseBuffer(uint64 candidatePoolIdentity,
                        uint64 slotId,
                        uint32 generation) override
        {
            PooledBuffer* pooled = FindBuffer(slotId);
            if (!ValidateIdentity(candidatePoolIdentity) || !pooled ||
                pooled->generation != generation ||
                pooled->state != TransientResourceLeaseState::Recording)
            {
                ++stats.leaseValidationFailureCount;
                return false;
            }
            pooled->state = TransientResourceLeaseState::Evicting;
            if (stats.recordingBufferLeases > 0)
                --stats.recordingBufferLeases;
            if (stats.buffersInUse > 0)
                --stats.buffersInUse;
            ++stats.leaseDeviceLostCount;
            return true;
        }

        RHITextureViewRef GetOrCreateTextureView(
            uint64 candidatePoolIdentity,
            uint64 slotId,
            uint32 generation,
            const RHITextureViewDesc& sourceDesc) override
        {
            PooledTexture* pooled = FindTexture(slotId);
            if (!ValidateIdentity(candidatePoolIdentity) || !pooled ||
                pooled->generation != generation ||
                pooled->state != TransientResourceLeaseState::Recording ||
                !pooled->texture || !device)
            {
                ++stats.leaseValidationFailureCount;
                return {};
            }

            RHITextureViewDesc desc = sourceDesc;
            if (desc.format == RHIFormat::Unknown)
                desc.format = pooled->texture->GetFormat();
            TextureViewKey key;
            key.resourceInstanceId =
                pooled->texture->GetResourceInstanceId();
            key.format = desc.format;
            key.dimension = desc.dimension;
            key.subresourceRange = desc.subresourceRange;
            key.type = desc.type;

            const auto existing = pooled->views.find(key);
            if (existing != pooled->views.end())
            {
                ++stats.textureViewHits;
                return existing->second;
            }

            RHITextureViewRef view =
                device->CreateTextureView(pooled->texture.Get(), desc);
            if (!view)
            {
                ++stats.textureViewCreationFailureCount;
                return {};
            }
            const auto [inserted, success] =
                pooled->views.emplace(std::move(key), std::move(view));
            RVX_ASSERT_MSG(success,
                           "Transient texture view cache insertion failed");
            ++stats.textureViewMisses;
            ++stats.textureViewCount;

            // Materialize the same descriptor for every reserved physical
            // frame slot while the graph contract is known. A later overlap
            // must not turn first use of a preallocated texture into hidden
            // descriptor growth during performance measurement.
            const auto cohort = texturePool.equal_range(pooled->descHash);
            for (auto it = cohort.first; it != cohort.second; ++it)
            {
                PooledTexture& reserve = it->second;
                if (&reserve == pooled || !reserve.texture || reserve.workClass != pooled->workClass ||
                    !AreRHITextureDescsEquivalent(
                        reserve.desc, pooled->desc))
                {
                    continue;
                }
                TextureViewKey reserveKey;
                reserveKey.resourceInstanceId =
                    reserve.texture->GetResourceInstanceId();
                reserveKey.format = desc.format;
                reserveKey.dimension = desc.dimension;
                reserveKey.subresourceRange = desc.subresourceRange;
                reserveKey.type = desc.type;
                if (reserve.views.contains(reserveKey))
                    continue;

                RHITextureViewRef reserveView =
                    device->CreateTextureView(reserve.texture.Get(), desc);
                if (!reserveView)
                {
                    ++stats.textureViewCreationFailureCount;
                    RVX_CORE_WARN(
                        "TransientResourcePool: frame-capacity texture-view reserve failed");
                    continue;
                }
                const auto [reserveInserted, reserveSuccess] =
                    reserve.views.emplace(
                        std::move(reserveKey), std::move(reserveView));
                RVX_ASSERT_MSG(
                    reserveSuccess,
                    "Transient texture reserve-view cache insertion failed");
                static_cast<void>(reserveInserted);
                ++stats.textureViewMisses;
                ++stats.textureViewCount;
            }
            return inserted->second;
        }

        [[nodiscard]] bool CanReuse(const GPUCompletionToken& token)
        {
            if (token.count == 0)
            {
                return true;
            }
            if (submissionTracker == nullptr)
            {
                return false;
            }

            GPUCompletionStatus status = submissionTracker->Query(token);
            if (status == GPUCompletionStatus::Pending &&
                submissionTracker->GetTopology().completionMode ==
                    RHIQueueCompletionMode::CompatibilityWaitIdle)
            {
                status = submissionTracker->Wait(token);
            }
            return IsCompletionSatisfied(status);
        }

        [[nodiscard]] bool CanEvict(TransientResourceLeaseState state,
                                    const GPUCompletionToken& completion) const
        {
            if (state == TransientResourceLeaseState::Free)
                return true;
            if (state != TransientResourceLeaseState::InFlight)
                return false;

            // Age only makes the slot a candidate. Without a queue to hold
            // its references, eviction must observe completion without waiting.
            return retirementQueue != nullptr ||
                   (submissionTracker && completion.count != 0 &&
                    IsCompletionSatisfied(submissionTracker->Query(completion)));
        }

        [[nodiscard]] GPUCompletionToken ShutdownCompletion(
            TransientResourceLeaseState state, const GPUCompletionToken& completion)
        {
            if (state != TransientResourceLeaseState::InFlight)
                return {};
            if (!retirementQueue && submissionTracker)
            {
                // At shutdown the pool cannot keep a pending slot for a later
                // frame. Wait once for the texture and all of its cached views.
                const auto status = submissionTracker->Wait(completion);
                RVX_ASSERT_MSG(IsCompletionSatisfied(status) || status == GPUCompletionStatus::Lost,
                               "Transient pool shutdown still has pending GPU work");
            }
            return completion;
        }

        template<typename T>
        void Retire(Ref<T>& resource,
                    const GPUCompletionToken& token,
                    uint64 estimatedBytes,
                    std::shared_ptr<RenderWorkLease> deviceLease = {})
        {
            if (!resource)
            {
                return;
            }
            if (retirementQueue == nullptr)
            {
                resource.Reset();
                return;
            }

            if (deviceLease && token.count != 0)
            {
                const auto bytes = deviceLease->GetBytes().resident;
                const auto result = deviceLease->TryResize({.retiring = bytes});
                RVX_ASSERT_MSG(result == RenderBudgetResult::Accepted || result == RenderBudgetResult::Stale,
                               "Transient slot failed to transfer its device charge");
            }
            Ref<RefCounted> object(std::move(resource));
            RenderRetirementEntry entry{token, std::move(object), estimatedBytes, std::move(deviceLease)};
            RVX_ASSERT_MSG(retirementQueue->Enqueue(std::move(entry)),
                           "Transient pool retirement transfer failed");
        }

        void RetireTexture(PooledTexture& pooled,
                           const GPUCompletionToken& token)
        {
            ChargeTotal(pooled.charge) -= pooled.charge.bytes;
            // Retire views before the source texture. Commit 4 additionally
            // makes source ownership an invariant of RHITextureView itself.
            for (auto& [key, view] : pooled.views)
            {
                static_cast<void>(key);
                Retire(view, token, 0);
            }
            pooled.views.clear();
            Retire(pooled.texture, token, pooled.memorySize, std::move(pooled.deviceLease));
        }

        void RetireBuffer(PooledBuffer& pooled, const GPUCompletionToken& token)
        {
            ChargeTotal(pooled.charge) -= pooled.charge.bytes;
            Retire(pooled.buffer, token, pooled.memorySize, std::move(pooled.deviceLease));
        }

        IRHIDevice* device = nullptr;
        std::shared_ptr<RenderWorkBudget> budget;
        uint64 budgetEpoch = 0;
        RenderSubmissionTracker* submissionTracker = nullptr;
        RenderRetirementQueue* retirementQueue = nullptr;
        GPUCompletionToken lastSubmission;
        uint64 poolIdentity =
            s_nextTransientPoolIdentity.fetch_add(1, std::memory_order_relaxed);
        uint64 nextSlotId = 1;
        uint32 frameCapacity = 1;
        bool active = false;
        uint32 currentFrame = 0;
        uint32 endedFramesSinceEviction = 0;
        bool frameOpen = false;
        std::unordered_multimap<uint64, PooledTexture> texturePool;
        std::unordered_multimap<uint64, PooledBuffer> bufferPool;
        Stats stats;
    };

    TransientTextureLease::TransientTextureLease(
        std::shared_ptr<TransientResourceLeaseControl> control,
        uint64 poolIdentity,
        uint64 slotId,
        uint32 generation,
        RHITexture* acquiredTexture,
        RHITextureAccessSnapshot acquiredAccess,
        bool wasReused)
        : texture(acquiredTexture)
        , accessSnapshot(std::move(acquiredAccess))
        , reused(wasReused)
        , m_control(std::move(control))
        , m_poolIdentity(poolIdentity)
        , m_slotId(slotId)
        , m_generation(generation)
        , m_resolved(false)
    {
    }

    TransientTextureLease::~TransientTextureLease()
    {
        AutoAbort();
    }

    TransientTextureLease::TransientTextureLease(
        TransientTextureLease&& other) noexcept
    {
        *this = std::move(other);
    }

    TransientTextureLease& TransientTextureLease::operator=(
        TransientTextureLease&& other) noexcept
    {
        if (this == &other)
            return *this;
        AutoAbort();
        texture = other.texture;
        accessSnapshot = std::move(other.accessSnapshot);
        reused = other.reused;
        m_control = std::move(other.m_control);
        m_poolIdentity = other.m_poolIdentity;
        m_slotId = other.m_slotId;
        m_generation = other.m_generation;
        m_resolved = other.m_resolved;
        other.Reset();
        return *this;
    }

    bool TransientTextureLease::Commit(
        const GPUCompletionToken& completion,
        const RHITextureAccessSnapshot& finalAccess)
    {
        if (m_resolved || !m_control)
            return false;
        if (!m_control->CommitTexture(
                m_poolIdentity,
                m_slotId,
                m_generation,
                completion,
                finalAccess))
        {
            return false;
        }
        Reset();
        return true;
    }

    bool TransientTextureLease::CanCommit(
        const GPUCompletionToken& completion) const
    {
        return !m_resolved && m_control &&
               m_control->CanCommitTexture(
                   m_poolIdentity, m_slotId, m_generation, completion);
    }

    bool TransientTextureLease::AbortUnsubmitted()
    {
        if (m_resolved || !m_control)
            return false;
        if (!m_control->AbortTexture(
                m_poolIdentity, m_slotId, m_generation, false))
        {
            return false;
        }
        Reset();
        return true;
    }

    bool TransientTextureLease::MarkDeviceLost()
    {
        if (m_resolved || !m_control)
            return false;
        if (!m_control->LoseTexture(
                m_poolIdentity, m_slotId, m_generation))
        {
            return false;
        }
        Reset();
        return true;
    }

    RHITextureViewRef TransientTextureLease::GetOrCreateView(
        const RHITextureViewDesc& desc) const
    {
        if (m_resolved || !m_control || !texture)
            return {};
        return m_control->GetOrCreateTextureView(
            m_poolIdentity, m_slotId, m_generation, desc);
    }

    void TransientTextureLease::AutoAbort() noexcept
    {
        if (!m_resolved && m_control)
        {
            static_cast<void>(m_control->AbortTexture(
                m_poolIdentity, m_slotId, m_generation, true));
        }
        Reset();
    }

    void TransientTextureLease::Reset() noexcept
    {
        texture = nullptr;
        accessSnapshot = {};
        reused = false;
        m_control.reset();
        m_poolIdentity = 0;
        m_slotId = 0;
        m_generation = 0;
        m_resolved = true;
    }

    TransientBufferLease::TransientBufferLease(
        std::shared_ptr<TransientResourceLeaseControl> control,
        uint64 poolIdentity,
        uint64 slotId,
        uint32 generation,
        RHIBuffer* acquiredBuffer,
        RHIBufferAccessSnapshot acquiredAccess,
        bool wasReused)
        : buffer(acquiredBuffer)
        , accessSnapshot(std::move(acquiredAccess))
        , reused(wasReused)
        , m_control(std::move(control))
        , m_poolIdentity(poolIdentity)
        , m_slotId(slotId)
        , m_generation(generation)
        , m_resolved(false)
    {
    }

    TransientBufferLease::~TransientBufferLease()
    {
        AutoAbort();
    }

    TransientBufferLease::TransientBufferLease(
        TransientBufferLease&& other) noexcept
    {
        *this = std::move(other);
    }

    TransientBufferLease& TransientBufferLease::operator=(
        TransientBufferLease&& other) noexcept
    {
        if (this == &other)
            return *this;
        AutoAbort();
        buffer = other.buffer;
        accessSnapshot = std::move(other.accessSnapshot);
        reused = other.reused;
        m_control = std::move(other.m_control);
        m_poolIdentity = other.m_poolIdentity;
        m_slotId = other.m_slotId;
        m_generation = other.m_generation;
        m_resolved = other.m_resolved;
        other.Reset();
        return *this;
    }

    bool TransientBufferLease::Commit(
        const GPUCompletionToken& completion,
        const RHIBufferAccessSnapshot& finalAccess)
    {
        if (m_resolved || !m_control)
            return false;
        if (!m_control->CommitBuffer(
                m_poolIdentity,
                m_slotId,
                m_generation,
                completion,
                finalAccess))
        {
            return false;
        }
        Reset();
        return true;
    }

    bool TransientBufferLease::CanCommit(
        const GPUCompletionToken& completion) const
    {
        return !m_resolved && m_control &&
               m_control->CanCommitBuffer(
                   m_poolIdentity, m_slotId, m_generation, completion);
    }

    bool TransientBufferLease::AbortUnsubmitted()
    {
        if (m_resolved || !m_control)
            return false;
        if (!m_control->AbortBuffer(
                m_poolIdentity, m_slotId, m_generation, false))
        {
            return false;
        }
        Reset();
        return true;
    }

    bool TransientBufferLease::MarkDeviceLost()
    {
        if (m_resolved || !m_control)
            return false;
        if (!m_control->LoseBuffer(
                m_poolIdentity, m_slotId, m_generation))
        {
            return false;
        }
        Reset();
        return true;
    }

    void TransientBufferLease::AutoAbort() noexcept
    {
        if (!m_resolved && m_control)
        {
            static_cast<void>(m_control->AbortBuffer(
                m_poolIdentity, m_slotId, m_generation, true));
        }
        Reset();
    }

    void TransientBufferLease::Reset() noexcept
    {
        buffer = nullptr;
        accessSnapshot = {};
        reused = false;
        m_control.reset();
        m_poolIdentity = 0;
        m_slotId = 0;
        m_generation = 0;
        m_resolved = true;
    }

    TransientResourcePool::TransientResourcePool()
        : m_impl(std::make_shared<Impl>())
    {
    }

    TransientResourcePool::~TransientResourcePool()
    {
        Shutdown();
    }

    void TransientResourcePool::Initialize(
        IRHIDevice* device,
        RenderSubmissionTracker* submissionTracker,
        RenderRetirementQueue* retirementQueue,
        uint32 frameCapacity,
        std::shared_ptr<RenderWorkBudget> workBudget)
    {
        if (m_impl->device)
        {
            RVX_CORE_WARN("TransientResourcePool: Already initialized");
            return;
        }

        m_impl->device = device;
        m_impl->budget = std::move(workBudget);
        m_impl->budgetEpoch = m_impl->budget ? m_impl->budget->GetSnapshot().epoch : 0;
        m_impl->submissionTracker = submissionTracker;
        m_impl->retirementQueue = retirementQueue;
        m_impl->lastSubmission = {};
        m_impl->currentFrame = 0;
        m_impl->endedFramesSinceEviction = 0;
        m_impl->frameOpen = false;
        m_impl->frameCapacity = std::max(1U, frameCapacity);
        m_impl->stats = {};
        m_impl->active = true;
        RVX_CORE_DEBUG(
            "TransientResourcePool: Initialized with frame capacity {}",
            m_impl->frameCapacity);
    }

    void TransientResourcePool::Shutdown()
    {
        if (!m_impl->device)
        {
            return;
        }

        if (m_impl->retirementQueue == nullptr && m_impl->submissionTracker == nullptr)
        {
            // Standalone pools can receive a completion token from an
            // external submitter without access to its timeline. Only this
            // shutdown path needs the coarser device completion boundary.
            const auto pending = [](const auto& entry)
            {
                return entry.second.state == TransientResourceLeaseState::InFlight;
            };
            if (std::ranges::any_of(m_impl->texturePool, pending) ||
                std::ranges::any_of(m_impl->bufferPool, pending))
                m_impl->device->WaitIdle();
        }

        m_legacyTextureLeases.clear();
        m_legacyBufferLeases.clear();

        for (auto& [hash, pooled] : m_impl->texturePool)
        {
            static_cast<void>(hash);
            const auto completion = m_impl->ShutdownCompletion(pooled.state, pooled.availableAfter);
            m_impl->RetireTexture(pooled, completion);
        }
        for (auto& [hash, pooled] : m_impl->bufferPool)
        {
            static_cast<void>(hash);
            const auto completion = m_impl->ShutdownCompletion(pooled.state, pooled.availableAfter);
            m_impl->RetireBuffer(pooled, completion);
        }
        m_impl->texturePool.clear();
        m_impl->bufferPool.clear();
        m_impl->device = nullptr;
        m_impl->budget.reset();
        m_impl->submissionTracker = nullptr;
        m_impl->retirementQueue = nullptr;
        m_impl->lastSubmission = {};
        m_impl->frameCapacity = 1;
        m_impl->active = false;
        m_impl->stats = {};
        RVX_CORE_DEBUG("TransientResourcePool: Shutdown");
    }

    bool TransientResourcePool::HasWorkBudget() const noexcept
    {
        return m_impl->budget != nullptr;
    }

    bool TransientResourcePool::IsInitialized() const
    {
        return m_impl->device != nullptr;
    }

    void TransientResourcePool::NotifySubmission(
        const GPUCompletionToken& completion)
    {
        GPUCompletionToken normalized;
        RVX_ASSERT_MSG(MergeGPUCompletionToken(normalized, completion),
                       "Transient pool received invalid submission completion");
        m_impl->lastSubmission = normalized;
    }

    void TransientResourcePool::BeginFrame()
    {
        ++m_impl->currentFrame;
        m_impl->frameOpen = m_impl->active;
        ResetFrameStats();
    }

    void TransientResourcePool::EndFrame()
    {
        // Only this pool's completed recording passes advance its cadence.
        // BeginFrame still tracks resource age even if recording aborts.
        const bool completed = m_impl->frameOpen;
        m_impl->frameOpen = false;
        if (completed && m_impl->active &&
            ++m_impl->endedFramesSinceEviction == RVX_TRANSIENT_EVICTION_INTERVAL)
        {
            m_impl->endedFramesSinceEviction = 0;
            EvictUnused(RVX_TRANSIENT_EVICTION_AGE);
        }

        m_impl->stats.texturePoolSize =
            static_cast<uint32>(m_impl->texturePool.size());
        m_impl->stats.bufferPoolSize =
            static_cast<uint32>(m_impl->bufferPool.size());

        uint64 totalMemory = 0;
        uint32 textureViewCount = 0;
        for (const auto& [hash, pooled] : m_impl->texturePool)
        {
            static_cast<void>(hash);
            totalMemory += pooled.memorySize;
            textureViewCount += static_cast<uint32>(pooled.views.size());
        }
        for (const auto& [hash, pooled] : m_impl->bufferPool)
        {
            static_cast<void>(hash);
            totalMemory += pooled.memorySize;
        }
        m_impl->stats.totalPooledMemory = totalMemory;
        m_impl->stats.textureViewCount = textureViewCount;
    }

    RHITexture* TransientResourcePool::AcquireTexture(
        const RHITextureDesc& desc)
    {
        TransientTextureLease lease = AcquireTextureLease(desc);
        RHITexture* texture = lease.texture;
        if (!texture)
            return nullptr;

        const auto [it, inserted] =
            m_legacyTextureLeases.emplace(texture, std::move(lease));
        if (!inserted)
        {
            RVX_CORE_ERROR(
                "TransientResourcePool: duplicate legacy texture acquisition");
            return nullptr;
        }
        return it->first;
    }

    TransientTextureLease TransientResourcePool::AcquireTextureLease(
        const RHITextureDesc& desc, RenderWorkClass workClass)
    {
        return AcquireTextureLease(desc, workClass, false);
    }

    TransientTextureLease
    TransientResourcePool::AcquireTextureLeaseFromGraphicsBoundary(
        const RHITextureDesc& desc, RenderWorkClass workClass)
    {
        return AcquireTextureLease(desc, workClass, true);
    }

    TransientTextureLease TransientResourcePool::AcquireTextureLease(
        const RHITextureDesc& desc, RenderWorkClass workClass, bool requireGraphicsBoundary)
    {
        if (!m_impl->device)
        {
            return {};
        }

        if (!m_impl->budget)
            workClass = RenderWorkClass::Texture;
        else if (m_impl->budget->GetSnapshot().epoch != m_impl->budgetEpoch)
        {
            ++m_impl->stats.budgetRejections;
            return {};
        }
        const uint64 hash = HashTextureDesc(desc);
        const auto control =
            std::static_pointer_cast<TransientResourceLeaseControl>(m_impl);
        const auto range = m_impl->texturePool.equal_range(hash);
        for (auto it = range.first; !m_impl->budget && it != range.second; ++it)
        {
            // A descriptor match alone cannot keep an unusable queue
            // boundary alive. Preserve reserve slots that this acquisition
            // can actually use after normal completion.
            if (it->second.workClass == workClass &&
                AreRHITextureDescsEquivalent(it->second.desc, desc) &&
                (!requireGraphicsBoundary || IsGraphicsTextureBoundary(it->second.accessSnapshot)))
                it->second.lastUsedFrame = m_impl->currentFrame;
        }
        for (auto it = range.first; it != range.second; ++it)
        {
            if (it->second.workClass != workClass ||
                !AreRHITextureDescsEquivalent(it->second.desc, desc))
                continue;
            // Keep the complete frame-capacity cohort alive while this
            // descriptor remains active. Otherwise periodic eviction can
            // discard an unused reserve slot and force a late allocation the
            // first time two frame slots genuinely overlap.
            if (it->second.state == TransientResourceLeaseState::InFlight &&
                m_impl->CanReuse(it->second.availableAfter))
            {
                it->second.state = TransientResourceLeaseState::Free;
                it->second.availableAfter = {};
                if (m_impl->stats.inFlightTextureLeases > 0)
                    --m_impl->stats.inFlightTextureLeases;
                ++m_impl->stats.completionRetirementCount;
            }
            if (it->second.state == TransientResourceLeaseState::Free &&
                (!requireGraphicsBoundary ||
                 IsGraphicsTextureBoundary(it->second.accessSnapshot)))
            {
                it->second.state = TransientResourceLeaseState::Recording;
                it->second.generation =
                    AdvanceLeaseGeneration(it->second.generation);
                it->second.lastUsedFrame = m_impl->currentFrame;
                ++m_impl->stats.textureHits;
                ++m_impl->stats.texturesInUse;
                ++m_impl->stats.recordingTextureLeases;
                return TransientTextureLease(
                    control,
                    m_impl->poolIdentity,
                    it->second.slotId,
                    it->second.generation,
                    it->second.texture.Get(),
                    it->second.accessSnapshot,
                    true);
            }
        }

        const SlotCharge charge = m_impl->budget ? MeasureSlot(*m_impl->device, desc) : SlotCharge{};
        Impl::PooledTexture pooled;
        if (!m_impl->Admit(pooled, workClass, charge))
            return {};
        RHITextureRef texture = m_impl->device->CreateTexture(desc);
        if (!texture)
        {
            RVX_CORE_ERROR("TransientResourcePool: Failed to create texture");
            return {};
        }

        pooled.texture = std::move(texture);
        pooled.desc = desc;
        pooled.descHash = hash;
        pooled.lastUsedFrame = m_impl->currentFrame;
        pooled.memorySize = EstimateTextureMemory(desc);
        pooled.slotId = m_impl->nextSlotId++;
        pooled.generation = 1;
        pooled.state = TransientResourceLeaseState::Recording;
        pooled.accessSnapshot = MakeRHITextureAccessSnapshot(
            RHIResourceState::Undefined,
            RHIShaderStage::None,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Invalid);
        RHITexture* result = pooled.texture.Get();
        RHITextureAccessSnapshot accessSnapshot = pooled.accessSnapshot;
        const uint64 slotId = pooled.slotId;
        const uint32 generation = pooled.generation;
        m_impl->texturePool.emplace(hash, std::move(pooled));
        m_impl->RecordAllocation(charge);
        for (uint32 reserveIndex = 1U;
             !m_impl->budget && reserveIndex < m_impl->frameCapacity;
             ++reserveIndex)
        {
            Impl::PooledTexture reserve;
            RHITextureRef reserveTexture =
                m_impl->device->CreateTexture(desc);
            if (!reserveTexture)
            {
                RVX_CORE_WARN(
                    "TransientResourcePool: texture frame-capacity reserve failed for '{}'",
                    desc.debugName != nullptr ? desc.debugName : "");
                break;
            }
            reserve.texture = std::move(reserveTexture);
            reserve.desc = desc;
            reserve.descHash = hash;
            reserve.lastUsedFrame = m_impl->currentFrame;
            reserve.memorySize = EstimateTextureMemory(desc);
            reserve.slotId = m_impl->nextSlotId++;
            reserve.generation = 0;
            reserve.state = TransientResourceLeaseState::Free;
            reserve.accessSnapshot = MakeRHITextureAccessSnapshot(
                RHIResourceState::Undefined,
                RHIShaderStage::None,
                GPUQueueDomain::Graphics,
                RHIContentValidity::Invalid);
            m_impl->texturePool.emplace(hash, std::move(reserve));
        }
        ++m_impl->stats.textureMisses;
        ++m_impl->stats.texturesInUse;
        ++m_impl->stats.recordingTextureLeases;
        return TransientTextureLease(
            control,
            m_impl->poolIdentity,
            slotId,
            generation,
            result,
            std::move(accessSnapshot),
            false);
    }

    RHIBuffer* TransientResourcePool::AcquireBuffer(
        const RHIBufferDesc& desc)
    {
        TransientBufferLease lease = AcquireBufferLease(desc);
        RHIBuffer* buffer = lease.buffer;
        if (!buffer)
            return nullptr;

        const auto [it, inserted] =
            m_legacyBufferLeases.emplace(buffer, std::move(lease));
        if (!inserted)
        {
            RVX_CORE_ERROR(
                "TransientResourcePool: duplicate legacy buffer acquisition");
            return nullptr;
        }
        return it->first;
    }

    TransientBufferLease TransientResourcePool::AcquireBufferLease(
        const RHIBufferDesc& desc, RenderWorkClass workClass)
    {
        if (!m_impl->device)
        {
            return {};
        }

        if (!m_impl->budget)
            workClass = RenderWorkClass::Texture;
        else if (m_impl->budget->GetSnapshot().epoch != m_impl->budgetEpoch)
        {
            ++m_impl->stats.budgetRejections;
            return {};
        }
        const uint64 hash = HashBufferDesc(desc);
        const auto control =
            std::static_pointer_cast<TransientResourceLeaseControl>(m_impl);
        const auto range = m_impl->bufferPool.equal_range(hash);
        for (auto it = range.first; !m_impl->budget && it != range.second; ++it)
            if (it->second.workClass == workClass && SameBufferAllocation(it->second.desc, desc))
                it->second.lastUsedFrame = m_impl->currentFrame;
        for (auto it = range.first; it != range.second; ++it)
        {
            if (it->second.workClass != workClass || !SameBufferAllocation(it->second.desc, desc))
                continue;
            if (it->second.state == TransientResourceLeaseState::InFlight &&
                m_impl->CanReuse(it->second.availableAfter))
            {
                it->second.state = TransientResourceLeaseState::Free;
                it->second.availableAfter = {};
                if (m_impl->stats.inFlightBufferLeases > 0)
                    --m_impl->stats.inFlightBufferLeases;
                ++m_impl->stats.completionRetirementCount;
            }
            if (it->second.state == TransientResourceLeaseState::Free)
            {
                it->second.state = TransientResourceLeaseState::Recording;
                it->second.generation =
                    AdvanceLeaseGeneration(it->second.generation);
                it->second.lastUsedFrame = m_impl->currentFrame;
                ++m_impl->stats.bufferHits;
                ++m_impl->stats.buffersInUse;
                ++m_impl->stats.recordingBufferLeases;
                return TransientBufferLease(
                    control,
                    m_impl->poolIdentity,
                    it->second.slotId,
                    it->second.generation,
                    it->second.buffer.Get(),
                    it->second.accessSnapshot,
                    true);
            }
        }

        const SlotCharge charge = m_impl->budget ? MeasureSlot(*m_impl->device, desc) : SlotCharge{};
        Impl::PooledBuffer pooled;
        if (!m_impl->Admit(pooled, workClass, charge))
            return {};
        RHIBufferRef buffer = m_impl->device->CreateBuffer(desc);
        if (!buffer)
        {
            RVX_CORE_ERROR("TransientResourcePool: Failed to create buffer");
            return {};
        }

        pooled.buffer = std::move(buffer);
        pooled.desc = desc;
        pooled.descHash = hash;
        pooled.lastUsedFrame = m_impl->currentFrame;
        pooled.memorySize = EstimateBufferMemory(desc);
        pooled.slotId = m_impl->nextSlotId++;
        pooled.generation = 1;
        pooled.state = TransientResourceLeaseState::Recording;
        pooled.accessSnapshot = MakeRHIBufferAccessSnapshot(
            RHIResourceState::Undefined,
            RHIShaderStage::None,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Invalid);
        RHIBuffer* result = pooled.buffer.Get();
        RHIBufferAccessSnapshot accessSnapshot = pooled.accessSnapshot;
        const uint64 slotId = pooled.slotId;
        const uint32 generation = pooled.generation;
        m_impl->bufferPool.emplace(hash, std::move(pooled));
        m_impl->RecordAllocation(charge);
        for (uint32 reserveIndex = 1U;
             !m_impl->budget && reserveIndex < m_impl->frameCapacity;
             ++reserveIndex)
        {
            Impl::PooledBuffer reserve;
            RHIBufferRef reserveBuffer = m_impl->device->CreateBuffer(desc);
            if (!reserveBuffer)
            {
                RVX_CORE_WARN(
                    "TransientResourcePool: buffer frame-capacity reserve failed for '{}'",
                    desc.debugName != nullptr ? desc.debugName : "");
                break;
            }
            reserve.buffer = std::move(reserveBuffer);
            reserve.desc = desc;
            reserve.descHash = hash;
            reserve.lastUsedFrame = m_impl->currentFrame;
            reserve.memorySize = EstimateBufferMemory(desc);
            reserve.slotId = m_impl->nextSlotId++;
            reserve.generation = 0;
            reserve.state = TransientResourceLeaseState::Free;
            reserve.accessSnapshot = MakeRHIBufferAccessSnapshot(
                RHIResourceState::Undefined,
                RHIShaderStage::None,
                GPUQueueDomain::Graphics,
                RHIContentValidity::Invalid);
            m_impl->bufferPool.emplace(hash, std::move(reserve));
        }
        ++m_impl->stats.bufferMisses;
        ++m_impl->stats.buffersInUse;
        ++m_impl->stats.recordingBufferLeases;
        return TransientBufferLease(
            control,
            m_impl->poolIdentity,
            slotId,
            generation,
            result,
            std::move(accessSnapshot),
            false);
    }

    void TransientResourcePool::ReleaseTexture(RHITexture* texture)
    {
        RHITextureAccessSnapshot unknown = MakeRHITextureAccessSnapshot(
            RHIResourceState::Common,
            RHIShaderStage::All,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Unknown);
        ReleaseTexture(texture, unknown);
    }

    void TransientResourcePool::ReleaseTexture(
        RHITexture* texture,
        const RHITextureAccessSnapshot& finalAccess)
    {
        if (!texture)
        {
            return;
        }
        const auto it = m_legacyTextureLeases.find(texture);
        if (it == m_legacyTextureLeases.end())
        {
            // Transitional adapter for callers that acquired a typed lease but
            // still release through the old raw-pointer API. Generation-safe
            // production ownership uses TransientTextureLease directly.
            for (auto& [hash, pooled] : m_impl->texturePool)
            {
                static_cast<void>(hash);
                if (pooled.texture.Get() != texture ||
                    pooled.state != TransientResourceLeaseState::Recording)
                {
                    continue;
                }

                const bool submitted = m_impl->lastSubmission.count != 0;
                pooled.state = submitted
                    ? TransientResourceLeaseState::InFlight
                    : TransientResourceLeaseState::Free;
                pooled.availableAfter = submitted
                    ? m_impl->lastSubmission
                    : GPUCompletionToken{};
                pooled.accessSnapshot = finalAccess;
                if (m_impl->stats.texturesInUse > 0)
                    --m_impl->stats.texturesInUse;
                if (m_impl->stats.recordingTextureLeases > 0)
                    --m_impl->stats.recordingTextureLeases;
                if (submitted)
                    ++m_impl->stats.inFlightTextureLeases;
                return;
            }
            RVX_CORE_WARN(
                "TransientResourcePool: ReleaseTexture called on unknown texture");
            return;
        }

        const bool resolved = m_impl->lastSubmission.count != 0
            ? it->second.Commit(m_impl->lastSubmission, finalAccess)
            : it->second.AbortUnsubmitted();
        if (!resolved)
        {
            RVX_CORE_ERROR(
                "TransientResourcePool: legacy texture lease release failed closed");
            return;
        }
        m_legacyTextureLeases.erase(it);
    }

    void TransientResourcePool::ReleaseBuffer(RHIBuffer* buffer)
    {
        RHIBufferAccessSnapshot unknown = MakeRHIBufferAccessSnapshot(
            RHIResourceState::Common,
            RHIShaderStage::All,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Unknown);
        ReleaseBuffer(buffer, unknown);
    }

    void TransientResourcePool::ReleaseBuffer(
        RHIBuffer* buffer,
        const RHIBufferAccessSnapshot& finalAccess)
    {
        if (!buffer)
        {
            return;
        }
        const auto it = m_legacyBufferLeases.find(buffer);
        if (it == m_legacyBufferLeases.end())
        {
            // Transitional adapter for typed leases still released through
            // the old raw-pointer API. Removed with the legacy graph executor.
            for (auto& [hash, pooled] : m_impl->bufferPool)
            {
                static_cast<void>(hash);
                if (pooled.buffer.Get() != buffer ||
                    pooled.state != TransientResourceLeaseState::Recording)
                {
                    continue;
                }

                const bool submitted = m_impl->lastSubmission.count != 0;
                pooled.state = submitted
                    ? TransientResourceLeaseState::InFlight
                    : TransientResourceLeaseState::Free;
                pooled.availableAfter = submitted
                    ? m_impl->lastSubmission
                    : GPUCompletionToken{};
                pooled.accessSnapshot = finalAccess;
                if (m_impl->stats.buffersInUse > 0)
                    --m_impl->stats.buffersInUse;
                if (m_impl->stats.recordingBufferLeases > 0)
                    --m_impl->stats.recordingBufferLeases;
                if (submitted)
                    ++m_impl->stats.inFlightBufferLeases;
                return;
            }
            RVX_CORE_WARN(
                "TransientResourcePool: ReleaseBuffer called on unknown buffer");
            return;
        }

        const bool resolved = m_impl->lastSubmission.count != 0
            ? it->second.Commit(m_impl->lastSubmission, finalAccess)
            : it->second.AbortUnsubmitted();
        if (!resolved)
        {
            RVX_CORE_ERROR(
                "TransientResourcePool: legacy buffer lease release failed closed");
            return;
        }
        m_legacyBufferLeases.erase(it);
    }

    void TransientResourcePool::EvictUnused(uint32 frameThreshold)
    {
        uint32 evictedTextures = 0;
        uint32 evictedBuffers = 0;
        uint64 freedMemory = 0;
        for (auto it = m_impl->texturePool.begin();
             it != m_impl->texturePool.end();)
        {
            auto& pooled = it->second;
            if (m_impl->currentFrame - pooled.lastUsedFrame >= frameThreshold &&
                m_impl->CanEvict(pooled.state, pooled.availableAfter))
            {
                freedMemory += pooled.memorySize;
                m_impl->RetireTexture(pooled, pooled.availableAfter);
                if (pooled.state == TransientResourceLeaseState::InFlight &&
                    m_impl->stats.inFlightTextureLeases > 0)
                {
                    --m_impl->stats.inFlightTextureLeases;
                }
                it = m_impl->texturePool.erase(it);
                ++evictedTextures;
            }
            else
            {
                ++it;
            }
        }
        for (auto it = m_impl->bufferPool.begin();
             it != m_impl->bufferPool.end();)
        {
            auto& pooled = it->second;
            if (m_impl->currentFrame - pooled.lastUsedFrame >= frameThreshold &&
                m_impl->CanEvict(pooled.state, pooled.availableAfter))
            {
                freedMemory += pooled.memorySize;
                m_impl->RetireBuffer(pooled, pooled.availableAfter);
                if (pooled.state == TransientResourceLeaseState::InFlight &&
                    m_impl->stats.inFlightBufferLeases > 0)
                {
                    --m_impl->stats.inFlightBufferLeases;
                }
                it = m_impl->bufferPool.erase(it);
                ++evictedBuffers;
            }
            else
            {
                ++it;
            }
        }

        if (evictedTextures != 0 || evictedBuffers != 0)
        {
            RVX_CORE_DEBUG(
                "TransientResourcePool: Evicted {} textures, {} buffers, freed {} KB",
                evictedTextures,
                evictedBuffers,
                freedMemory / 1024);
        }
    }

    TransientResourcePool::Stats TransientResourcePool::GetStats() const
    {
        auto stats = m_impl->stats;
        if (m_impl->budget && m_impl->budget->GetSnapshot().epoch != m_impl->budgetEpoch)
        {
            stats.budgetRequirementBytes = 0;
            stats.budgetEstimatedBytes = 0;
        }
        return stats;
    }

    void TransientResourcePool::ResetFrameStats()
    {
        m_impl->stats.textureHits = 0;
        m_impl->stats.textureMisses = 0;
        m_impl->stats.bufferHits = 0;
        m_impl->stats.bufferMisses = 0;
        m_impl->stats.textureViewHits = 0;
        m_impl->stats.textureViewMisses = 0;
    }

    uint64 TransientResourcePool::HashTextureDesc(const RHITextureDesc& desc)
    {
        uint64 hash = 0;
        const auto hashCombine = [&hash](uint64 value)
        {
            hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
        };
        hashCombine(desc.width);
        hashCombine(desc.height);
        hashCombine(desc.depth);
        hashCombine(desc.mipLevels);
        hashCombine(desc.arraySize);
        hashCombine(static_cast<uint64>(desc.format));
        hashCombine(static_cast<uint64>(desc.dimension));
        hashCombine(static_cast<uint64>(desc.usage));
        hashCombine(static_cast<uint64>(desc.sampleCount));
        hashCombine(static_cast<uint64>(desc.optimizedClearValue.type));
        if (desc.optimizedClearValue.type == RHIOptimizedClearValueType::Color)
        {
            hashCombine(std::bit_cast<uint32>(desc.optimizedClearValue.color.r));
            hashCombine(std::bit_cast<uint32>(desc.optimizedClearValue.color.g));
            hashCombine(std::bit_cast<uint32>(desc.optimizedClearValue.color.b));
            hashCombine(std::bit_cast<uint32>(desc.optimizedClearValue.color.a));
        }
        else if (desc.optimizedClearValue.type ==
                 RHIOptimizedClearValueType::DepthStencil)
        {
            hashCombine(std::bit_cast<uint32>(
                desc.optimizedClearValue.depthStencil.depth));
            hashCombine(desc.optimizedClearValue.depthStencil.stencil);
        }
        return hash;
    }

    uint64 TransientResourcePool::HashBufferDesc(const RHIBufferDesc& desc)
    {
        uint64 hash = 0;
        const auto hashCombine = [&hash](uint64 value)
        {
            hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
        };
        hashCombine(desc.size);
        hashCombine(static_cast<uint64>(desc.usage));
        hashCombine(static_cast<uint64>(desc.memoryType));
        hashCombine(desc.stride);
        return hash;
    }

    uint64 TransientResourcePool::EstimateTextureMemory(
        const RHITextureDesc& desc)
    {
        uint64 bytesPerPixel = GetFormatBytesPerPixel(desc.format);
        if (bytesPerPixel == 0)
        {
            bytesPerPixel = 4;
        }

        uint64 totalSize = 0;
        uint32 width = desc.width;
        uint32 height = desc.height;
        uint32 depth = desc.depth;
        for (uint32 mip = 0; mip < desc.mipLevels; ++mip)
        {
            totalSize += static_cast<uint64>(width) * height * depth *
                         bytesPerPixel * desc.arraySize;
            width = std::max(1u, width / 2);
            height = std::max(1u, height / 2);
            depth = std::max(1u, depth / 2);
        }
        return totalSize * static_cast<uint32>(desc.sampleCount);
    }

    uint64 TransientResourcePool::EstimateBufferMemory(
        const RHIBufferDesc& desc)
    {
        return desc.size;
    }
} // namespace RVX
