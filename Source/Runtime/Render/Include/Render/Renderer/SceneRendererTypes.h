#pragma once

/** Public renderer values and diagnostics, independent of the facade. */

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
#include <unordered_map>
#include <utility>
#include <vector>

namespace RVX
{
    inline constexpr RHIFormat RVX_SCENE_COLOR_HDR_FORMAT = RHIFormat::RGBA16_FLOAT;

    class BloomPass;
    class CameraVelocityPass;
    class ClusteredLighting;
    class ObjectVelocityPass;
    class ChromaticAberrationPass;
    class ColorGradingPass;
    class FXAAPass;
    class FilmGrainPass;
    class LightManager;
    class VignettePass;
    class IRenderPass;
    class IShaderProgramProvider;
    class DepthPrepass;
    class OpaquePass;
    class ParticleFeaturePass;
    class WaterFeaturePass;
    class DefaultRenderComposition;
    class ReflectionFramePlan;
    class LocalShadowFramePlan;
    class LocalShadowAtlasPlan;
    class LocalShadowPass;
    class DeferredLightingPass;
    class RenderPassRegistry;
    class RenderRetirementQueue;
    class RenderResourceRegistry;
    class RenderSceneDatabase;
    class RenderViewHistoryCoordinator;
    class RenderSubmissionResourceBatch;
    class RenderSubmissionTracker;
    class GPUSceneUpdate;
    class GPUSceneUploader;
    class RayTracedReflectionCompositePass;
    class RayTracedReflectionDenoisePass;
    class RayTracedReflectionPass;
    class RayTracedShadowPass;
    class ScreenSpaceOutlinePass;
    class ShadowPass;
    class SkyboxPass;
    class ToneMappingPass;
    class TransparentPass;
    class TAA;
    struct GPUCompletionToken;
    struct RenderGpuFrameTimingSampleBatch;

    enum class SceneRenderCollectionPath : uint8
    {
        None = 0,
        Proxy,
        SceneManagerDirect,
        ProxyRejected
    };

    struct SceneRenderCollectionStats
    {
        SceneRenderCollectionPath lastPath = SceneRenderCollectionPath::None;
        uint64 proxyFrameCount = 0;
        uint64 legacyFallbackFrameCount = 0;
        uint64 sceneManagerDirectFrameCount = 0;
        uint64 rejectedProxyFrameCount = 0;
        size_t lastProxyPrimitiveCount = 0;
        size_t lastProxyLightCount = 0;
        uint64 lastFallbackOwnerId = 0;
        std::string lastFallbackReason;
        bool lastFallbackSuppressed = false;
    };

    struct SceneFeatureExtractionStats
    {
        bool attempted = false;
        bool usedProviderPath = false;
        bool requiresLegacyFallback = false;
        uint32 snapshotSchemaVersion = RVX_RENDER_FEATURE_SNAPSHOT_SCHEMA_VERSION;
        uint64 snapshotSequence = 0;
        bool snapshotComplete = false;
        size_t providerCount = 0;
        size_t skippedProviderCount = 0;
        size_t particleItemCount = 0;
        size_t particleMetadataOnlyCount = 0;
        size_t particleCpuPacketReadyCount = 0;
        size_t particleSortingSupportedCount = 0;
        size_t waterItemCount = 0;
        size_t terrainItemCount = 0;
        uint64 fallbackOwnerId = 0;
        std::string fallbackReason;
    };

    struct SceneRenderPassChainStats
    {
        uint64 frameCount = 0;
        size_t registeredPassCount = 0;
        size_t graphPassCount = 0;
        size_t skippedDisabledPassCount = 0;
        size_t skippedUnsupportedPassCount = 0;
        std::vector<RenderPassStatus> passStatuses;
    };

    struct SceneColorFormatPolicy
    {
        RHIFormat requestedSceneColorFormat = RVX_SCENE_COLOR_HDR_FORMAT;
        RHIFormat actualSceneColorFormat = RHIFormat::Unknown;
        RHIFormat backBufferFormat = RHIFormat::Unknown;
        RHIFormat toneMappingOutputFormat = RHIFormat::Unknown;
        ToneMappingOutputColorSpace toneMappingOutputColorSpace = ToneMappingOutputColorSpace::SRGB;
        bool hdrSceneColorEnabled = false;
        std::string hdrFallbackReason;
    };

    struct SceneRenderPostProcessStats
    {
        uint64 frameCount = 0;
        bool sceneColorStagingUsed = false;
        bool directToBackBuffer = true;
        uint32 sceneColorWidth = 0;
        uint32 sceneColorHeight = 0;
        RHIFormat sceneColorFormat = RHIFormat::Unknown;
        RHIFormat requestedSceneColorFormat = RVX_SCENE_COLOR_HDR_FORMAT;
        RHIFormat actualSceneColorFormat = RHIFormat::Unknown;
        RHIFormat backBufferFormat = RHIFormat::Unknown;
        RHIFormat toneMappingOutputFormat = RHIFormat::Unknown;
        ToneMappingOutputColorSpace toneMappingOutputColorSpace = ToneMappingOutputColorSpace::SRGB;
        bool hdrSceneColorEnabled = false;
        std::string hdrFallbackReason;
        bool frameInputDepthAvailable = false;
        bool frameInputVelocityAvailable = false;
        /**
         * @brief Presentation-qualified camera reprojection compatibility;
         * not a claim that any effect-owned temporal texture exists.
         */
        bool frameInputTemporalHistoryAvailable = false;
        PostProcessStackExecuteStats stackStats;
    };

    struct SceneRendererExternalTargetDesc
    {
        RHITextureRef colorTarget;
        RHITextureRef depthTarget;
        RHIResourceState colorInitialState = RHIResourceState::ShaderResource;
        RHIResourceState colorFinalState = RHIResourceState::ShaderResource;
        RHIResourceState depthInitialState = RHIResourceState::DepthWrite;
        RHIResourceState depthFinalState = RHIResourceState::DepthWrite;

        bool IsValid() const;
    };

    struct SceneRendererExternalTargetStats
    {
        bool requested = false;
        bool active = false;
        bool importedColor = false;
        bool importedDepth = false;
        uint32 width = 0;
        uint32 height = 0;
        RHIFormat colorFormat = RHIFormat::Unknown;
        RHIFormat depthFormat = RHIFormat::Unknown;
        RHIResourceState colorInitialState = RHIResourceState::Undefined;
        RHIResourceState colorFinalState = RHIResourceState::Undefined;
        RHIResourceState depthInitialState = RHIResourceState::Undefined;
        RHIResourceState depthFinalState = RHIResourceState::Undefined;
        std::string fallbackReason;
    };

    struct SceneGPUDrivenCullingStats
    {
        bool policyDecisionAvailable = false;
        GPUDrivenPolicyDecision policyDecision;
        bool enabled = false;
        bool fallbackUsed = false;
        bool graphPassAdded = false;
        bool graphPassRecorded = false;
        uint32 gpuCullingGraphPassCount = 0;
        bool gpuExecutionRecorded = false;
        bool executionDecisionAvailable = false;
        GPUCullingExecutionDecision executionDecision;
        uint32 inputOpaqueDrawItemCount = 0;
        uint32 inputMaskedDrawItemCount = 0;
        uint32 outputOpaqueDrawItemCount = 0;
        uint32 outputMaskedDrawItemCount = 0;
        uint32 cullableOpaqueDrawItemCount = 0;
        uint32 cullableMaskedDrawItemCount = 0;
        uint32 graphInputDrawItemCount = 0;
        uint32 visibilityCandidateCount = 0;
        uint32 cpuVisibleCandidateCount = 0;
        uint32 passVisibilityCandidateCount = 0;
        uint32 gpuPlannedVisibilityCandidateCount = 0;
        uint32 invalidVisibilityBoundsCount = 0;
        uint32 gpuDeferredVisibilityCandidateCount = 0;
        bool gpuVisibilityReadbackPerformed = false;
        bool occlusionRequestedButUnavailable = false;
        uint64 instanceUploadBytes = 0;
        uint64 gpuSceneCandidateUploadBytes = 0;
        /** @brief Sum of per-lane active-row indirection bytes copied this frame. */
        uint64 activeRowUploadBytes = 0;
        /** @brief Active logical rows across Depth and Opaque owners. */
        uint32 activeRowCount = 0;
        /** @brief Highest sparse physical row touched by either owner. */
        uint32 activeRowHighWatermark = 0;
        uint32 instancePatchedRowCount = 0;
        uint32 gpuSceneCandidatePatchedRowCount = 0;
        uint32 activeRowPatchedRowCount = 0;
        /** @brief Cumulative explicit full streams, observed as monotonic counters. */
        uint64 instanceFullMaterializationCount = 0;
        uint64 gpuSceneCandidateFullMaterializationCount = 0;
        uint64 activeRowFullMaterializationCount = 0;
        uint64 continuityFullMaterializationCount = 0;
        uint64 capacityFullMaterializationCount = 0;
        uint64 directRasterInstanceUploadBytes = 0;
        uint64 directRasterInstanceIndexUploadBytes = 0;
        RenderUploadWorkDiagnostics canonicalInstanceUploadWork{};
        RenderUploadWorkDiagnostics canonicalCandidateUploadWork{};
        RenderUploadWorkDiagnostics canonicalActiveRowUploadWork{};
        RenderUploadWorkDiagnostics directRasterInstanceUploadWork{};
        RenderUploadWorkDiagnostics directRasterIndexUploadWork{};
        /** @brief Successfully committed Direct-lane instance rows this frame. */
        uint32 directRasterInstancePatchedRowCount = 0;
        /** @brief Successfully committed Direct-lane draw-order rows this frame. */
        uint32 directRasterIndexPatchedRowCount = 0;
        /** @brief Sum of active Direct stream rows across raster pass owners. */
        uint32 directRasterActiveInstanceCount = 0;
        /** @brief Sum of Direct stream capacities across raster pass owners. */
        uint32 directRasterActiveInstanceCapacity = 0;
        /** @brief Direct streams that fully materialized instance rows this frame. */
        uint32 directRasterInstanceFullMaterializationCount = 0;
        /** @brief Direct streams that fully materialized draw-order rows this frame. */
        uint32 directRasterIndexFullMaterializationCount = 0;
        MeshPassProcessorStats opaqueMeshPassProcessorStats;
        uint32 skippedMissingGpuDataCount = 0;
        bool gpuVisibilityCountsAvailable = false;
        uint32 visibleCullableDrawItemCount = 0;
        uint32 frustumCulledDrawItemCount = 0;
        uint32 distanceCulledDrawItemCount = 0;
        uint32 cpuReferenceVisibleCullableDrawItemCount = 0;
        uint32 cpuReferenceCulledDrawItemCount = 0;
        bool opaqueIndirectRequested = false;
        bool opaqueCullingReady = false;
        bool opaquePipelineReady = false;
        bool opaqueIndirectEligible = false;
        bool opaqueIndirectSubmitted = false;
        uint32 opaqueDirectDrawCount = 0;
        uint32 opaqueGpuDrivenIndirectBatchCount = 0;
        uint32 opaqueGpuDrivenSubmittedSourcePacketCount = 0;
        uint32 opaqueGpuDrivenIndirectSubmittedDrawUpperBound = 0;
        bool opaqueGpuDrivenExecutedDrawCountAvailable = false;
        uint32 opaqueGpuDrivenIndirectDrawCount = 0;
        GPUDrivenDrawFallbackReason opaqueFallbackReason =
            GPUDrivenDrawFallbackReason::Disabled;
        /** Actual Direct Opaque resident-index raster transcript. */
        RasterTranscriptDigest directOpaqueRasterTranscript{};
        DirectRasterReadbackQualificationDiagnostics
            directOpaqueRasterReadbackQualification{};
        GPUSceneCullingQualificationDiagnostics gpuSceneDepthQualification{};
        GPUSceneCullingQualificationDiagnostics gpuSceneOpaqueQualification{};
    };

    inline constexpr uint32 RVX_SCENE_RENDER_FEATURE_REPORT_SCHEMA_VERSION = 2;
    inline constexpr uint32 RVX_SCENE_RENDERER_FRAME_DIAGNOSTICS_SCHEMA_VERSION = 9;
    inline constexpr uint32 RVX_SCENE_RENDERER_TOOL_DIAGNOSTICS_SCHEMA_VERSION = 29;
    inline constexpr uint32 RVX_SCENE_RENDERER_TOOL_ARTIFACT_SUMMARY_SCHEMA_VERSION = 24;
    inline constexpr uint32 RVX_SCENE_RENDERER_TOOL_ARTIFACT_VALIDATION_SCHEMA_VERSION = 25;

    enum class SceneRenderFeature : uint8
    {
        PBR = 0,
        Shadows,
        IBL,
        PostProcess,
        GPUDriven,
        Instancing,
        RayTracing,
    };

    enum class SceneRenderFeatureStatus : uint8
    {
        Unknown = 0,
        Supported,
        Fallback,
        Unsupported,
        Skipped,
    };

    const char* GetSceneRenderFeatureName(SceneRenderFeature feature);
    const char* GetSceneRenderFeatureStatusName(SceneRenderFeatureStatus status);

    struct SceneRenderFeatureCapability
    {
        SceneRenderFeature feature = SceneRenderFeature::PBR;
        SceneRenderFeatureStatus status = SceneRenderFeatureStatus::Unknown;
        bool requested = false;
        bool supported = false;
        bool enabled = false;
        bool fallbackUsed = false;
        bool renderGraphBacked = false;
        bool rhiCapabilityKnown = false;
        std::string requiredCapability;
        std::string diagnosticMessage;
        uint32 graphPassCount = 0;
        uint64 estimatedWorkItems = 0;
    };

    struct SceneRenderFeatureReport
    {
        uint32 schemaVersion = RVX_SCENE_RENDER_FEATURE_REPORT_SCHEMA_VERSION;
        std::vector<SceneRenderFeatureCapability> features;
        uint32 supportedCount = 0;
        uint32 fallbackCount = 0;
        uint32 unsupportedCount = 0;
        uint32 skippedCount = 0;
        uint32 unknownCount = 0;
    };

    struct SceneRendererFrameDiagnostics
    {
        uint32 schemaVersion = RVX_SCENE_RENDERER_FRAME_DIAGNOSTICS_SCHEMA_VERSION;
        uint64 frameCount = 0;
        bool renderAttempted = false;
        bool rendered = false;
        bool graphBuilt = false;
        bool graphCompiled = false;
        bool graphCompileValid = true;
        bool graphExecutionSkipped = false;
        std::string skippedReason;
        /** @brief Latest graph/execution attempt, including fail-closed evidence. */
        RenderExecutionReceipt attemptedExecutionReceipt{};
        /** @brief Last successfully presented frame; never overwritten by a failed attempt. */
        RenderExecutionReceipt presentedExecutionReceipt{};
        /** @brief Completion-qualified cumulative mutation evidence. */
        RenderMutationEvidenceDiagnostics mutationEvidence{};
        /** Exact material generations used by the most recently presented frame. */
        bool presentedMaterialBindingsAvailable = false;
        bool presentedMaterialBindingsOverflow = false;
        std::vector<RenderPresentedMaterialBindingReceipt>
            presentedMaterialBindings{};
        bool presentedSkinningPalettesAvailable = false;
        bool presentedSkinningPalettesOverflow = false;
        std::vector<RenderPresentedSkinningPaletteReceipt>
            presentedSkinningPalettes{};

        uint32 renderGraphTotalPasses = 0;
        uint32 renderGraphCulledPasses = 0;
        uint32 renderGraphBarrierCount = 0;
        uint32 renderGraphTextureBarrierCount = 0;
        uint32 renderGraphBufferBarrierCount = 0;
        uint32 renderGraphValidationWarningCount = 0;
        uint32 renderGraphValidationErrorCount = 0;
        float renderGraphMemorySavingsPercent = 0.0f;

        size_t renderSceneObjectCount = 0;
        size_t renderSceneLightCount = 0;
        size_t visibleObjectCount = 0;
        size_t opaqueDrawItemCount = 0;
        size_t maskedDrawItemCount = 0;
        size_t transparentDrawItemCount = 0;
        uint32 transparentRejectedNonFiniteDepthCount = 0;
        bool transparentOrderValid = true;
        uint64 transparentOrderHash = 0;
        uint32 transparentCandidateDrawItemCount = 0;
        uint32 transparentPreparedDrawItemCount = 0;
        uint32 transparentExecutedPacketCount = 0;
        uint32 transparentExecutedDrawCount = 0;
        uint32 transparentAlphaBlendDrawCount = 0;
        uint32 transparentPremultipliedDrawCount = 0;
        uint32 transparentAdditiveDrawCount = 0;
        uint32 transparentThinTransmissionDrawCount = 0;
        bool transparentOpaqueSceneColorPyramidReady = false;
        bool transparentOpaqueSceneColorPyramidBuilt = false;
        bool transparentReactiveMaskAttachmentBound = false;
        uint32 transparentReactiveMaskWriteDrawCount = 0;
        uint32 transparentTranslucencyPriorityBucketCount = 0;
        uint32 transparentTranslucencyFallbackCount = 0;
        uint32 transparentSkippedMaterialBindingCount = 0;
        uint32 transparentSkippedResourceCount = 0;
        uint32 transparentSkippedExecutionDrawCount = 0;
        uint32 transparentMaterialBindingCount = 0;
        uint32 transparentMaterialFallbackBindingCount = 0;
        uint32 transparentMaterialTextureFlags = 0;
        uint32 transparentMaterialFallbackTextureFlags = 0;
        bool transparentNoWork = false;
        bool transparentPreflightFailed = false;
        bool transparentExecutionFailed = false;
        SceneFeatureExtractionStats featureExtractionStats;
        uint32 pointLightCount = 0;
        uint32 spotLightCount = 0;
        bool lightConstantsBufferReady = false;
        bool pointLightsBufferReady = false;
        bool spotLightsBufferReady = false;
        bool frameLightResourcesBound = false;
        FrameLightFallbackReason frameLightFallbackReason = FrameLightFallbackReason::FallbackUnavailable;
        uint32 pointShadowRequestCount = 0;
        uint32 spotShadowRequestCount = 0;
        uint32 localShadowRequestCount = 0;
        uint32 localShadowCasterDrawCount = 0;
        bool localShadowAtlasReady = false;
        std::string localShadowFallbackReason;
        bool localLightingAvailable = false;
        uint32 pointLightRequestedCount = 0;
        uint32 pointLightAdmittedCount = 0;
        uint32 pointLightCapacity = 0;
        uint32 pointLightOverflowCount = 0;
        uint32 spotLightRequestedCount = 0;
        uint32 spotLightAdmittedCount = 0;
        uint32 spotLightCapacity = 0;
        uint32 spotLightOverflowCount = 0;
        bool pointShadowSupported = false;
        std::string pointShadowUnsupportedReason;
        bool spotShadowSupported = false;
        std::string spotShadowUnsupportedReason;
        bool directionalShadowAvailable = false;
        bool directionalShadowRequested = false;
        bool directionalShadowSupported = false;
        bool directionalShadowOutputReady = false;
        bool directionalShadowSamplingEnabled = false;
        uint32 directionalShadowRequestedCascadeCount = 0;
        uint32 directionalShadowProducedCascadeCount = 0;
        uint32 directionalShadowResolvedCascadeCount = 0;
        uint32 directionalShadowMapSize = 0;
        uint32 directionalShadowCasterCount = 0;
        uint32 directionalShadowDrawCount = 0;
        std::string directionalShadowReason;
        /** Exact-finalized and presentation-frozen optional reflection route. */
        RenderReflectionDiagnostics reflection{};
        /**
         * @brief Immutable source-frame receipt for the completed Hi-Z route
         *        qualification readback. It may predate @ref reflection.
         */
        RenderExecutionReceipt hiZReflectionQualificationReceipt{};
        /**
         * @brief Completion-owned Hi-Z route evidence paired with
         *        @ref hiZReflectionQualificationReceipt.
         */
        RenderReflectionDiagnostics hiZReflectionQualification{};
        bool hzbRequested = false;
        bool hzbSupported = false;
        bool hzbEnabled = false;
        std::string hzbReason;
        bool clusteredLightingInitialized = false;
        bool clusteredLightingFrameBegun = false;
        bool clusteredLightingLightsAssigned = false;
        bool clusteredLightingGpuBuffersUploaded = false;
        bool clusteredLightingClusterAABBBufferReady = false;
        bool clusteredLightingClusterBufferReady = false;
        bool clusteredLightingLightIndexBufferReady = false;
        bool clusteredLightingConstantsBufferReady = false;
        uint32 clusteredLightingClusterCount = 0;
        uint32 clusteredLightingLightIndexCount = 0;
        uint32 clusteredLightingActiveClusters = 0;
        uint32 clusteredLightingTotalLightAssignments = 0;
        uint32 clusteredLightingMaxLightsInCluster = 0;
        float clusteredLightingAvgLightsPerCluster = 0.0f;
        std::string clusteredLightingFallbackReason;

        size_t registeredPassCount = 0;
        size_t graphPassCount = 0;
        size_t skippedDisabledPassCount = 0;
        size_t skippedUnsupportedPassCount = 0;
        std::vector<RenderPassStatus> passStatuses;

        RenderResourceRegistryStats gpuResourceStats;
        SceneGPUDrivenCullingStats gpuDrivenCullingStats;
        RenderInstancingDiagnostics instancing;
        RenderPolicyFrameSummary policy;
        RayTracingSceneManagerStats rayTracingSceneStats;
        bool diffuseGIRequested = false;
        RenderDiffuseGIStats diffuseGI{};

        uint32 requestedPostProcessEffectCount = 0;
        uint32 enabledPostProcessEffectCount = 0;
        uint32 unsupportedPostProcessSkippedCount = 0;
        uint32 scheduledPostProcessEffectCount = 0;
        uint32 postProcessGraphPassCount = 0;
        RenderVisualQualityPreset requestedVisualQualityPreset = RenderVisualQualityPreset::Medium;
        RenderVisualQualityPreset appliedVisualQualityPreset = RenderVisualQualityPreset::Medium;
        bool hdrSceneColorEnabled = false;
        ToneMappingOutputColorSpace toneMappingOutputColorSpace = ToneMappingOutputColorSpace::SRGB;
        RHIFormat postProcessFinalOutputFormat = RHIFormat::Unknown;
        bool postProcessToneMappingBoundaryValid = true;
        bool postProcessFallbackCopyApplied = false;
        uint32 postProcessFallbackCopyPassCount = 0;
        bool postProcessDepthInputAvailable = false;
        bool postProcessVelocityInputAvailable = false;
        /**
         * @brief Frame-level camera history only. TAA, shadow, and reflection
         * history resources each expose readiness through their own contracts.
         */
        bool postProcessTemporalHistoryAvailable = false;
        std::string hdrFallbackReason;
        std::string postProcessFallbackCopyReason;
        std::string postProcessToneMappingBoundaryWarning;
        std::vector<PostProcessEffectExecutionPlan> postProcessEffectPlans;
        SceneRenderFeatureReport featureReport;

        bool externalTargetRequested = false;
        bool externalTargetActive = false;
        bool externalColorImported = false;
        bool externalDepthImported = false;
        std::string externalTargetFallbackReason;

        std::vector<std::string> graphDiagnostics;
        bool stationaryRasterCoverage = false;
        uint32 vegetationVelocityDraws = 0;
    };

    /**
     * @brief Render-stage CPU durations from the currently recorded accepted frame.
     *
     * This is an owner-thread handoff value only. RenderSubsystem combines it
     * with frame-slot, submission, and presentation durations after a frame
     * has completed presentation successfully.
     */
    struct SceneRendererCpuFrameTiming
    {
        uint64 visibilityAndDrawPlanning = 0;
        uint64 renderPrepare = 0;
        uint64 policy = 0;
        uint64 graphBuild = 0;
        uint64 graphCompile = 0;
        uint64 graphRealizeRecord = 0;
    };

    struct SceneRendererToolDiagnosticsSnapshot
    {
        uint32 schemaVersion = RVX_SCENE_RENDERER_TOOL_DIAGNOSTICS_SCHEMA_VERSION;
        bool frameDiagnosticsAvailable = false;
        bool renderGraphDiagnosticsAvailable = false;
        bool rhiCapabilityReportAvailable = false;
        SceneRendererFrameDiagnostics frame;
        RenderGraph::Diagnostics renderGraph;
        RHICapabilityReport rhiCapabilityReport;
    };

    struct SceneRendererToolDiagnosticsArtifactValidationCodeCount
    {
        std::string code;
        uint32 count = 0;
    };

    struct SceneRendererToolDiagnosticsArtifactResult
    {
        bool requested = false;
        bool directoryReady = false;
        bool captureMetadataAvailable = false;
        uint32 toolDiagnosticsSchemaVersion = RVX_SCENE_RENDERER_TOOL_DIAGNOSTICS_SCHEMA_VERSION;
        uint32 frameDiagnosticsSchemaVersion = RVX_SCENE_RENDERER_FRAME_DIAGNOSTICS_SCHEMA_VERSION;
        uint32 renderGraphDiagnosticsSchemaVersion = RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_VERSION;
        uint32 rhiCapabilityReportSchemaVersion = RVX_RHI_CAPABILITY_REPORT_SCHEMA_VERSION;
        uint32 artifactSummarySchemaVersion = RVX_SCENE_RENDERER_TOOL_ARTIFACT_SUMMARY_SCHEMA_VERSION;
        uint32 artifactValidationSchemaVersion = RVX_SCENE_RENDERER_TOOL_ARTIFACT_VALIDATION_SCHEMA_VERSION;
        std::string renderGraphDiagnosticsSchemaId = RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_ID;
        std::string rhiCapabilityReportSchemaId = RVX_RHI_CAPABILITY_REPORT_SCHEMA_ID;
        uint64 frameIndex = 0;
        size_t renderGraphPassCount = 0;
        size_t renderGraphResourceCount = 0;
        bool rhiCapabilityReportJsonExpected = false;
        bool toolDiagnosticsTextSaved = false;
        bool renderGraphGraphvizSaved = false;
        bool renderGraphDiagnosticsTextSaved = false;
        bool renderGraphDiagnosticsJsonSaved = false;
        bool rhiCapabilityReportJsonSaved = false;
        bool manifestJsonSaved = false;
        bool artifactSummaryJsonSaved = false;
        bool artifactValidationJsonSaved = false;
        bool allPrimaryArtifactsSaved = false;
        bool artifactValidationResultAvailable = false;
        bool artifactValidationAllPrimaryArtifactsValid = false;
        bool artifactValidationBundleHashMatches = false;
        std::string artifactValidationVerdictCode = "Unavailable";
        std::string artifactValidationPrimaryFailureCode = "Unavailable";
        uint32 artifactValidationPrimaryFailureEntryIndex = RVX_INVALID_INDEX;
        uint32 artifactValidationPrimaryFailureEntryCount = 0;
        uint32 artifactValidationEntryCount = 0;
        bool artifactValidationEntryCountMatchesCheckedPrimaryArtifactCount = false;
        std::string artifactValidationEntryCoverageCode = "Unavailable";
        std::string artifactValidationEntryCoverageMessage = "validation result is unavailable";
        std::string artifactValidationPrimaryFailureArtifactId;
        std::string artifactValidationPrimaryFailureArtifactRelativePath;
        std::string artifactValidationPrimaryFailureArtifactKind;
        std::string artifactValidationPrimaryFailureArtifactContentType;
        std::string artifactValidationPrimaryFailureArtifactSchemaId;
        uint32 artifactValidationPrimaryFailureArtifactSchemaVersion = 0;
        std::string artifactValidationPrimaryFailureMessage;
        uint32 primaryArtifactCount = 0;
        uint32 savedPrimaryArtifactCount = 0;
        uint32 artifactValidationCheckedPrimaryArtifactCount = 0;
        uint32 artifactValidationValidPrimaryArtifactCount = 0;
        uint32 artifactValidationFailedPrimaryArtifactCount = 0;
        uint64 totalPrimaryArtifactBytes = 0;
        uint64 artifactValidationActualTotalPrimaryArtifactBytes = 0;
        bool toolDiagnosticsTextExists = false;
        bool renderGraphGraphvizExists = false;
        bool renderGraphDiagnosticsTextExists = false;
        bool renderGraphDiagnosticsJsonExists = false;
        bool rhiCapabilityReportJsonExists = false;
        bool manifestJsonExists = false;
        bool artifactValidationJsonExists = false;
        uint64 toolDiagnosticsTextBytes = 0;
        uint64 renderGraphGraphvizBytes = 0;
        uint64 renderGraphDiagnosticsTextBytes = 0;
        uint64 renderGraphDiagnosticsJsonBytes = 0;
        uint64 rhiCapabilityReportJsonBytes = 0;
        uint64 manifestJsonBytes = 0;
        uint64 artifactValidationJsonBytes = 0;
        std::string toolDiagnosticsTextContentHash;
        std::string renderGraphGraphvizContentHash;
        std::string renderGraphDiagnosticsTextContentHash;
        std::string renderGraphDiagnosticsJsonContentHash;
        std::string rhiCapabilityReportJsonContentHash;
        std::string manifestJsonContentHash;
        std::string artifactValidationJsonContentHash;
        std::string primaryArtifactBundleHash;
        std::string artifactValidationExpectedPrimaryArtifactBundleHash;
        std::string artifactValidationActualPrimaryArtifactBundleHash;
        std::vector<SceneRendererToolDiagnosticsArtifactValidationCodeCount> artifactValidationDiagnosticCodeCounts;
        std::string outputDirectory;
        std::string captureId;
        std::string captureBaseName;
        std::string toolDiagnosticsTextPath;
        std::string renderGraphGraphvizPath;
        std::string renderGraphDiagnosticsTextPath;
        std::string renderGraphDiagnosticsJsonPath;
        std::string rhiCapabilityReportJsonPath;
        std::string manifestJsonPath;
        std::string artifactSummaryJsonPath;
        std::string artifactValidationJsonPath;
        std::string toolDiagnosticsTextRelativePath;
        std::string renderGraphGraphvizRelativePath;
        std::string renderGraphDiagnosticsTextRelativePath;
        std::string renderGraphDiagnosticsJsonRelativePath;
        std::string rhiCapabilityReportJsonRelativePath;
        std::string manifestJsonRelativePath;
        std::string artifactSummaryJsonRelativePath;
        std::string artifactValidationJsonRelativePath;
    };

    struct SceneRendererToolDiagnosticsArtifactValidationEntry
    {
        uint32 entryIndex = RVX_INVALID_INDEX;
        std::string id;
        std::string kind;
        std::string contentType;
        std::string schemaId;
        uint32 schemaVersion = 0;
        std::string path;
        std::string relativePath;
        bool expectedSaved = false;
        bool exists = false;
        bool valid = false;
        bool primaryFailure = false;
        bool byteSizeMatches = false;
        bool contentHashMatches = false;
        bool identityChecked = false;
        bool identityMatches = false;
        bool schemaChecked = false;
        bool schemaMatches = false;
        uint64 expectedByteSize = 0;
        uint64 actualByteSize = 0;
        std::string expectedContentHash;
        std::string actualContentHash;
        std::string actualId;
        std::string actualKind;
        std::string actualContentType;
        std::string actualSchemaId;
        uint32 actualSchemaVersion = 0;
        std::string diagnosticCode = "None";
        std::string diagnosticMessage;
    };

    struct SceneRendererToolDiagnosticsArtifactValidationResult
    {
        uint32 schemaVersion = RVX_SCENE_RENDERER_TOOL_ARTIFACT_VALIDATION_SCHEMA_VERSION;
        bool artifactResultAvailable = false;
        bool allPrimaryArtifactsValid = false;
        bool bundleHashMatches = false;
        std::string verdictCode = "Unavailable";
        std::string primaryFailureCode = "Unavailable";
        uint32 primaryFailureEntryIndex = RVX_INVALID_INDEX;
        uint32 primaryFailureEntryCount = 0;
        uint32 entryCount = 0;
        bool entryCountMatchesCheckedPrimaryArtifactCount = false;
        std::string entryCoverageCode = "Unavailable";
        std::string entryCoverageMessage = "validation result is unavailable";
        std::string primaryFailureArtifactId;
        std::string primaryFailureArtifactRelativePath;
        std::string primaryFailureArtifactKind;
        std::string primaryFailureArtifactContentType;
        std::string primaryFailureArtifactSchemaId;
        uint32 primaryFailureArtifactSchemaVersion = 0;
        std::string primaryFailureMessage;
        uint32 checkedPrimaryArtifactCount = 0;
        uint32 validPrimaryArtifactCount = 0;
        uint32 failedPrimaryArtifactCount = 0;
        uint64 actualTotalPrimaryArtifactBytes = 0;
        std::string expectedPrimaryArtifactBundleHash;
        std::string actualPrimaryArtifactBundleHash;
        bool captureMetadataAvailable = false;
        std::string captureId;
        std::string captureBaseName;
        std::string outputDirectory;
        uint64 frameIndex = 0;
        uint32 toolDiagnosticsSchemaVersion = RVX_SCENE_RENDERER_TOOL_DIAGNOSTICS_SCHEMA_VERSION;
        uint32 frameDiagnosticsSchemaVersion = RVX_SCENE_RENDERER_FRAME_DIAGNOSTICS_SCHEMA_VERSION;
        uint32 renderGraphDiagnosticsSchemaVersion = RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_VERSION;
        uint32 rhiCapabilityReportSchemaVersion = RVX_RHI_CAPABILITY_REPORT_SCHEMA_VERSION;
        uint32 artifactSummarySchemaVersion = RVX_SCENE_RENDERER_TOOL_ARTIFACT_SUMMARY_SCHEMA_VERSION;
        uint32 artifactValidationSchemaVersion = RVX_SCENE_RENDERER_TOOL_ARTIFACT_VALIDATION_SCHEMA_VERSION;
        std::string renderGraphDiagnosticsSchemaId = RVX_RENDER_GRAPH_DIAGNOSTICS_SCHEMA_ID;
        std::string rhiCapabilityReportSchemaId = RVX_RHI_CAPABILITY_REPORT_SCHEMA_ID;
        size_t renderGraphPassCount = 0;
        size_t renderGraphResourceCount = 0;
        std::vector<SceneRendererToolDiagnosticsArtifactValidationCodeCount> diagnosticCodeCounts;
        std::vector<SceneRendererToolDiagnosticsArtifactValidationEntry> entries;
    };

    struct SceneLocalLightingStats
    {
        uint64 frameCount = 0;
        uint32 pointLightCount = 0;
        uint32 spotLightCount = 0;
        bool lightConstantsBufferReady = false;
        bool pointLightsBufferReady = false;
        bool spotLightsBufferReady = false;
        bool frameLightResourcesBound = false;
        FrameLightFallbackReason frameLightFallbackReason = FrameLightFallbackReason::FallbackUnavailable;
        uint32 pointShadowRequestCount = 0;
        uint32 spotShadowRequestCount = 0;
        uint32 localShadowRequestCount = 0;
        uint32 localShadowCasterDrawCount = 0;
        bool localShadowAtlasReady = false;
        std::string localShadowFallbackReason;
        uint32 pointLightRequestedCount = 0;
        uint32 pointLightAdmittedCount = 0;
        uint32 pointLightCapacity = 0;
        uint32 pointLightOverflowCount = 0;
        uint32 spotLightRequestedCount = 0;
        uint32 spotLightAdmittedCount = 0;
        uint32 spotLightCapacity = 0;
        uint32 spotLightOverflowCount = 0;
        bool pointShadowSupported = false;
        std::string pointShadowUnsupportedReason;
        bool spotShadowSupported = false;
        std::string spotShadowUnsupportedReason;
    };

    struct SceneClusteredLightingStats
    {
        uint64 frameCount = 0;
        bool initialized = false;
        bool frameBegun = false;
        bool lightsAssigned = false;
        bool gpuBuffersUploaded = false;
        bool clusterAABBBufferReady = false;
        bool clusterBufferReady = false;
        bool lightIndexBufferReady = false;
        bool clusterConstantsBufferReady = false;
        uint32 clusterCount = 0;
        uint32 lightIndexCount = 0;
        uint32 activeClusters = 0;
        uint32 totalLightAssignments = 0;
        uint32 maxLightsInCluster = 0;
        uint32 overflowedClusterCount = 0;
        uint32 overflowLightAssignmentCount = 0;
        float avgLightsPerCluster = 0.0f;
        std::string fallbackReason;
    };

    struct SceneEnvironmentIBLStats
    {
        uint64 frameCount = 0;
        bool skyboxFound = false;
        bool uploadRequested = false;
        /**
         * @brief At least one environment IBL handle was supplied by the
         * accepted scene. This is independent from binding readiness.
         */
        bool requested = false;
        bool textureIBLEnabled = false;
        uint32 prefilteredMipLevels = 1;
        float intensity = 1.0f;
        std::string fallbackReason;
        bool localIrradianceRequested = false;
        bool localIrradianceReady = false;
        uint64 localIrradianceExecutedFrame = 0;
        uint64 localIrradiancePresentedFrame = 0;
    };

    struct SceneRayTracingBudgetSettings
    {
        bool enabled = false;
        uint64 maxRayCount = 0;
        uint64 maxDenoiseTapCount = 0;
        uint64 maxTrackedResourceBytes = 0;
        float maxMeasuredGpuMs = 0.0f;
        float maxShadowMeasuredGpuMs = 0.0f;
        float maxReflectionMeasuredGpuMs = 0.0f;
        float gpuTimingHysteresis = 0.15f;
        float gpuTimingRecoveryRate = 0.05f;
        uint32 gpuTimingAdjustmentFrameCount = 2;
        float minReflectionResolutionScale = 0.25f;
        uint32 minShadowSamplesPerPixel = 1;
        uint32 minReflectionSamplesPerPixel = 1;
        uint32 minReflectionDenoiseRadius = 0;
        uint64 blasCacheEvictionFrameThreshold = 300;
    };

    struct SceneRayTracingFrameStats
    {
        bool sceneSupported = false;
        bool scenePrepared = false;
        bool tlasAvailable = false;
        bool shadowRequested = false;
        bool shadowSupported = false;
        bool shadowRecorded = false;
        bool reflectionRequested = false;
        bool reflectionSupported = false;
        bool reflectionRecorded = false;
        bool reflectionDenoiseRequested = false;
        bool reflectionDenoiseSupported = false;
        bool reflectionDenoiseRecorded = false;
        bool reflectionCompositeRequested = false;
        bool reflectionCompositeSupported = false;
        bool reflectionCompositeRecorded = false;
        bool reflectionMaterialTextureTableAvailable = false;
        bool reflectionGeometryMetadataAvailable = false;
        bool reflectionGeometryTableAvailable = false;
        bool reflectionExposureStateAvailable = false;
        bool reflectionExposureStateReadDeclared = false;
        bool reflectionExposureStateDescriptorBound = false;
        bool shadowHistoryAvailable = false;
        bool shadowDepthHistoryAvailable = false;
        bool shadowNormalHistoryAvailable = false;
        bool shadowHistoryReset = false;
        bool shadowHistoryRecreated = false;
        bool shadowHistoryResolutionChanged = false;
        bool shadowHistoryConfigChanged = false;
        bool shadowTemporalAccumulated = false;
        bool shadowMaterialTextureTableAvailable = false;
        bool shadowAlphaMetadataAvailable = false;
        bool shadowAlphaTextureTableAvailable = false;
        bool shadowAlphaGeometryTableAvailable = false;
        bool reflectionHistoryAvailable = false;
        bool reflectionDepthHistoryAvailable = false;
        bool reflectionNormalHistoryAvailable = false;
        bool reflectionHistoryReset = false;
        bool reflectionHistoryRecreated = false;
        bool reflectionHistoryResolutionChanged = false;
        bool reflectionHistoryConfigChanged = false;
        bool reflectionTemporalAccumulated = false;
        bool denoiseFallbackToRaw = false;
        bool shadowGpuTimingSupported = false;
        bool shadowGpuTimingQueriesRecorded = false;
        bool shadowGpuTimingResolveRecorded = false;
        bool shadowGpuTimingReadbackBufferAvailable = false;
        bool shadowGpuTimingResultAvailable = false;
        bool reflectionGpuTimingSupported = false;
        bool reflectionGpuTimingQueriesRecorded = false;
        bool reflectionGpuTimingResolveRecorded = false;
        bool reflectionGpuTimingReadbackBufferAvailable = false;
        bool reflectionGpuTimingResultAvailable = false;
        bool budgetEnabled = false;
        bool budgetApplied = false;
        bool rayBudgetExceeded = false;
        bool denoiseTapBudgetExceeded = false;
        bool resourceBudgetExceeded = false;
        bool resourceBudgetEvictionAttempted = false;
        bool resourceByteAccountingOverflowed = false;
        bool gpuTimeBudgetExceeded = false;
        bool gpuTimeBudgetApplied = false;
        bool gpuTimeBudgetQualityScaleAdjusted = false;
        bool shadowGpuTimeBudgetExceeded = false;
        bool shadowGpuTimeBudgetApplied = false;
        bool shadowGpuTimeBudgetQualityScaleAdjusted = false;
        bool reflectionGpuTimeBudgetExceeded = false;
        bool reflectionGpuTimeBudgetApplied = false;
        bool reflectionGpuTimeBudgetQualityScaleAdjusted = false;
        bool measuredGpuTimeAvailable = false;
        uint64 rayBudget = 0;
        uint64 denoiseTapBudget = 0;
        uint64 trackedResourceBudget = 0;
        uint64 estimatedRayCountBeforeBudget = 0;
        uint64 estimatedDenoiseTapCountBeforeBudget = 0;
        uint64 shadowGpuTimestampFrequency = 0;
        uint64 reflectionGpuTimestampFrequency = 0;
        uint64 shadowGpuTimingReadbackBytes = 0;
        uint64 reflectionGpuTimingReadbackBytes = 0;
        uint64 shadowGpuTimingStartTimestamp = 0;
        uint64 shadowGpuTimingEndTimestamp = 0;
        uint64 shadowGpuTimingElapsedTicks = 0;
        uint64 reflectionGpuTimingStartTimestamp = 0;
        uint64 reflectionGpuTimingEndTimestamp = 0;
        uint64 reflectionGpuTimingElapsedTicks = 0;
        uint64 reflectionExposureStateContentHash = 0;
        float shadowGpuTimingElapsedMs = 0.0f;
        float reflectionGpuTimingElapsedMs = 0.0f;
        float totalMeasuredRayTracingGpuMs = 0.0f;
        float gpuTimeBudget = 0.0f;
        float shadowGpuTimeBudget = 0.0f;
        float reflectionGpuTimeBudget = 0.0f;
        float measuredGpuTimeForBudgetMs = 0.0f;
        float measuredShadowGpuTimeForBudgetMs = 0.0f;
        float measuredReflectionGpuTimeForBudgetMs = 0.0f;
        float gpuTimeBudgetQualityScale = 1.0f;
        float shadowGpuTimeBudgetQualityScale = 1.0f;
        float reflectionGpuTimeBudgetQualityScale = 1.0f;
        float gpuTimingRecoveryRate = 0.05f;
        uint32 gpuTimeBudgetOverBudgetFrameCount = 0;
        uint32 gpuTimeBudgetUnderBudgetFrameCount = 0;
        uint32 shadowGpuTimeBudgetOverBudgetFrameCount = 0;
        uint32 shadowGpuTimeBudgetUnderBudgetFrameCount = 0;
        uint32 reflectionGpuTimeBudgetOverBudgetFrameCount = 0;
        uint32 reflectionGpuTimeBudgetUnderBudgetFrameCount = 0;
        uint32 gpuTimeBudgetAdjustmentFrameCount = 0;
        uint32 shadowGpuTimingReadbackBufferCount = 0;
        uint32 reflectionGpuTimingReadbackBufferCount = 0;
        uint32 shadowGpuTimingReadbackFrameIndex = RVX_INVALID_INDEX;
        uint32 reflectionGpuTimingReadbackFrameIndex = RVX_INVALID_INDEX;
        uint32 shadowGpuTimingStartQueryIndex = 0;
        uint32 shadowGpuTimingEndQueryIndex = 1;
        uint32 reflectionGpuTimingStartQueryIndex = 0;
        uint32 reflectionGpuTimingEndQueryIndex = 1;
        uint64 estimatedShadowRayCount = 0;
        uint64 estimatedReflectionRayCount = 0;
        uint64 estimatedTotalRayCount = 0;
        uint64 estimatedReflectionDenoiseTapCount = 0;
        uint64 blasCacheEvictionFrameThreshold = 300;
        size_t cachedBLASCount = 0;
        size_t evictedBLASCount = 0;
        size_t resourceBudgetEvictedBLASCount = 0;
        size_t releasedBLASScratchCount = 0;
        size_t pendingBLASScratchReleaseCount = 0;
        uint64 cachedBLASAccelerationStructureBytes = 0;
        uint64 cachedBLASScratchBytes = 0;
        uint64 releasedBLASScratchBytes = 0;
        uint64 topLevelAccelerationStructureBytes = 0;
        uint64 topLevelScratchBytes = 0;
        uint64 instanceBufferBytes = 0;
        uint64 materialMetadataBufferBytes = 0;
        uint64 alphaMetadataBufferBytes = 0;
        uint64 totalTrackedResourceBytes = 0;
        uint32 shadowMaterialTextureCount = 0;
        uint32 shadowMaterialTexturesBound = 0;
        uint32 shadowAlphaTextureCount = 0;
        uint32 shadowAlphaTexturesBound = 0;
        uint32 shadowAlphaIndexBufferCount = 0;
        uint32 shadowAlphaUVBufferCount = 0;
        uint32 reflectionMaterialTextureCount = 0;
        uint32 reflectionMaterialTexturesBound = 0;
        uint32 reflectionGeometryIndexBufferCount = 0;
        uint32 reflectionGeometryUVBufferCount = 0;
        uint32 reflectionGeometryNormalBufferCount = 0;
        uint32 reflectionGeometryTangentBufferCount = 0;
        float requestedReflectionResolutionScale = 0.0f;
        float reflectionResolutionScale = 0.0f;
        uint32 requestedShadowSamplesPerPixel = 0;
        uint32 requestedReflectionSamplesPerPixel = 0;
        uint32 requestedReflectionDenoiseRadius = 0;
        uint32 requestedReflectionDenoiseKernelTapCount = 0;
        uint32 shadowSamplesPerPixel = 0;
        uint32 reflectionSamplesPerPixel = 0;
        uint32 reflectionDenoiseRadius = 0;
        uint32 reflectionDenoiseKernelTapCount = 0;
        uint32 shadowWidth = 0;
        uint32 shadowHeight = 0;
        uint32 reflectionWidth = 0;
        uint32 reflectionHeight = 0;
    };

} // namespace RVX
