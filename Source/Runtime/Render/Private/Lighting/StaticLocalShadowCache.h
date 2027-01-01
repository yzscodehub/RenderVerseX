#pragma once

#include "Core/Hash/SHA256.h"
#include "Render/Graph/RenderGraph.h"

#include <memory>

namespace RVX
{
    class LocalShadowAtlasPlan;
    class RenderRetirementQueue;
    class RenderScene;
    class RenderSubmissionTracker;
    class RenderWorkBudget;
    struct GPUCompletionToken;

    struct StaticLocalShadowKey
    {
        Hash::SHA256Digest digest{};
        std::shared_ptr<const RenderScene> objects;
    };

    struct StaticLocalShadowBinding
    {
        RGTextureHandle atlas{};
        uint64 frameSequence = 0;
        uint64 atlasPlanIdentity = 0;
        uint64 atlasGeneration = 0;
        uint64 instanceId = 0;
        uint64 sourceFrame = 0;
        uint32 layers = 0;
        uint64 reservedBytes = 0;
        bool reused = false;
    };

    // Render-owner thread only. One definition at a time. A nonempty key
    // certifies the full static caster, material, light and pipeline contract.
    class StaticLocalShadowCache final
    {
    public:
        StaticLocalShadowCache(IRHIDevice& device, RenderSubmissionTracker& tracker,
            RenderRetirementQueue& retirement, std::shared_ptr<RenderWorkBudget> budget, uint32 slotCount);
        ~StaticLocalShadowCache();
        StaticLocalShadowCache(const StaticLocalShadowCache&) = delete;
        StaticLocalShadowCache& operator=(const StaticLocalShadowCache&) = delete;

        // frameSlot is the synchronized RenderContext slot for this graph.
        // Out-of-range slots are rejected without disturbing other frames.
        [[nodiscard]] std::shared_ptr<const StaticLocalShadowBinding> Acquire(
            RenderGraph& graph, const LocalShadowAtlasPlan& plan, uint64 frame, uint32 frameSlot,
            const StaticLocalShadowKey& key);

        // Before graph reset. Success includes the renderer's exact current
        // shadow page/receiver evidence. Submission and presentation follow.
        // Each returns true only for its own accepted transition. No active
        // binding, a rejected transition or a discarded cache returns false.
        bool FinalizeGraph(const RenderGraph& graph, bool success);
        bool NotifySubmission(const GPUCompletionToken& completion);
        bool FinalizePresentation(uint64 frame, bool accepted);
        void Discard() noexcept;
        void Shutdown(bool deviceLost) noexcept;

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
