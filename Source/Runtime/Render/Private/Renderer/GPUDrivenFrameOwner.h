#pragma once

#include "Render/GPUDriven/GPUCulling.h"
#include "Render/GPUDriven/GPUDrivenPolicy.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Policy/RenderPolicyDiagnostics.h"
#include "Render/Renderer/SceneRendererTypes.h"

#include <atomic>
#include <memory>

namespace RVX
{
    class GPUSceneUpdate;
    class GPUSceneUploader;
    class PipelineCache;
    class RenderContext;
    class RenderResourceRegistry;
    class RenderScene;
    class RenderSubmissionResourceBatch;
    struct PreparedSceneDraws;
    struct RenderPassRecordContext;
    struct RenderPassRecordIdentity;
    struct ViewData;

    /** First irreversible GPU-driven recording failure for a frame. */
    enum class GPUDrivenFrameFailureStage : uint8
    {
        None = 0,
        Tier1FrameSlot,
        Tier1PacketRange,
        Tier1DrawGroup,
        Tier1Instance,
        Tier1FinalCount,
        Tier1Seal,
        TierConfirmationMissingTier1,
        TierConfirmationNoFallback,
        TierConfirmationResidentNotReady,
        GPUSceneLeaseAcquire,
        GPUSceneLeaseSeal,
        GPUSceneRasterBinding,
        PassRegistration,
        CullCommandRecording,
        RasterCommandRecording,
        AccessSnapshotCommit,
        GraphExecution,
        GraphAdoption,
    };

    enum class GPUDrivenGraphFailureInjection : uint8
    {
        None = 0,
        Acquire,
        Seal,
        Binding,
        PassRegistration,
    };

    /** Owns depth and opaque culling lanes from input upload through graph recording. */
    class GPUDrivenFrameOwner final
    {
    public:
        void InitializeLanes(RenderContext& context, IShaderProgramProvider* programs, uint32 frameSlotCount);
        void ShutdownLanes();
        void AdoptPlannedTier(const RenderFrameExecutionPlan* framePlan) noexcept;
        [[nodiscard]] bool RetainSubmissionResources(RenderSubmissionResourceBatch& batch);
        void BeginVisibilityPreparation(
            RenderContext* context, const PreparedSceneDraws& prepared,
            const RenderFrameExecutionPlan* framePlan, const GPUDrivenPolicyDecision& policy,
            bool enabled);
        void CompleteVisibilityMeasurement(
            const PreparedSceneDraws& prepared, const RenderFrameExecutionPlan* framePlan);
        void PrepareGPUDrivenGraphCullInputs(
            const PreparedSceneDraws& prepared, const RenderScene& scene,
            RenderContext* context, RenderResourceRegistry* resources,
            GPUSceneUpdate* sceneUpdate, const ViewData& view, bool enabled,
            RenderPolicyDiagnostics& diagnostics);
        void ConfirmGPUDrivenActualTier(
            const RenderFrameExecutionPlan* framePlan, GPUSceneUploader* uploader,
            RenderPolicyDiagnostics& diagnostics);
        void AddGPUDrivenCullingPass(
            const RenderPassRecordIdentity& recordIdentity, RenderGraph* graph,
            GPUSceneUploader* uploader, PipelineCache* pipelines,
            RenderSubmissionResourceBatch* submissionBatch, RenderContext* context,
            const ViewData& view, bool enabled, RenderPolicyDiagnostics& diagnostics);
        void PopulateRecordInputs(RenderPassRecordContext& passRecordContext) const;
        void CommitGPUDrivenAccessSnapshots(
            RenderGraph* graph, RenderPolicyDiagnostics& diagnostics);
        void MarkGPUDrivenFrameFailure(
            RenderPolicyDiagnostics& diagnostics, GPUDrivenFrameFailureStage stage) noexcept;

    private:
        friend class SceneRenderer;
        friend class SceneRendererTestAccess;

        // Each GPU-capable pass owns its instance/group/indirect/count stream.
        // Candidate extraction remains shared, but compaction and resource
        // lifetime are intentionally pass-local.
        std::unique_ptr<GPUCulling> m_depthGPUCulling;
        std::unique_ptr<GPUCulling> m_opaqueGPUCulling;
        struct GPUCullingGraphHandles
        {
            RGBufferHandle constants;
            RGBufferHandle instances;
            RGBufferHandle gpuSceneCandidates;
            RGBufferHandle gpuScenePrimitives;
            RGBufferHandle gpuSceneTransforms;
            RGBufferHandle instanceIndices;
            RGBufferHandle visibility;
            RGBufferHandle visibleInstances;
            RGBufferHandle indirectDraws;
            RGBufferHandle drawCount;
            std::shared_ptr<const GPUSceneRasterBindingSnapshot> gpuSceneRasterBinding;
            uint64 gpuSceneLeaseVersion = 0;
            bool gpuSceneRasterEnabled = false;

            bool IsValid() const
            {
                const bool commonHandles = constants.IsValid() &&
                       instanceIndices.IsValid() &&
                       visibility.IsValid() && visibleInstances.IsValid() &&
                       indirectDraws.IsValid() && drawCount.IsValid();
                if (!gpuSceneRasterEnabled)
                {
                    return commonHandles && instances.IsValid();
                }
                return commonHandles && gpuSceneCandidates.IsValid() &&
                       gpuScenePrimitives.IsValid() &&
                       gpuSceneTransforms.IsValid() &&
                       gpuSceneRasterBinding != nullptr &&
                       gpuSceneLeaseVersion != 0;
            }
        };

        struct GPUDrivenTierExecutionTestProbe
        {
            uint32 gpuSceneLeaseAcquireAttempts = 0;
            uint32 gpuSceneSealAttempts = 0;
            uint32 tierOneSealAttempts = 0;
            uint32 graphPassRegistrationAttempts = 0;
            uint64 depthGPUSceneLeaseVersion = 0;
            uint64 opaqueGPUSceneLeaseVersion = 0;
            GPUDrivenTier depthActualTier = GPUDrivenTier::Direct;
            GPUDrivenTier opaqueActualTier = GPUDrivenTier::Direct;
            bool frameFailed = false;
        };

        GPUCullingGraphHandles m_depthGPUCullingGraphHandles;
        GPUCullingGraphHandles m_opaqueGPUCullingGraphHandles;
        std::shared_ptr<GPUCullingRecordedState> m_depthGPUCullingRecordedState;
        std::shared_ptr<GPUCullingRecordedState> m_opaqueGPUCullingRecordedState;
        bool m_depthGPUCullingFramePrepared = false;
        bool m_opaqueGPUCullingFramePrepared = false;
        bool m_gpuSceneCullingCommandRecordingFailed = false;
        bool m_gpuDrivenTier1PreparationFailed = false;
        bool m_gpuDrivenFrameFailure = false;
        GPUDrivenFrameFailureStage m_gpuDrivenFrameFailureStage =
            GPUDrivenFrameFailureStage::None;
        GPUDrivenTier m_confirmedGPUDrivenTier = GPUDrivenTier::Direct;
        GPUDrivenGraphFailureInjection m_gpuDrivenGraphFailureInjection =
            GPUDrivenGraphFailureInjection::None;
        GPUDrivenTierExecutionTestProbe m_gpuDrivenTierExecutionTestProbe{};
        std::shared_ptr<std::atomic_bool> m_gpuSceneRasterCommandRecordingFailed;
        SceneGPUDrivenCullingStats m_gpuDrivenCullingStats{};
    };
} // namespace RVX
