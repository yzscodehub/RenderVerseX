#pragma once

/**
 * @file SceneRenderer.h
 * @brief Scene renderer - orchestrates render pass execution
 */

#include "Render/Renderer/SceneRendererTypes.h"
#include "Render/Renderer/ViewData.h"
#include "Render/Renderer/RenderScene.h"
#include "Render/RenderDiagnostics.h"
#include "Render/Features/RenderFeatureTypes.h"
#include "Render/GPUScene/GPUScenePublication.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Graph/TransientResourcePool.h"
#include "Render/Graph/ResourceViewCache.h"
#include "Render/Context/RenderContext.h"
#include "Render/GPUDriven/GPUCulling.h"
#include "Render/GPUDriven/GPUDrivenDiagnostics.h"
#include "Render/GPUDriven/GPUDrivenPolicy.h"
#include "Render/Resources/RenderResourceTypes.h"
#include "Render/Material/MaterialSystem.h"
#include "Render/Passes/IRenderPass.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Passes/MeshPassProcessor.h"
#include "Render/Policy/RenderFramePlanCompiler.h"
#include "Render/Policy/RenderPolicyDiagnostics.h"
#include "Render/Passes/CameraVelocityPass.h"
#include "Render/Passes/ObjectVelocityPass.h"
#include "Render/Passes/ParticleFeaturePass.h"
#include "Render/Passes/WaterFeaturePass.h"
#include "Render/Passes/RayTracedReflectionCompositePass.h"
#include "Render/Passes/RayTracedReflectionDenoisePass.h"
#include "Render/Passes/RayTracedReflectionPass.h"
#include "Render/Passes/RayTracedShadowPass.h"
#include "Render/Passes/ShadowPass.h"
#include "Render/PipelineCache.h"
#include "Render/PostProcess/PostProcessStack.h"
#include "Render/RayTracing/HybridRayTracingFramePlan.h"
#include "Render/RayTracing/RayTracingSceneManager.h"
#include "Render/Renderer/RenderDrawItem.h"
#include "Render/Renderer/RenderDrawPlan.h"
#include "Render/Submission/RenderInstanceBatchPlan.h"
#include "Render/Submission/DirectRasterReadbackQualification.h"
#include "Render/Qualification/QualificationCaptureBridge.h"
#include "Render/Qualification/RenderGraphPassTimingOwner.h"
#include "Render/Qualification/RenderQualityPerformanceSession.h"
#include "Render/Visibility/RenderVisibility.h"
#include "RenderContracts/FeatureRenderSnapshot.h"
#include "RenderContracts/RenderChannel.h"
#include "RenderContracts/RenderFeatureFactory.h"
#include "RenderContracts/RenderProxy.h"
#include "RenderContracts/RenderSceneUpdate.h"
#include "RHI/RHICapabilities.h"

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace RVX
{
    class FrameInstanceBatchCache;
    class FrameRasterCopyCache;
    class SceneDrawPreparation;
    class LightingFrameOwner;
    class RayTracingFrameOwner;
    class GPUDrivenFrameOwner;
    enum class GPUDrivenFrameFailureStage : uint8;
    enum class GPUDrivenGraphFailureInjection : uint8;
    class ReflectionFrameOwner;
    class RenderWorkBudget;
    class StaticLocalShadowCache;
    class SceneRendererEvidence;
    struct PreparedSceneDraws;
    /**
     * @brief Scene renderer - orchestrates rendering of a scene
     *
     * SceneRenderer is responsible for:
     * - Collecting renderable data from the World
     * - Setting up the RenderGraph with render passes
     * - Executing the render graph
     *
     * Usage:
     * @code
     * SceneRenderer renderer;
     * renderer.Initialize(renderContext);
     *
     * // Each frame
     * renderer.SetupView(camera, world);
     * renderer.Render();
     * @endcode
     */
    class SceneRenderer
    {
    public:
        SceneRenderer();
        explicit SceneRenderer(
            std::unique_ptr<IShaderProgramProvider> shaderProgramProvider);
        ~SceneRenderer();

        // Non-copyable
        SceneRenderer(const SceneRenderer&) = delete;
        SceneRenderer& operator=(const SceneRenderer&) = delete;

        // =====================================================================
        // Lifecycle
        // =====================================================================

        /**
         * @brief Initialize the scene renderer
         * @param renderContext The render context to use
         */
        void Initialize(RenderContext* renderContext,
                        RenderResourceRegistry* resourceRegistry,
                        RenderRetirementQueue* retirementQueue = nullptr,
                        bool graphicsOnlyForPassDiagnostics = false);

        void Initialize(RenderContext* renderContext,
                        RenderResourceRegistry* resourceRegistry,
                        RenderRetirementQueue* retirementQueue,
                        bool graphicsOnlyForPassDiagnostics,
                        std::shared_ptr<RenderWorkBudget> workBudget);

        /** @brief Bind optional validation build identity before frame execution. */
        void SetExecutionBuildIdentity(RenderExecutionBuildIdentity identity)
        {
            m_executionBuildIdentity = std::move(identity);
        }

        /** @brief Features of modules. Call it before Initialize. */
        void SetModuleFeatures(std::vector<RenderFeatureFactory> features) { m_moduleFeatures = std::move(features); }

        /**
         * @brief Shutdown and release resources
         */
        void Shutdown(bool deviceLost = false);

        /**
         * @brief Check if initialized
         */
        bool IsInitialized() const { return m_initialized; }

        // =====================================================================
        // Frame Setup
        // =====================================================================

        /** @brief Consume v5 frame state without constructing a v4 packet. */
        [[nodiscard]] RenderFrameApplyResult ApplyFrameV5(
            const RenderFramePacketV5& frame,
            const RenderSceneDatabase& scene,
            RenderResourceRegistry& registry);

        /** @brief Record the currently accepted packet into the active frame. */
        [[nodiscard]] RenderFrameExecutionResult RenderAcceptedFrame();

        /** @brief Collect the optional generated index and command evidence after an accepted capture. */
        [[nodiscard]] bool CompleteVirtualGeometryCapture(RenderFrameCaptureResult& result);
        /** Match optional display inputs after the same accepted Present and WaitIdle. */
        [[nodiscard]] bool CompleteDisplayCapture(RenderFrameCaptureResult& result);

        /** @brief Map the optional ToneMapping probe after its exact frame completes. */
        [[nodiscard]] bool CompleteToneMappingPixelProbe(
            uint64 requestId,
            uint64 frameSequence,
            RenderFramePixelProbeResult& outResult);

        /**
         * @brief Seal current recording ownership with the actual submission token.
         * @return True once physical ownership has transferred. Qualification
         * failures remain encoded in the execution receipt and do not undo an
         * already submitted swapchain image.
         */
        [[nodiscard]] bool NotifySubmission(const GPUCompletionToken& completion);

        /**
         * @brief Whether the transferred frame also satisfied its required
         * semantic execution contract.
         *
         * Ownership transfer and semantic qualification are intentionally
         * separate. A submitted swapchain image must still reach Present even
         * when a Required render feature fails its exact evidence contract.
         */
        [[nodiscard]] bool IsPendingSubmissionSemanticallyQualified()
            const noexcept;

        /** @brief Arm one post-fence GPU-scene culling qualification capture per lane. */
        [[nodiscard]] bool ArmGPUSceneCullingQualificationCapture();

        /** @brief Arm one post-fence Direct Opaque physical readback. */
        [[nodiscard]] bool ArmDirectOpaqueRasterReadbackQualificationCapture();

        /**
         * @brief Arm one complete same-frame GFX24 visual qualification bundle.
         *
         * This is independent from the legacy Color capture path. The actual
         * RenderGraph attachments are recorded only for the next accepted
         * frame and are mapped only after its exact graphics completion.
         */
        [[nodiscard]] bool ArmQualificationCaptureBundle();

        /** @brief Arm one fixed 60-warmup + 300-sample performance session. */
        [[nodiscard]] bool ArmRenderQualityPerformanceSession();
        /** @brief Project an asynchronous runtime admission failure to GFX24 diagnostics. */
        void RejectRenderQualityPerformanceSessionAdmission(
            const char* diagnostic) noexcept;

        /** @brief Bind exact Render-owner CPU phases after successful Present. */
        [[nodiscard]] bool RecordRenderQualityPerformanceCpuTiming(
            const RenderFrameIdentity& frameIdentity,
            const RenderQualityPerformanceCpuTiming& timing) noexcept;

        /** @brief Arm one explicit post-fence physical-exposure state probe. */
        [[nodiscard]] bool ArmExposureQualificationProbe();

        /** @brief Arm one exact-view physical GTAO visibility probe. */
        [[nodiscard]] bool ArmAmbientOcclusionQualificationProbe();

        /** @brief Arm one exact-view Toon lighting/outline qualification probe. */
        [[nodiscard]] bool ArmToonOutlineQualificationProbe();

        /** @brief Arm one exact-view Hi-Z reflection route-mask probe. */
        [[nodiscard]] bool ArmHiZReflectionQualificationProbe();

        /** @brief Poll accepted qualification fences without requiring a new frame. */
        void PollGPUSceneCullingQualificationCompletion(
            const RenderSubmissionTracker& tracker);

        /**
         * @brief Bind completion-owned Graphics terminal spans before pass timing.
         *
         * RenderSubsystem consumes RenderContext's source-bound Graphics
         * timing batch first, then this method binds those spans to the exact
         * GFX24 session slots and only afterwards polls per-pass readback.
         */
        void PollRenderQualityPerformanceCompletion(
            const RenderSubmissionTracker& tracker,
            const RenderGpuFrameTimingSampleBatch& graphicsTerminalSpans);

        /** @brief Whether completion-only owner polling remains required. */
        [[nodiscard]] bool HasPendingGPUSceneCullingQualificationCompletion()
            const noexcept;

        [[nodiscard]] bool HasPendingDirectOpaqueRasterReadbackQualificationCompletion()
            const noexcept;

        [[nodiscard]] bool HasPendingQualificationCaptureCompletion()
            const noexcept;

        [[nodiscard]] bool IsQualificationCaptureAwaitingGraphRecord()
            const noexcept;

        [[nodiscard]] const QualificationCaptureDiagnostics&
        GetQualificationCaptureDiagnostics() const noexcept;

        [[nodiscard]] std::shared_ptr<const QualificationCaptureBundle>
        GetQualificationCaptureBundle() const noexcept;

        [[nodiscard]] const RenderGraphPassTimingDiagnostics&
        GetQualificationPassTimingDiagnostics() const noexcept;

        [[nodiscard]] std::span<const RenderGraphPassTimingSample>
        GetQualificationPassTimingSamples() const noexcept;

        [[nodiscard]] bool HasPendingRenderQualityPerformanceCompletion()
            const noexcept;

        [[nodiscard]] bool IsRenderQualityPerformanceAwaitingFrame()
            const noexcept;

        [[nodiscard]] const RenderQualityPerformanceSessionDiagnostics&
        GetRenderQualityPerformanceDiagnostics() const noexcept;

        [[nodiscard]] std::shared_ptr<const RenderQualityPerformanceEvidence>
        GetRenderQualityPerformanceEvidence() const noexcept;

        [[nodiscard]] bool HasPendingExposureQualificationCompletion()
            const noexcept;

        [[nodiscard]] bool HasPendingAmbientOcclusionQualificationCompletion()
            const noexcept;

        [[nodiscard]] bool HasPendingToonOutlineQualificationCompletion()
            const noexcept;

        [[nodiscard]] bool HasPendingHiZReflectionQualificationCompletion()
            const noexcept;

        /** @brief Release current recording ownership when no GPU work was submitted. */
        void ReleaseUnsubmittedFrame();

        /** @brief Commit temporal history only after successful presentation. */
        void MarkAcceptedFramePresented(
            bool externalQualificationAccepted = true,
            bool terminalTimingBound = false);

        /** @brief Discard presentation candidates while submitted GPU work retires. */
        void DiscardUnpresentedFrame();

        /** @brief Sequence of the packet most recently presented. */
        uint64 GetLastPresentedFrameSequence() const
        {
            return m_renderScene.GetLastRenderedFrameSequence();
        }

        /** @brief Update the surface key used by temporal compatibility checks. */
        void SetSurfaceCompatibilityKey(uint64 key) noexcept;

        /** @brief Read-only diagnostics for persistent GPUScene publication. */
        [[nodiscard]] const GPUScenePublicationStats&
            GetGPUScenePublicationStats() const noexcept;

        /**
         * @brief Raw GPUScene uploader-attempt diagnostics.
         *
         * Host mapped-write receipt evidence is intentionally visible here
         * before a submission succeeds.  Consumers that need a completed-frame
         * view must use GetGPUSceneDiagnostics(), which gates GPU-copy and
         * direct-frame work on exact submission evidence.
         */
        [[nodiscard]] const GPUSceneUploadDiagnostics&
            GetGPUSceneUploadDiagnostics() const noexcept;

        /**
         * @brief Backend-neutral, informational completed-frame GPUScene snapshot.
         *
         * Per-frame upload/copy receipt values are unavailable until this
         * renderer has accepted the recording's exact submission token.
         */
        [[nodiscard]] GPUSceneDiagnostics GetGPUSceneDiagnostics() const noexcept;
        [[nodiscard]] GPUSceneBudgetDiagnostics GetGPUSceneBudgetDiagnostics() const noexcept;
        [[nodiscard]] bool HasPendingGPUSceneBudgetCompletion() const noexcept;
        void PollGPUSceneBudgetCompletions() noexcept;

        /** @brief Value-only retained-scene work counters for scale probes. */
        [[nodiscard]] RenderSceneRetainedStats
            GetRenderSceneRetainedStats() const noexcept
        {
            return m_renderScene.GetRetainedStats();
        }

        /** @brief Value-only draw-packet cache work counters for scale probes. */
        [[nodiscard]] RenderDrawPacketCacheStats
            GetRenderDrawPacketCacheStats() const noexcept
        {
            return m_renderScene.GetDrawPacketCacheStats();
        }

        /** @brief Explicitly discard CPU publication and resident GPUScene state. */
        void ClearGPUScene();

        /**
         * @brief Reset temporal histories on the next rendered view.
         *
         * Use after camera cuts, scene jumps, or other discontinuities where
         * reprojection history must not be reused.
         */
        void RequestTemporalHistoryReset();

        /**
         * @brief Check whether a temporal history reset is queued for the next view.
         */
        bool IsTemporalHistoryResetPending() const { return m_pendingTemporalHistoryReset; }

        /**
         * @brief Release frame resources that can hold swap chain back-buffer references before resizing.
         */
        void PrepareForSwapChainResize();

        /**
         * @brief Use an externally-owned color/depth target instead of the swap-chain back buffer.
         *
         * Set before SetupView() when the target dimensions should drive camera projection.
         * The caller owns target lifetime and must track the exported states reported by
         * GetExternalRenderTargetStats().
         */
        void SetExternalRenderTarget(const SceneRendererExternalTargetDesc& desc);

        /**
         * @brief Return rendering to the swap-chain back-buffer path.
         */
        void ClearExternalRenderTarget();

        /**
         * @brief Check whether an external render target has been requested.
         */
        bool HasExternalRenderTarget() const { return m_externalRenderTarget.colorTarget != nullptr; }

        /**
         * @brief Set the color render target
         * @param target The render target texture handle
         */
        void SetColorTarget(RGTextureHandle target) { m_viewData.colorTarget = target; }

        /**
         * @brief Set the depth render target
         * @param target The depth target texture handle
         */
        void SetDepthTarget(RGTextureHandle target) { m_viewData.depthTarget = target; }

        // =====================================================================
        // Rendering
        // =====================================================================

        /**
         * @brief Build and execute the render graph
         *
         * This builds the render graph by calling Setup on all registered passes,
         * compiles it, and executes it.
         */
        void Render();

        // =====================================================================
        // Pass Management
        // =====================================================================

        /**
         * @brief Add a render pass
         * @param pass The pass to add (takes ownership)
         */
        void AddPass(std::unique_ptr<IRenderPass> pass);

        /**
         * @brief Remove a render pass by name
         * @param name The name of the pass to remove
         * @return true if the pass was found and removed
         */
        bool RemovePass(const char* name);

        /**
         * @brief Clear all render passes
         */
        void ClearPasses();

        /**
         * @brief Get number of registered passes
         */
        size_t GetPassCount() const;

        /// Callback invoked after per-frame pass preparation and before RenderGraph build.
        using PreGraphPrepareCallback = std::function<void(const ViewData&)>;

        /// Register a pre-graph prepare callback by owner token.
        bool AddPreGraphPrepareCallback(const void* owner, PreGraphPrepareCallback callback);

        /// Remove a pre-graph prepare callback by owner token.
        bool RemovePreGraphPrepareCallback(const void* owner);

        /// Get number of registered pre-graph prepare callbacks.
        size_t GetPreGraphPrepareCallbackCount() const { return m_preGraphPrepareCallbacks.size(); }

        /// Execute pre-graph callbacks for focused validation without running a full frame.
        void RunPreGraphPrepareCallbacksForTesting() { RunPreGraphPrepareCallbacks(); }

        /// Replace the render graph for focused validation without initializing a full RenderContext.
        void SetRenderGraphForTesting(std::unique_ptr<RenderGraph> renderGraph)
        {
            m_renderGraph = std::move(renderGraph);
        }

        /// Build the render graph for focused validation without executing a full frame.
        void BuildRenderGraphForTesting()
        {
            BuildRenderGraph();
            RefreshFrameDiagnostics(false, false, true, false, nullptr);
        }

        /// Refresh frame diagnostics for focused validation without building a full RenderGraph.
        void RefreshFrameDiagnosticsForTesting(bool graphBuilt = false);

        /// Compile an empty/current prepared frame policy for lifecycle validation.
        void CompileRenderFramePlanForTesting() { CompileRenderFramePlan(); }

        /// Override the RHI capability source for focused feature/report tests.
        void SetRenderFeatureReportDeviceForTesting(IRHIDevice* device)
        {
            m_featureReportDeviceForTesting = device;
        }

        // =====================================================================
        // Accessors
        // =====================================================================

        /// Get the render graph
        RenderGraph* GetRenderGraph() { return m_renderGraph.get(); }
        const RenderGraph* GetRenderGraph() const { return m_renderGraph.get(); }

        /// Get the current view data
        ViewData& GetViewData() { return m_viewData; }
        const ViewData& GetViewData() const { return m_viewData; }

        /// Get the render scene
        RenderScene& GetRenderScene() { return m_renderScene; }
        const RenderScene& GetRenderScene() const { return m_renderScene; }

        /// Get the render context

        /// Get the pipeline cache
        PipelineCache* GetPipelineCache() { return m_pipelineCache.get(); }

        /// Get the material system
        MaterialSystem* GetMaterialSystem() { return m_materialSystem.get(); }

        /// Get the frame light manager.
        LightManager* GetLightManager() { return m_lightManager.get(); }
        const LightManager* GetLightManager() const { return m_lightManager.get(); }

        /// Get the clustered lighting frame data path.
        ClusteredLighting* GetClusteredLighting() { return m_clusteredLighting.get(); }
        const ClusteredLighting* GetClusteredLighting() const { return m_clusteredLighting.get(); }

        /// Get the transient resource pool
        TransientResourcePool* GetTransientResourcePool() { return m_transientResourcePool.get(); }

        /// Get the resource view cache
        ResourceViewCache* GetResourceViewCache() { return m_resourceViewCache.get(); }

        /// Get visible object indices
        const std::vector<uint32_t>& GetVisibleObjectIndices() const;

        /// Get scene collection path statistics.
        const SceneRenderCollectionStats& GetCollectionStats() const { return m_collectionStats; }

        /// Get render-facing feature extraction statistics.
        const SceneFeatureExtractionStats& GetFeatureExtractionStats() const { return m_featureExtractionStats; }

        /// Get the most recent render-facing feature snapshot.
        const RenderFeatureSnapshot& GetFeatureSnapshot() const
        {
            return *m_featureSnapshot;
        }

        /// Get render pass chain statistics from the last RenderGraph build.
        const SceneRenderPassChainStats& GetPassChainStats() const { return m_passChainStats; }

        /// Get runtime post-process statistics from the last RenderGraph build.
        const SceneRenderPostProcessStats& GetPostProcessStats() const { return m_postProcessStats; }

        /// Get external render-target import statistics from the last RenderGraph build.
        const SceneRendererExternalTargetStats& GetExternalRenderTargetStats() const
        {
            return m_externalRenderTargetStats;
        }

        /// Get local-light collection and frame binding statistics.
        const SceneLocalLightingStats& GetLocalLightingStats() const { return m_localLightingStats; }

        /// Get clustered-light build and upload statistics.
        const SceneClusteredLightingStats& GetClusteredLightingStats() const { return m_clusteredLightingStats; }

        /// Get aggregate frame diagnostics for editor/debug tooling.
        const SceneRendererFrameDiagnostics& GetFrameDiagnostics() const { return m_frameDiagnostics; }
        void PollDiffuseGICompletion();

        /** @brief CPU stage timings for the active accepted-frame recording. */
        [[nodiscard]] const SceneRendererCpuFrameTiming&
            GetCurrentCpuFrameTiming() const noexcept
        {
            return m_currentCpuFrameTiming;
        }

        /// Get the coherent modern-rendering feature capability report from the latest diagnostics refresh.
        const SceneRenderFeatureReport& GetRenderFeatureReport() const { return m_frameDiagnostics.featureReport; }

        /// Get versioned frame and RenderGraph diagnostics for editor/profiler tooling.
        const SceneRendererToolDiagnosticsSnapshot& GetToolDiagnosticsSnapshot() const
        {
            return m_toolDiagnosticsSnapshot;
        }

        /// Export the latest tool diagnostics snapshot as readable text for logs/debug panels.
        std::string ExportToolDiagnosticsText() const;

        /// Save the latest tool diagnostics snapshot as readable text.
        bool SaveToolDiagnosticsText(const char* filename) const;

        /// Export the latest RenderGraph from the tool diagnostics snapshot as Graphviz DOT.
        std::string ExportToolRenderGraphGraphviz() const;

        /// Save the latest RenderGraph from the tool diagnostics snapshot as Graphviz DOT.
        bool SaveToolRenderGraphGraphviz(const char* filename) const;

        /// Export the latest RenderGraph detailed diagnostics as readable text.
        std::string ExportToolRenderGraphDiagnosticsText() const;

        /// Save the latest RenderGraph detailed diagnostics as readable text.
        bool SaveToolRenderGraphDiagnosticsText(const char* filename) const;

        /// Export the latest RenderGraph detailed diagnostics as machine-readable JSON.
        std::string ExportToolRenderGraphDiagnosticsJson() const;

        /// Save the latest RenderGraph detailed diagnostics as machine-readable JSON.
        bool SaveToolRenderGraphDiagnosticsJson(const char* filename) const;

        /// Export the latest RHI capability report from the tool diagnostics snapshot as machine-readable JSON.
        std::string ExportToolRHICapabilityReportJson() const;

        /// Save the latest RHI capability report from the tool diagnostics snapshot as machine-readable JSON.
        bool SaveToolRHICapabilityReportJson(const char* filename) const;

        /// Export a machine-readable manifest for the latest tool diagnostics snapshot.
        std::string ExportToolDiagnosticsManifestJson(
            const SceneRendererToolDiagnosticsArtifactResult* artifacts = nullptr) const;

        /// Save a machine-readable manifest for the latest tool diagnostics snapshot.
        bool SaveToolDiagnosticsManifestJson(
            const char* filename,
            const SceneRendererToolDiagnosticsArtifactResult* artifacts = nullptr) const;

        /// Export a machine-readable summary of the saved tool diagnostics artifacts.
        std::string ExportToolDiagnosticsArtifactSummaryJson(
            const SceneRendererToolDiagnosticsArtifactResult* artifacts = nullptr) const;

        /// Save a machine-readable summary of the saved tool diagnostics artifacts.
        bool SaveToolDiagnosticsArtifactSummaryJson(
            const char* filename,
            const SceneRendererToolDiagnosticsArtifactResult* artifacts = nullptr) const;

        /// Save all tool diagnostics artifacts into a directory using a shared base name.
        SceneRendererToolDiagnosticsArtifactResult SaveToolDiagnosticsArtifacts(const char* directory,
                                                                               const char* baseName) const;

        /// Validate a saved primary diagnostics artifact bundle against its recorded hashes and sizes.
        static SceneRendererToolDiagnosticsArtifactValidationResult ValidateToolDiagnosticsArtifacts(
            const SceneRendererToolDiagnosticsArtifactResult& artifacts);

        /// Export a tool diagnostics artifact validation result as machine-readable JSON.
        static std::string ExportToolDiagnosticsArtifactValidationJson(
            const SceneRendererToolDiagnosticsArtifactValidationResult& validation);

        /// Save a tool diagnostics artifact validation result as machine-readable JSON.
        static bool SaveToolDiagnosticsArtifactValidationJson(
            const char* filename,
            const SceneRendererToolDiagnosticsArtifactValidationResult& validation);

        /// Get environment IBL binding statistics from the last view setup.
        const SceneEnvironmentIBLStats& GetEnvironmentIBLStats() const { return m_environmentIBLStats; }

        /// Get GPU-driven culling statistics from the last draw-list build.
        const SceneGPUDrivenCullingStats& GetGPUDrivenCullingStats() const;

        /// Resolve and apply the requested GPU-driven runtime policy.
        void SetGPUDrivenCullingMode(RenderGPUDrivenMode mode);
        RenderGPUDrivenMode GetGPUDrivenCullingMode() const { return m_gpuDrivenCullingMode; }
        const GPUDrivenPolicyDecision& GetGPUDrivenPolicyDecision() const
        {
            return m_gpuDrivenPolicyDecision;
        }
        const RenderPolicyDiagnostics& GetRenderPolicyDiagnostics() const
        {
            return m_renderPolicyDiagnostics;
        }

        /// Compatibility wrapper for callers that still use a binary override.
        void SetGPUDrivenCullingEnabled(bool enabled);
        bool IsGPUDrivenCullingEnabled() const { return m_gpuDrivenCullingEnabled; }
        void SetGPUDrivenCullingConfig(const GPUCullingConfig& config);
        GPUCullingConfig GetGPUDrivenCullingConfig() const;

        /// Get runtime ray-tracing scene acceleration-structure statistics.
        const RayTracingSceneManagerStats& GetRayTracingSceneStats() const;
        const HybridRayTracingFramePlan* GetHybridRayTracingFramePlan() const
            noexcept
        {
            return m_hybridRayTracingFramePlan.has_value()
                ? &*m_hybridRayTracingFramePlan : nullptr;
        }
        const HybridRayTracingExecutionReceipt*
        GetHybridRayTracingExecutionReceipt() const noexcept
        {
            return m_hybridRayTracingExecutionReceipt.has_value()
                ? &*m_hybridRayTracingExecutionReceipt : nullptr;
        }

        /// Get runtime camera velocity pass statistics.
        const CameraVelocityPassStats& GetCameraVelocityStats() const;

        /// Get runtime object velocity pass statistics.
        const ObjectVelocityPassStats& GetObjectVelocityStats() const;

          /// Get runtime particle feature pass statistics.
          const ParticleFeaturePassStats& GetParticleFeaturePassStats() const;
          /// Get runtime deterministic water feature pass statistics.
          const WaterFeaturePassStats& GetWaterFeaturePassStats() const;

        /// Get the current frame top-level acceleration structure, if prepared.
        RHIAccelerationStructure* GetRayTracingTopLevelAS() const;

        /// Get runtime ray-traced shadow pass statistics.
        const RayTracedShadowPassStats& GetRayTracedShadowStats() const;

        /// Get runtime ray-traced reflection pass statistics.
        const RayTracedReflectionPassStats& GetRayTracedReflectionStats() const;

        /// Get runtime ray-traced reflection denoise pass statistics.
        const RayTracedReflectionDenoisePassStats& GetRayTracedReflectionDenoiseStats() const;

        /// Get runtime ray-traced reflection composite pass statistics.
        const RayTracedReflectionCompositePassStats& GetRayTracedReflectionCompositeStats() const;

        /// Get aggregate runtime ray-tracing frame statistics.
        SceneRayTracingFrameStats GetRayTracingFrameStats() const;

        /// Apply runtime ray-tracing budget settings without mutating persistent quality settings.
        void ApplyRayTracingBudgetSettings(const SceneRayTracingBudgetSettings& settings);

        /// Get runtime ray-tracing budget settings.
        const SceneRayTracingBudgetSettings& GetRayTracingBudgetSettings() const;

        /// Get runtime post-process stack.
        PostProcessStack* GetPostProcessStack();
        const PostProcessStack* GetPostProcessStack() const;

        /// Apply runtime post-process settings.
        void ApplyPostProcessSettings(const PostProcessSettings& settings);

        /// Get runtime post-process settings.
        PostProcessSettings& GetPostProcessSettings() { return m_postProcessSettings; }
        const PostProcessSettings& GetPostProcessSettings() const { return m_postProcessSettings; }

        /// Apply persistent directional shadow quality settings.
        /// Invalid values are left to ShadowPass support checks and pipeline sanitizers.
        void ApplyShadowPassConfig(const ShadowPassConfig& config);

        /// Get persistent directional shadow quality settings.
        const ShadowPassConfig& GetShadowPassConfig() const { return m_shadowPassConfig; }

        /// Get draw items for material-aware passes
        const std::vector<RenderDrawItem>& GetOpaqueDrawItems() const;
        const std::vector<RenderDrawItem>& GetMaskedDrawItems() const;
        const std::vector<RenderDrawItem>& GetTransparentDrawItems() const;
        const SceneMeshPassPreparation& GetMeshPassPreparation() const;
        const RenderSceneDrawClassification& GetSceneDrawClassification() const;
        const RenderViewDrawPlan& GetRenderDrawPlan() const;
        RenderDrawPlanBuildCode GetRenderDrawPlanBuildCode() const noexcept;

    private:
        friend class SceneRendererTestAccess;

        /** @brief First irreversible GPU-driven failure observed while recording a frame. */
        using GPUDrivenFrameFailureStage = RVX::GPUDrivenFrameFailureStage;
        using GPUDrivenGraphFailureInjection = RVX::GPUDrivenGraphFailureInjection;

        void PrepareFrameApplyResources(RenderResourceRegistry& registry);
        [[nodiscard]] RenderFrameApplyResult FinalizeFrameApply(
            const RenderFramePacketV5& frame,
            RenderFrameApplyResult result,
            RenderResourceRegistry& registry);
        void RetireOwnerSnapshots(const GPUCompletionToken& completion);
        void PublishProvisionalFrameAccessSnapshots(
            const RHITextureAccessSnapshot* depthAccess,
            const RHITextureAccessSnapshot* backBufferAccess) noexcept;
        void ClearRecordingSubmissionBoundary() noexcept;
        void ClearBackBufferState() noexcept;
        void ConfirmProvisionalFrameAccessSnapshots() noexcept;
        void RestoreProvisionalFrameAccessSnapshots() noexcept;
        void UpdateEnvironmentIBLBindingDiagnostics(
            bool requested,
            bool textureIBLEnabled,
            std::string fallbackReason);
        void BuildRenderGraph();
        void SynchronizeGPUSceneUploader() noexcept;
        void ReclaimGPUSceneRetiredRows() noexcept;
        void PrepareRayTracingScene();
        [[nodiscard]] RayTracingSceneRecordInput AddRayTracingSceneBuildPass();
        void AddGPUDrivenCullingPass(
            const RenderPassRecordIdentity& recordIdentity);
        void CommitGPUDrivenAccessSnapshots();
        void BuildMaterialDrawLists();
        void ClearPreparedDrawState() noexcept;
        void CompileRenderFramePlan();
        void InvalidateRenderFramePlan();
        void ApplyRenderFramePlanProjection();
        void BuildGPUDrivenVisibilityInputs();
        void PrepareGPUDrivenGraphCullInputs();
        void ConfirmGPUDrivenActualTier();
        void FinalizeRenderExecutionReportStatus(bool graphExecuted) noexcept;
        [[nodiscard]] bool HasSubmissionFailure() const noexcept;
        void MarkGPUDrivenFrameFailure(GPUDrivenFrameFailureStage stage) noexcept;
        [[nodiscard]] static const char* GetGPUDrivenFrameFailureStageName(
            GPUDrivenFrameFailureStage stage) noexcept;
        void FinalizeFramePresentation(bool presentationAccepted,
                                       bool externalQualificationAccepted);
        void PreparePassesForFrame();
        /** Build and seal the single lighting selection consumed by all paths. */
        [[nodiscard]] bool PrepareLightingFramePlan(
            std::string& outDiagnostic);
        /** Build the plan-bound SSR -> probe -> IBL selection for this view. */
        [[nodiscard]] bool PrepareReflectionFramePlan(
            std::string& outDiagnostic);
        /** Build the generation-qualified point/spot atlas allocation and page plan. */
        [[nodiscard]] bool PrepareLocalShadowPlans(
            std::string& outDiagnostic);
        void ApplyRayTracingBudget(ShadowPassConfig& shadowConfig,
                                   RayTracedReflectionPassConfig& reflectionConfig,
                                   RayTracedReflectionDenoisePassConfig& denoiseConfig,
                                   bool shadowRequested,
                                   bool reflectionRequested,
                                   bool denoiseRequested);
        void SetupDefaultPostProcess();
        [[nodiscard]] bool SetupDefaultRenderFeatures();
        [[nodiscard]] bool EnsureDefaultRenderComposition();
        template <typename T>
        [[nodiscard]] T* FindCompositionPass() const noexcept;
        template <typename T>
        [[nodiscard]] T* FindPostProcessEffect() const noexcept;
        [[nodiscard]] RenderPassRegistry*
            GetRenderPassRegistry() const noexcept;
        SceneColorFormatPolicy ResolveSceneColorFormatPolicy(RHIFormat backBufferFormat,
                                                             bool postProcessActive) const;
        ToneMappingOutputColorSpace ResolveToneMappingOutputColorSpace(RHIFormat outputFormat) const;
        /** Validate the required Deferred HDR-to-surface presentation boundary. */
        [[nodiscard]] static bool ValidateDeferredToneMappingPresentationContract(
            const PostProcessStackExecuteStats& stats,
            RHIFormat backBufferFormat,
            std::string& outDiagnostic);
        /** Validate graph-owned execution evidence for the Deferred presentation transform. */
        [[nodiscard]] static bool ValidateDeferredToneMappingSemanticEvidence(
            const RenderGraph& graph,
            const PostProcessStackExecuteStats& stats,
            RHIFormat backBufferFormat,
            std::string& outDiagnostic);
        bool SupportsHDRSceneColor() const;
        void ResolveRenderTargetExtent(uint32& width, uint32& height) const;
        void RunPreGraphPrepareCallbacks();
        void EnsureDepthBuffer(uint32_t width, uint32_t height);
        enum class DiagnosticsUpdate : uint8
        {
            Recording,
            Submission
        };
        void RefreshFrameDiagnostics(bool renderAttempted,
                                     bool rendered,
                                     bool graphBuilt,
                                     bool graphCompiled,
                                     const char* skippedReason,
                                     DiagnosticsUpdate update = DiagnosticsUpdate::Recording);
        /** Refresh one accepted frame after its exact submission token is verified. */
        void RefreshSubmissionQualifiedFrameDiagnostics();
        void UpdateLiveMutationEvidence();
        void FreezeMutationEvidenceForPresentedFrame(bool sceneQualified);
        [[nodiscard]] bool BuildRenderQualityPerformanceHardwareIdentity(
            RenderQualityPerformanceHardwareIdentity& outIdentity) const noexcept;
        [[nodiscard]] bool CollectRenderQualityPerformanceTelemetry(
            const RenderFrameIdentity& frameIdentity,
            RenderQualityPerformanceFrameTelemetry& outTelemetry) const noexcept;
        [[nodiscard]] bool CollectRenderQualityCumulativeTrackedUploadBytes(
            uint64& outTrackedUploadBytes) const noexcept;
        void FreezePresentedMaterialBindingsForPresentedFrame();
        /**
         * @brief Evaluate a newly accepted packet against presentation-qualified
         * camera reprojection history.
         *
         * This is deliberately only a compatibility gate for ViewData's
         * previous projection. Individual effects retain ownership of their
         * own history resources and must report their own readiness.
         */
        void EvaluateAcceptedFrameHistory(
            const RenderFramePacketV5& frame,
            RenderFrameApplyResult& result) noexcept;
        /** @brief Drop a candidate that did not reach successful presentation. */
        void AbandonAcceptedFrameHistory() noexcept;
        /**
         * @brief Invalidate the independently published SSR route-mask result.
         *
         * A newly armed probe must not leave an older completion visible while
         * its exact source frame is still pending. This deliberately does not
         * affect the ordinary latest-presented reflection diagnostics.
         */
        void ClearHiZReflectionQualificationCompletion() noexcept;
        SceneRenderFeatureReport BuildRenderFeatureReport(const SceneRendererFrameDiagnostics& diagnostics) const;

        struct PreGraphPrepareCallbackEntry
        {
            const void* owner = nullptr;
            PreGraphPrepareCallback callback;
        };

        RenderContext* m_renderContext = nullptr;
        RenderResourceRegistry* m_renderResourceRegistry = nullptr;
        RenderRetirementQueue* m_retirementQueue = nullptr;
        std::unique_ptr<RenderSubmissionResourceBatch> m_submissionBatch;
        std::unique_ptr<RenderGraph> m_renderGraph;
        bool m_graphicsOnlyForPassDiagnostics = false;
        RGQueuePolicy m_recordedGraphQueuePolicy = RGQueuePolicy::PreferMultiQueue;
        std::unique_ptr<IShaderProgramProvider> m_shaderProgramProvider;
        std::unique_ptr<PipelineCache> m_pipelineCache;
        std::unique_ptr<MaterialSystem> m_materialSystem;
        std::unique_ptr<LightManager> m_lightManager;
        std::unique_ptr<ClusteredLighting> m_clusteredLighting;
        // A retained shadow texture is owned by the renderer, never by a
        // temporary graph recorder. The default remains transient.
        struct LocalShadowCapture;
        std::unique_ptr<LocalShadowCapture> m_localShadowCapture;
        std::unique_ptr<StaticLocalShadowCache> m_staticLocalShadows;
        std::shared_ptr<RenderWorkBudget> m_localShadowWorkBudget;
        uint64 m_localShadowBudgetEpoch = 0;
        uint32 m_localShadowSlotCount = 0;
        std::unique_ptr<TransientResourcePool> m_transientResourcePool;
        bool m_loggedInitialRenderGraphStats = false;
        std::unique_ptr<ResourceViewCache> m_resourceViewCache;
        std::unique_ptr<DefaultRenderComposition> m_defaultRenderComposition;
        std::unique_ptr<GPUDrivenFrameOwner> m_gpuDrivenFrameOwner;
        DirectRasterReadbackQualification m_directOpaqueRasterReadbackQualification;
        QualificationCaptureBridge m_qualificationCaptureBridge;
        std::shared_ptr<RenderGraphPassTimingOwner> m_qualificationPassTiming =
            std::make_shared<RenderGraphPassTimingOwner>();
        RenderQualityPerformanceSession m_qualityPerformanceSession{};
        std::unique_ptr<GPUSceneUpdate> m_gpuSceneUpdate;
        std::unique_ptr<GPUSceneUploader> m_gpuSceneUploader;
        uint64 m_lastGPUSceneResourceContentRevision = 0;
        bool m_forceFullGPUScenePublication = false;

        ViewData m_viewData;
        PrimaryDirectionalLightRecordInput m_primaryDirectionalLight;
        /** Immutable per-frame/per-view lighting truth shared by every pass. */
        std::unique_ptr<LightingFrameOwner> m_lightingFrameOwner;
        std::string m_lightingFramePlanFailureReason;
        /** Immutable local-light atlas allocation and per-page view contract. */

        std::string m_localShadowPlanFailureReason;
        /** Immutable per-frame/per-view reflection source and fallback truth. */
        std::unique_ptr<ReflectionFrameOwner> m_reflectionFrameOwner;
        std::unique_ptr<RayTracingFrameOwner> m_rayTracingFrameOwner;
        std::string m_reflectionFramePlanFailureReason;
        RenderScene m_renderScene;
        /**
         * @brief Presentation-qualified compatibility state for the current
         * mono view. This is not an owner for per-effect temporal textures.
         */
        std::unique_ptr<RenderViewHistoryCoordinator> m_viewHistoryCoordinator;
        /** @brief Candidate evaluated after acceptance but not yet presented. */
        std::optional<RenderViewHistoryIdentity> m_activeViewHistoryCandidate;
        /** Exact availability/reset decision for the active temporal candidate. */
        std::optional<RenderHistoryAvailability> m_activeViewHistoryAvailability;
        /** Raster jitter state that may become reusable only after Present. */
        struct PendingTemporalPresentationState
        {
            RenderViewHistoryIdentity historyIdentity{};
            RenderTemporalJitter jitter{};
            Mat4 jitteredViewProjection = Mat4Identity();
            Vec4 vegetationWind{0.0f};
        };
        std::optional<PendingTemporalPresentationState>
            m_pendingTemporalPresentationState;
        /** Last presentation-qualified raster temporal state. */
        std::optional<PendingTemporalPresentationState>
            m_presentedTemporalPresentationState;
        /** Exact submitted/presented source retained until exposure probe completion. */
        std::shared_ptr<GPUCompletionToken> m_exposureProbeCompletion;
        std::optional<RenderViewHistoryIdentity> m_exposureProbeHistoryIdentity;
        /** Immutable presented source receipt retained across later frames. */
        std::optional<RenderExecutionReceipt>
            m_exposureProbeSourceExecutionReceipt;
        bool m_exposureProbePresented = false;
        /** Exact submitted/presented source retained until the GTAO probe maps. */
        std::optional<RenderViewHistoryIdentity>
            m_ambientOcclusionProbeHistoryIdentity;
        std::optional<RenderExecutionReceipt>
            m_ambientOcclusionProbeSourceExecutionReceipt;
        bool m_ambientOcclusionProbeSubmissionAccepted = false;
        bool m_ambientOcclusionProbePresented = false;
        bool m_ambientOcclusionProbeAbandoned = false;
        /** Exact submitted/presented source retained until the outline probe maps. */
        std::optional<RenderExecutionReceipt>
            m_toonOutlineProbeSourceExecutionReceipt;
        bool m_toonOutlineProbeSubmissionAccepted = false;
        bool m_toonOutlineProbePresented = false;
        bool m_toonOutlineProbeAbandoned = false;
        /** Source evidence remains immutable until the SSR route-mask maps. */
        std::optional<RenderExecutionReceipt>
            m_reflectionProbeSourceExecutionReceipt;
        std::optional<RenderReflectionDiagnostics>
            m_reflectionProbeSourceDiagnostics;
        /**
         * @brief Generation and exact plan/view identity owned by the active
         * SSR route-mask probe. The SSR primitive owns the GPU readback; this
         * record prevents a late result from another arm from being published
         * against the current source pair.
         */
        struct HiZReflectionProbeBinding
        {
            uint64 generation = 0;
            RenderFrameIdentity frameIdentity{};
            RenderViewIdentity viewIdentity{};
            uint64 reflectionPlanIdentity = 0;
            uint64 lightingPlanIdentity = 0;
            uint64 configurationIdentity = 0;
            uint64 pipelineIdentity = 0;
            uint64 depthPyramidIdentity = 0;
            uint64 reflectionSurfaceIdentity = 0;
            uint64 exposureStateContentHash = 0;

            [[nodiscard]] bool IsBound() const noexcept
            {
                return generation != 0 && frameIdentity.IsValid() &&
                       viewIdentity.IsValid() &&
                       reflectionPlanIdentity != 0 &&
                       lightingPlanIdentity != 0 &&
                       configurationIdentity != 0 &&
                       pipelineIdentity != 0 &&
                       depthPyramidIdentity != 0 &&
                       reflectionSurfaceIdentity != 0 &&
                       exposureStateContentHash != 0;
            }
        };
        uint64 m_nextHiZReflectionProbeGeneration = 0;
        HiZReflectionProbeBinding m_hiZReflectionProbeBinding{};
        bool m_reflectionProbeSubmissionAccepted = false;
        bool m_reflectionProbePresented = false;
        bool m_reflectionProbeAbandoned = false;
        /** @brief One immutable feature snapshot shared by every view in the frame. */
        std::vector<RenderFeatureFactory> m_moduleFeatures;
        RenderChannelSet m_channels;
        std::shared_ptr<const RenderFeatureSnapshot> m_featureSnapshot =
            std::make_shared<const RenderFeatureSnapshot>();
        RenderProxySnapshot m_proxySnapshot;
        SceneRenderCollectionStats m_collectionStats;
        SceneFeatureExtractionStats m_featureExtractionStats;
        SceneRenderPassChainStats m_passChainStats;
        SceneRenderPostProcessStats m_postProcessStats;
        SceneRendererExternalTargetDesc m_externalRenderTarget;
        SceneRendererExternalTargetStats m_externalRenderTargetStats;
        SceneLocalLightingStats m_localLightingStats;
        SceneClusteredLightingStats m_clusteredLightingStats;
        SceneRendererFrameDiagnostics m_frameDiagnostics;
        RenderExecutionBuildIdentity m_executionBuildIdentity{};
        RenderExecutionReceipt m_lastAttemptedRenderExecutionReceipt{};
        RenderExecutionReceipt m_completedRenderExecutionReceipt{};
        std::optional<RenderExecutionReceipt> m_pendingRenderExecutionReceipt{};
        /** Finalized SSR data waits here until the matching frame presents. */
        std::optional<RenderReflectionDiagnostics>
            m_pendingReflectionDiagnostics{};
        /** Never overwritten by a later unpresented reflection recording. */
        RenderReflectionDiagnostics m_completedReflectionDiagnostics{};
        /** Immutable source-frame pair written only after route-mask completion. */
        RenderExecutionReceipt m_completedHiZReflectionQualificationReceipt{};
        RenderReflectionDiagnostics
            m_completedHiZReflectionQualificationDiagnostics{};
        std::string m_featureCompositionFailureReason{};
        std::unique_ptr<SceneRendererEvidence> m_evidence;
        SceneRendererCpuFrameTiming m_currentCpuFrameTiming{};
        uint64 m_pendingVisibilityAndDrawPlanningNanoseconds = 0;
        SceneRendererToolDiagnosticsSnapshot m_toolDiagnosticsSnapshot;
        uint64 m_frameDiagnosticsCounter = 0;
        /// Incremented for every graph recording so a frame-local handle slice
        /// can never be reused after RenderGraph::Clear().
        uint64 m_renderPassRecordEpoch = 0;
        std::shared_ptr<RenderPassRecordResults> m_activeRenderPassResults;
        /** Exact immutable palette resources consumed by the active recording. */
        std::shared_ptr<const RenderDeformationFrameResources>
            m_activeRenderDeformationResources;
        RenderPassRecordIdentity m_activeRenderPassIdentity{};
        /** Frozen physical RHI slot for the active Direct readback recording. */
        uint32 m_directOpaqueRasterReadbackSourceFrameSlot = RVX_INVALID_INDEX;
        /** Completion evidence must advance beyond this realized recording boundary. */
        uint64 m_recordingGraphicsSubmissionBaseline = 0;
        /** Tracker that issued the boundary; valid only while the recording is pending. */
        RenderSubmissionTracker* m_recordingSubmissionTracker = nullptr;
        bool m_hasRecordingSubmissionBoundary = false;
        /** Only submission-qualified work may appear in completed-frame telemetry. */
        bool m_submissionQualifiedFrameDiagnostics = false;
        IRHIDevice* m_featureReportDeviceForTesting = nullptr;
        SceneEnvironmentIBLStats m_environmentIBLStats;
        /** Accepted scene intent retained even when the current binding is incomplete. */
        bool m_environmentIBLRequested = false;
        RenderInstancingDiagnostics m_instancingDiagnostics;
        std::optional<HybridRayTracingFramePlan>
            m_hybridRayTracingFramePlan;
        HybridRayTracingExecutionObservation
            m_pendingHybridRayTracingObservation{};
        std::optional<HybridRayTracingExecutionReceipt>
            m_hybridRayTracingExecutionReceipt;
        bool m_diffuseGIEnabled = false;
        bool m_litReflectionsEnabled = false;
        uint32 m_diffuseGISamplesPerPixel = 1;
        RenderDiffuseGIDiagnosticView m_diffuseGIDiagnosticView = RenderDiffuseGIDiagnosticView::Beauty;
        SceneColorFormatPolicy m_sceneColorFormatPolicy;
        bool m_pendingTemporalHistoryReset = false;
        RenderGPUDrivenMode m_gpuDrivenCullingMode = RenderGPUDrivenMode::Auto;
        GPUDrivenPolicyDecision m_gpuDrivenPolicyDecision;
        bool m_gpuDrivenCullingEnabled = false;
        RenderPolicyDiagnostics m_renderPolicyDiagnostics;
        PostProcessSettings m_postProcessSettings;
        ShadowPassConfig m_shadowPassConfig;
        std::unique_ptr<SceneDrawPreparation> m_sceneDrawPreparation;
        std::shared_ptr<const PreparedSceneDraws> m_preparedSceneDraws;
        std::unique_ptr<FrameInstanceBatchCache> m_instanceBatchCache;
        std::shared_ptr<FrameRasterCopyCache> m_rasterCopyCache;
        std::vector<std::string> m_loggedUnsupportedPassNames;
        std::vector<PreGraphPrepareCallbackEntry> m_preGraphPrepareCallbacks;

        // Depth buffer
        RHITextureRef m_depthTexture;
        RHITextureViewRef m_depthTextureView;
        uint32_t m_depthWidth = 0;
        uint32_t m_depthHeight = 0;

        // Back buffer state tracking
        struct FrameAccessSnapshotRollback
        {
            struct ResourceTexture
            {
                RenderResourceHandle resource{};
                RHITextureAccessSnapshot access{};
            };

            bool pending = false;
            bool restoreDepth = false;
            RHITextureAccessSnapshot depthAccess;
            uint32 backBufferIndex = RVX_INVALID_INDEX;
            RHITextureAccessSnapshot backBufferAccess;
            std::vector<ResourceTexture> resourceTextures{};
        };

        std::vector<RHITextureAccessSnapshot> m_backBufferAccessSnapshots;
        RHITextureAccessSnapshot m_depthAccessSnapshot;
        FrameAccessSnapshotRollback m_frameAccessSnapshotRollback;
        std::vector<RenderGraphExternalTextureAccess>
            m_frameExternalTextureAccesses;
        RGTextureHandle m_depthGraphHandle;
        RGTextureHandle m_backBufferGraphHandle;
        uint32 m_activeBackBufferIndex = RVX_INVALID_INDEX;

        // Track swap chain dimensions to detect resize
        uint32_t m_lastSwapChainWidth = 0;
        uint32_t m_lastSwapChainHeight = 0;

        bool m_initialized = false;
    };

} // namespace RVX
