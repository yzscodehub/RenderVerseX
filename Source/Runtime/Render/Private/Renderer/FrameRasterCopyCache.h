#pragma once

#include "Render/Passes/RenderPassRecordContext.h"
#include "Renderer/SceneDrawPreparation.h"

#include <array>
#include <memory>
#include <mutex>
#include <tuple>
#include <utility>
#include <vector>

namespace RVX
{
    // The workers consume a finalized view, irrespective of whether it was
    // copied from a static frame or projected onto a new camera. This does
    // not authorize reuse of previous temporal coverage or packet results.
    [[nodiscard]] inline bool CanOverlapDirectPreparation(
        const PreparedSceneDraws& draws, const RenderFrameExecutionPlan& execution) noexcept
    {
        return (draws.reusedStaticPreparation || draws.reusedCameraIndependentPackets) &&
               execution.viewPolicy.selectedTier == GPUDrivenTier::Direct &&
               execution.viewPolicy.requestedMode == RenderGPUDrivenMode::ForceDisabled;
    }

    /** One spare set of empty CPU vectors per renderer. A graph may outlive
     * the renderer or release its last snapshot on a different thread. */
    class FrameRasterCopyCache final : public std::enable_shared_from_this<FrameRasterCopyCache>
    {
    public:
        class Staged final
        {
        public:
            [[nodiscard]] bool ReusedStorage() const noexcept { return m_reused; }

        private:
            friend class FrameRasterCopyCache;
            RenderPassFrameSnapshot::RasterCopies m_values;
            bool m_reused = false;
        };

        [[nodiscard]] Staged Prepare(const RenderFrameExecutionPlan& execution,
                                     const SceneRenderInstanceBatchPlans& batches,
                                     const PreparedSceneDraws& draws)
        {
            Staged stage;
            auto& copy = stage.m_values;
            {
                std::lock_guard lock(m_mutex);
                if (std::exchange(m_spare.available, false))
                {
                    copy.execution.packetReferences.swap(m_spare.references);
                    for (size_t i = 0; i < copy.plan.passes.size(); ++i)
                        copy.plan.passes[i].entries.swap(m_spare.entries[i]);
                    copy.opaque.swap(m_spare.opaque);
                    copy.masked.swap(m_spare.masked);
                    copy.transparent.swap(m_spare.transparent);
                    stage.m_reused = true;
                }
            }

            // Only capacity is reused. Validate the newly copied plan and
            // refresh visibility, transparent order and every frame identity.
            copy.execution = execution;
            copy.plan = draws.drawPlan;
            copy.validPlan = copy.plan.IsValid();
            copy.batches = batches;
            copy.visibility = draws.visibility;
            copy.opaque = draws.opaqueDrawItems;
            copy.masked = draws.maskedDrawItems;
            copy.transparent = draws.transparentDrawItems;
            return stage;
        }

        [[nodiscard]] std::shared_ptr<const RenderPassFrameSnapshot> Freeze(
            const RenderPassRecordContext& context, RenderPassRecordResults& results,
            Staged&& stage)
        {
            auto owner = std::make_shared<const Recording>(
                context, results, stage.m_values, weak_from_this());
            return {owner, &owner->snapshot};
        }

    private:
        struct Recording
        {
            Recording(const RenderPassRecordContext& context, RenderPassRecordResults& results,
                      RenderPassFrameSnapshot::RasterCopies& copies,
                      std::weak_ptr<FrameRasterCopyCache> cache)
                : snapshot(context, results, &copies), recycle(std::move(cache)) {}

            ~Recording()
            {
                if (auto cache = recycle.lock())
                    cache->Recycle(snapshot);
            }

            RenderPassFrameSnapshot snapshot;
            std::weak_ptr<FrameRasterCopyCache> recycle;
        };

        template<typename T>
        void Store(std::vector<T>& source, std::vector<T>& empty,
                   size_t byteLimit = 2 * 1024 * 1024) noexcept
        {
            if (source.capacity() <= byteLimit / sizeof(T))
            {
                source.clear();
                source.swap(empty);
                m_spare.available |= empty.capacity() != 0;
            }
        }

        void Recycle(RenderPassFrameSnapshot& snapshot) noexcept
        {
            std::lock_guard lock(m_mutex);
            if (m_spare.available)
                return;
            // References cover all four passes. Limit their combined array
            // to 4 MiB, and each of the other seven arrays to 2 MiB.
            Store(snapshot.executionPlan.packetReferences, m_spare.references, 4 * 1024 * 1024);
            for (size_t i = 0; i < snapshot.drawPlan.passes.size(); ++i)
                Store(snapshot.drawPlan.passes[i].entries, m_spare.entries[i]);
            Store(snapshot.opaqueDrawItems, m_spare.opaque);
            Store(snapshot.maskedDrawItems, m_spare.masked);
            Store(snapshot.transparentDrawItems, m_spare.transparent);
        }

        struct Spare
        {
            std::vector<RenderDrawPacketReference> references;
            std::array<std::vector<RenderPassDrawPlanEntry>,
                       std::tuple_size_v<decltype(RenderViewDrawPlan::passes)>> entries;
            std::vector<RenderDrawItem> opaque;
            std::vector<RenderDrawItem> masked;
            std::vector<RenderDrawItem> transparent;
            bool available = false;
        };
        std::mutex m_mutex;
        Spare m_spare;
    };
} // namespace RVX
