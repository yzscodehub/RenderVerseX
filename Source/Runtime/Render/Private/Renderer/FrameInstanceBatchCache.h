#pragma once

#include "Render/Submission/RenderInstanceBatchPlan.h"

#include <memory>

namespace RVX
{
    struct PreparedSceneDraws;

    /** One renderer's working storage. Graphs freeze independent value copies. */
    class FrameInstanceBatchCache final
    {
    public:
        void Clear() noexcept;
        void Prepare(const RenderFrameExecutionPlan& plan,
                     const SceneMeshPassPreparation& preparation,
                     const RenderVisibilityResult& visibility,
                     RenderInstancingMode mode);

        [[nodiscard]] const SceneRenderInstanceBatchPlans& GetPlans() const noexcept
        {
            return m_plans;
        }

    private:
        friend class FramePolicyCompiler;
        friend class SceneRenderer;
        friend class SceneRendererTestAccess;

        // One-shot handoff at frame apply. Pin the original immutable streams
        // until their identity has been checked, even if the scene rebuilds.
        struct PriorDirect
        {
            std::shared_ptr<const PreparedSceneDraws> draws;
            RenderFrameExecutionPlan plan;
        };
        PriorDirect m_priorDirect;
        // Only the renderer-owned compile path can authorize the next frame.
        uint64 m_partitionFrame = 0;
        [[nodiscard]] bool ReissuePartitions(const RenderFrameExecutionPlan& plan,
                                             const RenderVisibilityResult& visibility,
                                             const SceneMeshPassPreparation* changedView = nullptr);

        struct Lane
        {
            RenderPassExecutionPlan policy{};
            DirectDrawPacketBatch direct{};
            // Lazy unfiltered order for a sequence of camera-only views.
            RenderInstanceBatchPlan fullOrder{};
            std::vector<uint32> visibleIndices;

            void Project(const RenderFrameExecutionPlan& plan,
                         const RenderPassExecutionPlan& pass,
                         const MeshPassPacketStream& stream,
                         const RenderVisibilityResult& visibility,
                         RenderInstancingMode mode, RenderInstanceBatchPlan& output);
        };

        Lane m_depth;
        Lane m_opaque;
        Lane m_shadow;
        RenderInstancingMode m_mode = RenderInstancingMode::Disabled;
        uint32 m_viewOrdinal = 0;
        SceneRenderInstanceBatchPlans m_plans;
    };
} // namespace RVX
