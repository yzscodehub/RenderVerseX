/**
 * @file SceneRenderer.cpp
 * @brief SceneRenderer implementation
 */

#include "Render/Renderer/SceneRenderer.h"
#include "Render/Pipelines/DeferredLightingPipelines.h"
#include "Render/Pipelines/RayTracingPipelines.h"
#include "Render/Pipelines/RasterPipelines.h"
#include "Render/Pipelines/PostProcessPipelines.h"
#include "Render/Pipelines/ToneBloomPipelines.h"
#include "RayTracing/DiffuseGICompletion.h"
#include "Render/RayTracing/DiffuseGI.h"
#include "Render/RayTracing/SceneGIRequirements.h"
#include "RenderContracts/RenderFrameValidation.h"
#include "RenderContracts/RenderWorkBudget.h"
#include "Features/DiffuseGIHistory.h"
#include "Graph/RenderSetupRecorder.h"
#include "Lighting/StaticLocalShadowCache.h"
#include "ShaderContracts/ShaderProgramProvider.h"
#include "Context/RenderContextInternal.h"
#include "Diagnostics/FrameFeatureUploads.h"
#include "GPUScene/GPUSceneUpdate.h"
#include "GPUScene/GPUSceneUploader.h"
#include "Features/DefaultRenderComposition.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Features/RenderFeatureRegistry.h"
#include "Render/Features/RenderGraphBlackboard.h"
#include "Render/Animation/RenderDeformationFrameResources.h"
#include "Render/Lighting/ClusteredLighting.h"
#include "Render/Lighting/LightManager.h"
#include "Render/Lighting/LocalShadowAtlas.h"
#include "Render/Lighting/LocalShadowFramePlan.h"
#include "Render/Graph/RenderGraphCompiler.h"
#include "Render/Graph/RenderGraphExecutor.h"
#include "Core/Assert.h"
#include "Core/Hash/SHA256.h"
#include "Core/Log.h"
#include "Core/PathUtils.h"
#include "Render/Passes/CameraVelocityPass.h"
#include "Render/Passes/DepthPrepass.h"
#include "Render/Passes/DeferredLightingPass.h"
#include "Render/Passes/DirectDrawPacketBatch.h"
#include "Render/Passes/ObjectVelocityPass.h"
#include "Render/Passes/IRenderPass.h"
#include "Render/Passes/LocalShadowPass.h"
#include "Render/Passes/OpaquePass.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Passes/RenderPassClearValues.h"
#include "Render/Passes/RayTracedReflectionCompositePass.h"
#include "Render/Passes/RayTracedReflectionDenoisePass.h"
#include "Render/Passes/RayTracedReflectionPass.h"
#include "Render/Passes/RayTracedShadowPass.h"
#include "Render/Passes/ShadowPass.h"
#include "Render/Passes/SkyboxPass.h"
#include "Render/Passes/TransparentPass.h"
#include "Render/PostProcess/Bloom.h"
#include "Render/PostProcess/ChromaticAberration.h"
#include "Render/PostProcess/ColorGrading.h"
#include "Render/PostProcess/FilmGrain.h"
#include "Render/PostProcess/FXAA.h"
#include "Render/PostProcess/ScreenSpaceOutline.h"
#include "Render/PostProcess/SSR.h"
#include "Render/PostProcess/TAA.h"
#include "Render/PostProcess/ToneMapping.h"
#include "Render/PostProcess/Vignette.h"
#include "Render/RayTracing/RayTracingScene.h"
#include "Render/Reflection/ReflectionFramePlan.h"
#include "Renderer/RenderPassRegistry.h"
#include "Renderer/SceneDrawPreparation.h"
#include "Renderer/SceneRendererEvidence.h"
#include "Renderer/FrameInstanceBatchCache.h"
#include "Renderer/FramePolicyCompiler.h"
#include "Renderer/FrameRasterCopyCache.h"
#include "Renderer/GPUDrivenFrameOwner.h"
#include "Renderer/LightingFrameOwner.h"
#include "Renderer/RasterFrameDiagnostics.h"
#include "Renderer/RayTracingFrameOwner.h"
#include "Renderer/ReflectionFrameOwner.h"
#include "Render/Renderer/RenderSceneDatabase.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderResourceResolver.h"
#include "Resources/RenderRetirementQueue.h"
#include "Resources/RenderSubmissionResourceBatch.h"
#include "Resources/RenderSubmissionTracker.h"
#include "RHI/RHICapabilities.h"
#include "RHI/RHIRenderPass.h"
#include "Runtime/RenderViewHistoryCoordinator.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <future>
#include <limits>
#include <new>
#include <optional>
#include <system_error>
#include <utility>
#include <vector>

namespace RVX
{
template <typename T>
T* SceneRenderer::FindCompositionPass() const noexcept
{
    return m_defaultRenderComposition != nullptr
        ? m_defaultRenderComposition->FindPass<T>()
        : nullptr;
}

bool SceneRenderer::SetupDefaultRenderFeatures()
{
    if (m_defaultRenderComposition == nullptr)
    {
        m_defaultRenderComposition = std::make_unique<DefaultRenderComposition>();
    }
    DefaultRenderPassBundleDependencies dependencies{};
    dependencies.device = m_renderContext != nullptr
        ? m_renderContext->GetDevice()
        : nullptr;
    dependencies.pipelineCache = m_pipelineCache.get();
    dependencies.materialSystem = m_materialSystem.get();
    dependencies.lightManager = m_lightManager.get();
    dependencies.clusteredLighting = m_clusteredLighting.get();
    dependencies.resourceViewCache = m_resourceViewCache.get();
    dependencies.resourceRegistry = m_renderResourceRegistry;
    dependencies.rayTracingScene = m_rayTracingFrameOwner->GetManager();
    dependencies.submissionTracker = m_renderContext != nullptr
        ? RenderContextInternalAccess::GetSubmissionTracker(*m_renderContext)
        : nullptr;
    dependencies.shaderProgramProvider = m_shaderProgramProvider.get();
    dependencies.featureSnapshot = m_featureSnapshot.get();
    dependencies.shadowConfig = m_shadowPassConfig;
    dependencies.reverseZ = m_pipelineCache != nullptr &&
        m_pipelineCache->GetConfig().reverseZ;

    return m_defaultRenderComposition->InitializeDefaultFeatures(dependencies);
}

bool SceneRenderer::EnsureDefaultRenderComposition()
{
    return m_defaultRenderComposition != nullptr &&
        m_defaultRenderComposition->EnsureDefaultFeatures(m_pipelineCache.get());
}

PostProcessStack* SceneRenderer::GetPostProcessStack()
{
    return m_defaultRenderComposition != nullptr
        ? m_defaultRenderComposition->GetPostProcessStack()
        : nullptr;
}

const PostProcessStack* SceneRenderer::GetPostProcessStack() const
{
    return m_defaultRenderComposition != nullptr
        ? m_defaultRenderComposition->GetPostProcessStack()
        : nullptr;
}

template <typename T>
T* SceneRenderer::FindPostProcessEffect() const noexcept
{
    PostProcessStack* const stack = m_defaultRenderComposition != nullptr
        ? m_defaultRenderComposition->GetPostProcessStack()
        : nullptr;
    return stack != nullptr ? stack->GetEffect<T>() : nullptr;
}

RenderPassRegistry* SceneRenderer::GetRenderPassRegistry() const noexcept
{
    return m_defaultRenderComposition != nullptr
        ? &m_defaultRenderComposition->GetPassBundle().GetRegistry()
        : nullptr;
}

namespace
{
    void ReadDiffuseGIHistory(RenderDiffuseGIStats& stats,
                              const DiffuseGIHistory& owner,
                              const RenderExecutionReceipt& receipt,
                              bool split)
    {
        const auto& history = owner.GetStats();
        stats.historyFrameSequence = history.historyIdentity.previousFrame.frameSequence;
        stats.historySampled = history.historySampled;
        stats.historyCommitted = history.historyCommitted;
        if (stats.sceneGI && (history.historyIdentity.previousFrame != receipt.frameIdentity ||
                              history.historyIdentity.view != receipt.viewIdentity))
            stats.sceneGI.reset();
        if (split)
        {
            const auto& environment = owner.GetEnvironmentStats();
            stats.environmentHistoryFrameSequence =
                environment.historyIdentity.previousFrame.frameSequence;
            stats.environmentHistorySampled = environment.historySampled;
            stats.environmentHistoryCommitted = environment.historyCommitted;
        }
    }

    void MatchDiffuseGIEnvironmentHistory(RenderDiffuseGIStats& stats, uint64 presented, bool split) noexcept
    {
        if (!split || !stats.pointLightsEnabled || !stats.environmentHistoryCommitted ||
            stats.environmentHistoryFrameSequence != presented)
        {
            stats.environmentHistoryFrameSequence = 0;
            stats.environmentHistorySampled = false;
            stats.environmentHistoryCommitted = false;
        }
    }

    bool MatchesSceneGISampling(const RenderSceneGIStats& work, const RenderRayTracingSettings& ray,
                                const RenderExecutionReceipt& receipt) noexcept
    {
        const uint32 flags = ray.sceneGISampling.Flags();
        if (!ray.sceneGISampling.HasValidCacheModes() ||
            (work.sampling && work.sampling->adaptive &&
             (work.sampling->adaptive->mode != ray.sceneGISampling.adaptiveMode ||
              !work.sampling->adaptive->MatchesFrame(receipt.frameIdentity.frameSequence))) ||
            (work.sampling && work.sampling->radianceCache &&
             (work.sampling->radianceCache->mode != ray.sceneGISampling.radianceMode ||
              !work.sampling->radianceCache->MatchesFrame(receipt.frameIdentity.frameSequence))) ||
            (work.sampling && work.sampling->surfaceCache &&
             (work.sampling->surfaceCache->mode != ray.sceneGISampling.surfaceMode ||
              !work.sampling->surfaceCache->MatchesFrame(receipt.frameIdentity.frameSequence))) ||
            work.sampling.has_value() != (flags != 0u) ||
            (work.sampling && (work.sampling->samples != ray.maxRaysPerPixel ||
                               !work.sampling->Matches(work.receivers, flags))))
            return false;

        const auto owner = std::find_if(receipt.features.begin(), receipt.features.end(),
            [](const auto& feature) { return feature.featureId == BuiltinRenderFeatureIds::DiffuseGI; });
        if (owner == receipt.features.end())
            return false;
        const auto& passes = owner->graphPassNames;
        const auto probes = std::count(passes.begin(), passes.end(), "DiffuseGIProbeSelection");
        if (ray.sceneGISampling.gatherProbes)
            return probes == 0 && passes.size() == 9 && passes[0] == "DiffuseGICounterClear" &&
                   passes[1] == "DiffuseGIProbePlan8" && passes[2] == "RayTracedDiffuseGI" &&
                   passes[3] == "DiffuseGIProbeGather8" && passes[4] == "DiffuseGISpatial1" &&
                   passes[5] == "DiffuseGISpatial2" && passes[6] == "DiffuseGITemporalResolve" &&
                   passes[7] == "DiffuseGIReplacement" && passes[8] == "DiffuseGIDiagnosticReadback";
        if (std::find(passes.begin(), passes.end(), "DiffuseGIProbePlan8") != passes.end() ||
            std::find(passes.begin(), passes.end(), "DiffuseGIProbeGather8") != passes.end())
            return false;
        return ray.sceneGISampling.shareReceivers
            ? probes == 1 && passes.size() >= 3 && passes[0] == "DiffuseGICounterClear" &&
              passes[1] == "DiffuseGIProbeSelection" && passes[2] == "RayTracedDiffuseGI"
            : probes == 0;
    }

    void MatchDiffuseGIPresentation(
        SceneRendererFrameDiagnostics& frame, const RenderScene& scene) noexcept
    {
        auto& stats = frame.diffuseGI;
        if (!stats.sceneGI && !stats.pointBounce && !stats.pointLightsEnabled && !stats.environmentHistoryFrameSequence)
            return;
        const auto& settings = scene.GetSettings();
        const auto& receipt = frame.presentedExecutionReceipt;
        const uint64 presented = receipt.presented ? receipt.frameIdentity.frameSequence : 0;
        // A failed/new attempt can retain the previous presented receipt.
        // Its CPU snapshot alone cannot qualify a different transport mode.
        const bool sceneQualified = stats.sceneGI && frame.diffuseGIRequested &&
            settings.rayTracing.enableSceneGI && receipt.available && receipt.presented && receipt.succeeded &&
            receipt.executionSucceeded && receipt.IsStructurallyValid() &&
            receipt.frameIdentity == scene.GetViewFamily().identity &&
            receipt.viewIdentity == scene.GetView().identity &&
            receipt.resolvedRecipe == RenderPipelineRecipe::DeferredQuality &&
            RenderHistoryParticipants{.diffuseGI = true}.MatchesIndirectWork(receipt) &&
            MatchesSceneGISampling(*stats.sceneGI, settings.rayTracing, receipt);
        DiffuseGICompletion::MatchPresentation(
            stats, frame.diffuseGIRequested && settings.rayTracing.pointBounceProbe.has_value(), presented,
            frame.diffuseGIRequested && settings.rayTracing.enablePointLightDiffuseGI,
            sceneQualified, settings.rayTracing.enableLitReflections);
        MatchDiffuseGIEnvironmentHistory(stats, presented, settings.rayTracing.enableSplitPointLightGIHistory);
    }

    [[nodiscard]] bool TryAccumulatePerformanceBytes(
        uint64& total,
        uint64 value) noexcept
    {
        if (value > std::numeric_limits<uint64>::max() - total)
            return false;
        total += value;
        return true;
    }

    [[nodiscard]] const char* GetPerformanceQualificationBackendName(
        RHIBackendType backend) noexcept
    {
        switch (backend)
        {
            case RHIBackendType::DX11: return "dx11";
            case RHIBackendType::DX12: return "dx12";
            case RHIBackendType::Vulkan: return "vulkan";
            case RHIBackendType::Metal: return "metal";
            case RHIBackendType::OpenGL: return "opengl";
            case RHIBackendType::None: break;
        }
        return "invalid";
    }

    [[nodiscard]] bool TryDerivePerspectiveCaptureDepthConvention(
        const RenderViewSnapshot& view,
        bool& outReverseZ) noexcept
    {
        outReverseZ = false;
        if (!std::isfinite(view.nearPlane) || !std::isfinite(view.farPlane) ||
            view.nearPlane <= 0.0f || view.farPlane <= view.nearPlane)
        {
            return false;
        }

        // The renderer uses a right-handed camera space (forward is -Z).
        // Derive, rather than assume, the frozen device convention from the
        // accepted projection. Orthographic matrices retain W and therefore
        // fail this perspective-only capture contract.
        const Vec4 nearClip = view.projectionMatrix *
            Vec4(0.0f, 0.0f, -view.nearPlane, 1.0f);
        const Vec4 farClip = view.projectionMatrix *
            Vec4(0.0f, 0.0f, -view.farPlane, 1.0f);
        if (!std::isfinite(nearClip.x) || !std::isfinite(nearClip.y) ||
            !std::isfinite(nearClip.z) || !std::isfinite(nearClip.w) ||
            !std::isfinite(farClip.x) || !std::isfinite(farClip.y) ||
            !std::isfinite(farClip.z) || !std::isfinite(farClip.w) ||
            std::abs(nearClip.w) <= 1.0e-6f ||
            std::abs(farClip.w) <= 1.0e-6f ||
            std::abs(nearClip.w - farClip.w) <= 1.0e-6f)
        {
            return false;
        }

        const float32 nearDepth = nearClip.z / nearClip.w;
        const float32 farDepth = farClip.z / farClip.w;
        if (!std::isfinite(nearDepth) || !std::isfinite(farDepth) ||
            nearDepth < -1.0e-4f || nearDepth > 1.0001f ||
            farDepth < -1.0e-4f || farDepth > 1.0001f ||
            std::abs(nearDepth - farDepth) <= 1.0e-6f)
        {
            return false;
        }
        outReverseZ = nearDepth > farDepth;
        return true;
    }

    [[nodiscard]] RenderFeatureCapabilityMask
    BuildRenderFeatureCapabilityMask(const RHICapabilities& capabilities) noexcept
    {
        RenderFeatureCapabilityMask mask =
            ToMask(RenderFeatureCapability::Graphics);
        if (capabilities.supportsComputePipeline)
        {
            mask |= ToMask(RenderFeatureCapability::Compute);
        }
        if (capabilities.supportsDescriptorSets)
        {
            mask |= ToMask(RenderFeatureCapability::DescriptorBindings);
        }
        if (capabilities.supportsRaytracing &&
            capabilities.supportsRaytracingPipeline)
        {
            mask |= ToMask(RenderFeatureCapability::RayTracing);
        }
        if (capabilities.supportsAccelerationStructureUpdate)
        {
            mask |= ToMask(
                RenderFeatureCapability::AccelerationStructureUpdate);
        }
        const bool independentFloatBlendReady =
            capabilities.supportsIndependentColorAttachmentBlend &&
            capabilities.maxColorAttachments >= 2 &&
            capabilities.SupportsColorAttachment(
                RHIFormat::RGBA16_FLOAT) &&
            capabilities.SupportsColorAttachmentBlend(
                RHIFormat::RGBA16_FLOAT) &&
            capabilities.SupportsColorAttachment(
                RHIFormat::R16_FLOAT) &&
            capabilities.SupportsColorAttachmentBlend(
                RHIFormat::R16_FLOAT);
        if (independentFloatBlendReady)
        {
            mask |= ToMask(RenderFeatureCapability::IndependentFloatBlend);
        }
        if (capabilities.maxColorAttachments >= 4)
        {
            mask |= ToMask(RenderFeatureCapability::MultipleRenderTargets);
        }
        // Exact RGBA16F UAV support remains an implementation/pipeline
        // readiness fact. This hardware bit only states that the backend has
        // the compute and descriptor primitives needed to attempt it.
        if (capabilities.supportsComputePipeline &&
            capabilities.supportsDescriptorSets)
        {
            mask |= ToMask(RenderFeatureCapability::StorageTexture);
        }
        return mask;
    }

    [[nodiscard]] RenderDeferredOpaqueExecutionStatus
    ToDeferredOpaqueExecutionStatus(RenderExecutionStatus status) noexcept
    {
        switch (status)
        {
            case RenderExecutionStatus::Completed:
                return RenderDeferredOpaqueExecutionStatus::Completed;
            case RenderExecutionStatus::Failed:
                return RenderDeferredOpaqueExecutionStatus::Failed;
            case RenderExecutionStatus::NotAttempted:
            default:
                return RenderDeferredOpaqueExecutionStatus::NotAttempted;
        }
    }

    [[nodiscard]] RenderHybridRayTracingShadowRoute
    ToPublicHybridShadowRoute(HybridRayTracingShadowRoute route) noexcept
    {
        switch (route)
        {
            case HybridRayTracingShadowRoute::RayTraced:
                return RenderHybridRayTracingShadowRoute::RayTraced;
            case HybridRayTracingShadowRoute::RasterCSM:
                return RenderHybridRayTracingShadowRoute::RasterCSM;
            case HybridRayTracingShadowRoute::Failed:
                return RenderHybridRayTracingShadowRoute::Failed;
            case HybridRayTracingShadowRoute::Disabled:
            default:
                return RenderHybridRayTracingShadowRoute::None;
        }
    }

    [[nodiscard]] RenderHybridRayTracingReflectionRoute
    ToPublicHybridReflectionRoute(
        HybridRayTracingReflectionRoute route) noexcept
    {
        switch (route)
        {
            case HybridRayTracingReflectionRoute::RayTraced:
                return RenderHybridRayTracingReflectionRoute::RayTraced;
            case HybridRayTracingReflectionRoute::ScreenSpaceReflection:
                return RenderHybridRayTracingReflectionRoute::ScreenSpaceReflection;
            case HybridRayTracingReflectionRoute::ReflectionProbe:
                return RenderHybridRayTracingReflectionRoute::ReflectionProbe;
            case HybridRayTracingReflectionRoute::ImageBasedLighting:
                return RenderHybridRayTracingReflectionRoute::ImageBasedLighting;
            case HybridRayTracingReflectionRoute::Failed:
                return RenderHybridRayTracingReflectionRoute::Failed;
            case HybridRayTracingReflectionRoute::Disabled:
            default:
                return RenderHybridRayTracingReflectionRoute::None;
        }
    }

    [[nodiscard]] const std::shared_ptr<const RenderFeatureChannelRegistry>&
    GetBuiltinRenderFeatureChannelRegistry()
    {
        static const auto registry =
            std::make_shared<const RenderFeatureChannelRegistry>(
                CreateBuiltinRenderFeatureChannelRegistry());
        return registry;
    }





    void PopulateSubmissionMeasurement(RenderPolicyDiagnostics& diagnostics)
    {
        RenderPolicyMeasurement& measurement = diagnostics.measurement;
        measurement.submissionCpuNanoseconds = 0;
        measurement.submissionCpuTimingAvailable = false;

        for (const RenderPassExecutionReport& pass :
             diagnostics.executionReport.passes)
        {
            if (pass.pass != RenderPassKind::Depth &&
                pass.pass != RenderPassKind::Opaque)
            {
                continue;
            }
            const std::array<const RenderPassLaneExecutionReport*, 2> lanes{
                &pass.gpuDrivenLane, &pass.directLane};
            for (const RenderPassLaneExecutionReport* lane : lanes)
            {
                if (!lane->submissionCpuTimingAvailable)
                {
                    continue;
                }
                measurement.submissionCpuNanoseconds +=
                    lane->submissionCpuNanoseconds;
                measurement.submissionCpuTimingAvailable = true;
            }
        }
    }

    bool IsExactPostRecordingGraphicsSubmission(
        const RenderSubmissionTracker& tracker,
        uint64 recordingGraphicsBaseline,
        const GPUCompletionToken& completion) noexcept
    {
        GPUCompletionToken normalized;
        if (!MergeGPUCompletionToken(normalized, completion) ||
            normalized.count == 0 ||
            tracker.Query(normalized) == GPUCompletionStatus::Lost)
        {
            return false;
        }

        uint64 graphicsValue = 0;
        for (uint8 pointIndex = 0; pointIndex < normalized.count; ++pointIndex)
        {
            const GPUCompletionPoint point = normalized.points[pointIndex];
            if (point.value != tracker.GetLastSubmittedValue(point.domain))
            {
                return false;
            }
            if (point.domain == GPUQueueDomain::Graphics)
            {
                graphicsValue = point.value;
            }
        }
        return graphicsValue != 0 &&
               graphicsValue > recordingGraphicsBaseline;
    }

    PostProcessSettings MakeDefaultRuntimePostProcessSettings()
    {
        PostProcessSettings settings;
        settings.enableToneMapping = true;
        settings.exposureSettings = {};
        settings.gamma = 2.2f;
        settings.toneMappingOperator = ToneMappingOperator::ACES;
        settings.enableBloom = true;
        settings.bloomIntensity = 0.0f;
        settings.antiAliasingMode = RenderAntiAliasingMode::None;
        settings.enableDOF = false;
        settings.enableMotionBlur = false;
        settings.enableColorGrading = false;
        settings.enableVignette = false;
        settings.enableChromaticAberration = false;
        settings.enableFilmGrain = false;
        settings.enableSSR = false;
        settings.enableRayTracedReflections = false;
        settings.enableRayTracedReflectionDenoise = true;
        return settings;
    }

    [[nodiscard]] RenderAmbientOcclusionSettings
    ResolveAmbientOcclusionSettings(
        const RenderFrameSettings& frameSettings) noexcept
    {
        RenderAmbientOcclusionSettings settings =
            frameSettings.postProcess.ambientOcclusion;
        settings.enabled = frameSettings.postProcess.enabled &&
            settings.enabled;
        return settings;
    }


}

bool SceneRendererExternalTargetDesc::IsValid() const
{
    return colorTarget &&
           colorTarget->GetWidth() > 0 &&
           colorTarget->GetHeight() > 0;
}

// The graph's recording result is not a presentation receipt. Retain only
// the current optional color request and emit it after exact submission
// and acceptance of the corresponding presentation.
struct SceneRenderer::LocalShadowCapture
{
    uint64 frame = 0;
    uint64 request = 0;
    uint64 graphIdentity = 0;
    uint64 generation = 0;
    uint64 plan = 0;
    uint64 atlasGeneration = 0;
    uint32 capacity = 0;
    uint32 mode = 0;
    uint64 pooledBytes = 0;
    LocalShadowPassExecutionEvidence atlas;
    bool receivers = false;
    bool submitted = false;
};

SceneRenderer::SceneRenderer()
    : m_gpuDrivenFrameOwner(std::make_unique<GPUDrivenFrameOwner>()),
      m_gpuSceneUpdate(std::make_unique<GPUSceneUpdate>()),
      m_lightingFrameOwner(std::make_unique<LightingFrameOwner>()),
      m_reflectionFrameOwner(std::make_unique<ReflectionFrameOwner>()),
      m_rayTracingFrameOwner(std::make_unique<RayTracingFrameOwner>()),
      m_viewHistoryCoordinator(std::make_unique<RenderViewHistoryCoordinator>()),
      m_evidence(std::make_unique<SceneRendererEvidence>()),
      m_sceneDrawPreparation(std::make_unique<SceneDrawPreparation>()),
      m_preparedSceneDraws(m_sceneDrawPreparation->GetSnapshot()),
      m_instanceBatchCache(std::make_unique<FrameInstanceBatchCache>())
{
}

SceneRenderer::SceneRenderer(
    std::unique_ptr<IShaderProgramProvider> shaderProgramProvider)
    : m_shaderProgramProvider(std::move(shaderProgramProvider)),
      m_gpuDrivenFrameOwner(std::make_unique<GPUDrivenFrameOwner>()),
      m_gpuSceneUpdate(std::make_unique<GPUSceneUpdate>()),
      m_lightingFrameOwner(std::make_unique<LightingFrameOwner>()),
      m_reflectionFrameOwner(std::make_unique<ReflectionFrameOwner>()),
      m_rayTracingFrameOwner(std::make_unique<RayTracingFrameOwner>()),
      m_viewHistoryCoordinator(std::make_unique<RenderViewHistoryCoordinator>()),
      m_evidence(std::make_unique<SceneRendererEvidence>()),
      m_sceneDrawPreparation(std::make_unique<SceneDrawPreparation>()),
      m_preparedSceneDraws(m_sceneDrawPreparation->GetSnapshot()),
      m_instanceBatchCache(std::make_unique<FrameInstanceBatchCache>())
{
}

SceneRenderer::~SceneRenderer()
{
    Shutdown();
}

bool SceneRenderer::SupportsHDRSceneColor() const
{
    const IRHIDevice* device = m_renderContext
        ? m_renderContext->GetDevice()
        : m_featureReportDeviceForTesting;
    if (!device)
    {
        return false;
    }

    switch (device->GetBackendType())
    {
        case RHIBackendType::DX11:
        case RHIBackendType::DX12:
        case RHIBackendType::Vulkan:
        case RHIBackendType::Metal:
        case RHIBackendType::OpenGL:
            return true;
        case RHIBackendType::Auto:
        case RHIBackendType::None:
        default:
            return false;
    }
}

ToneMappingOutputColorSpace SceneRenderer::ResolveToneMappingOutputColorSpace(RHIFormat outputFormat) const
{
    if (IsSRGBFormat(outputFormat))
    {
        return ToneMappingOutputColorSpace::Linear;
    }

    switch (outputFormat)
    {
        case RHIFormat::R16_FLOAT:
        case RHIFormat::R32_FLOAT:
        case RHIFormat::RG16_FLOAT:
        case RHIFormat::RG32_FLOAT:
        case RHIFormat::RG11B10_FLOAT:
        case RHIFormat::RGBA16_FLOAT:
        case RHIFormat::RGBA32_FLOAT:
            return ToneMappingOutputColorSpace::Linear;
        case RHIFormat::RGBA8_UNORM:
        case RHIFormat::BGRA8_UNORM:
        case RHIFormat::RGB10A2_UNORM:
        default:
            return ToneMappingOutputColorSpace::SRGB;
    }
}

bool SceneRenderer::ValidateDeferredToneMappingPresentationContract(
    const PostProcessStackExecuteStats& stats,
    RHIFormat backBufferFormat,
    std::string& outDiagnostic)
{
    outDiagnostic.clear();
    if (backBufferFormat == RHIFormat::Unknown ||
        stats.finalOutputFormat != backBufferFormat)
    {
        outDiagnostic =
            "DeferredQuality requires ToneMapping validation against the real backbuffer format";
        return false;
    }
    if (!stats.toneMappingBoundaryValid)
    {
        outDiagnostic = stats.toneMappingBoundaryWarning.empty()
            ? "DeferredQuality ToneMapping boundary is invalid"
            : stats.toneMappingBoundaryWarning;
        return false;
    }
    if (stats.fallbackCopyApplied)
    {
        outDiagnostic =
            "DeferredQuality cannot present HDR scene color through a fallback copy";
        return false;
    }
    if (stats.requestedToneMappingEffectCount != 1 ||
        stats.supportedToneMappingEffectCount != 1 ||
        stats.enabledToneMappingEffectCount != 1)
    {
        outDiagnostic =
            "DeferredQuality requires exactly one requested, supported, and enabled ToneMapping transform";
        return false;
    }

    const auto toneMappingPlan = std::find_if(
        stats.effectPlans.begin(), stats.effectPlans.end(),
        [](const PostProcessEffectExecutionPlan& plan)
        {
            return plan.effectName == "ToneMapping";
        });
    if (toneMappingPlan == stats.effectPlans.end() ||
        !toneMappingPlan->requested || !toneMappingPlan->supported ||
        !toneMappingPlan->enabled || !toneMappingPlan->pipelineReady)
    {
        outDiagnostic =
            "DeferredQuality ToneMapping pipeline is unavailable for the presentation boundary";
        return false;
    }
    return true;
}

bool SceneRenderer::ValidateDeferredToneMappingSemanticEvidence(
    const RenderGraph& graph,
    const PostProcessStackExecuteStats& stats,
    RHIFormat backBufferFormat,
    std::string& outDiagnostic)
{
    if (!ValidateDeferredToneMappingPresentationContract(
            stats, backBufferFormat, outDiagnostic))
    {
        return false;
    }
    if (stats.scheduledToneMappingEffectCount != 1)
    {
        outDiagnostic =
            "DeferredQuality did not schedule exactly one ToneMapping transform";
        return false;
    }

    const auto scheduledPlan = std::find_if(
        stats.effectPlans.begin(), stats.effectPlans.end(),
        [backBufferFormat](const PostProcessEffectExecutionPlan& plan)
        {
            return plan.effectName == "ToneMapping" && plan.scheduled &&
                   plan.inputFormat == RHIFormat::RGBA16_FLOAT &&
                   plan.outputFormat == backBufferFormat;
        });
    if (scheduledPlan == stats.effectPlans.end())
    {
        outDiagnostic =
            "DeferredQuality ToneMapping did not schedule the RGBA16F-to-backbuffer transform";
        return false;
    }

    const auto outcomes = graph.GetPassOutcomes();
    const auto toneMappingPass = std::find_if(
        outcomes.begin(), outcomes.end(),
        [](const RenderGraph::PassOutcome& pass)
        {
            return pass.name == "ToneMapping";
        });
    if (toneMappingPass == outcomes.end())
    {
        outDiagnostic =
            "DeferredQuality ToneMapping has no RenderGraph execution evidence";
        return false;
    }
    if (std::count_if(outcomes.begin(), outcomes.end(),
                      [](const RenderGraph::PassOutcome& pass)
                      {
                          return pass.name == "ToneMapping";
                      }) != 1)
    {
        outDiagnostic =
            "DeferredQuality RenderGraph contains multiple ToneMapping transforms";
        return false;
    }
    if (toneMappingPass->culled || !toneMappingPass->executedLastRun ||
        !toneMappingPass->semanticExecutionSucceededLastRun)
    {
        outDiagnostic = toneMappingPass->semanticExecutionDiagnostic.empty()
            ? "DeferredQuality ToneMapping did not record its required fullscreen draw"
            : toneMappingPass->semanticExecutionDiagnostic;
        return false;
    }
    return true;
}

SceneColorFormatPolicy SceneRenderer::ResolveSceneColorFormatPolicy(RHIFormat backBufferFormat,
                                                                    bool postProcessActive) const
{
    SceneColorFormatPolicy policy;
    policy.backBufferFormat = backBufferFormat;
    policy.toneMappingOutputFormat = backBufferFormat;
    policy.toneMappingOutputColorSpace = ResolveToneMappingOutputColorSpace(policy.toneMappingOutputFormat);
    policy.actualSceneColorFormat = backBufferFormat;

    if (backBufferFormat == RHIFormat::Unknown)
    {
        policy.hdrFallbackReason = "back buffer format is unavailable";
        return policy;
    }

    if (!postProcessActive)
    {
        policy.hdrFallbackReason = "post-process stack has no supported enabled effects";
        return policy;
    }

    if (!SupportsHDRSceneColor())
    {
        policy.hdrFallbackReason = "current RHI backend does not advertise HDR scene color support";
        return policy;
    }

    policy.actualSceneColorFormat = policy.requestedSceneColorFormat;
    policy.hdrSceneColorEnabled = true;
    policy.hdrFallbackReason.clear();
    return policy;
}

void SceneRenderer::Initialize(
    RenderContext* renderContext,
    RenderResourceRegistry* resourceRegistry,
    RenderRetirementQueue* retirementQueue,
    bool graphicsOnlyForPassDiagnostics)
{
    Initialize(renderContext, resourceRegistry, retirementQueue, graphicsOnlyForPassDiagnostics, {});
}

void SceneRenderer::Initialize(
    RenderContext* renderContext,
    RenderResourceRegistry* resourceRegistry,
    RenderRetirementQueue* retirementQueue,
    bool graphicsOnlyForPassDiagnostics,
    std::shared_ptr<RenderWorkBudget> workBudget)
{
    if (m_initialized)
    {
        RVX_CORE_WARN("SceneRenderer already initialized");
        return;
    }

    if (!renderContext || !resourceRegistry || !retirementQueue)
    {
        RVX_CORE_ERROR("SceneRenderer: Invalid render-owned dependencies");
        return;
    }
    if (!m_shaderProgramProvider)
    {
        RVX_CORE_ERROR(
            "SceneRenderer: Shader program provider was not injected");
        return;
    }

    m_graphicsOnlyForPassDiagnostics = graphicsOnlyForPassDiagnostics;
    m_renderContext = renderContext;
    m_renderResourceRegistry = resourceRegistry;
    m_retirementQueue = retirementQueue;
    if (m_defaultRenderComposition == nullptr)
    {
        m_defaultRenderComposition =
            std::make_unique<DefaultRenderComposition>();
    }
    m_rayTracingFrameOwner->Initialize(m_renderContext->GetDevice());

    // Create render graph
    m_renderGraph = std::make_unique<RenderGraph>();
    m_gpuSceneUploader = std::make_unique<GPUSceneUploader>();
    if (!m_gpuSceneUploader->Initialize(
            m_renderContext->GetDevice(),
            RenderContextInternalAccess::GetSubmissionTracker(*m_renderContext),
            workBudget))
    {
        // GPU-scene upload is diagnostics/future Tier 2 preparation only. A
        // failure here must never make the authoritative RenderScene fail.
        RVX_RENDER_WARN("SceneRenderer: GPUSceneUploader unavailable");
    }

    const FrameSynchronizer* frameSynchronizer = m_renderContext->GetFrameSynchronizer();
    const uint32 frameSlotCount = frameSynchronizer ? frameSynchronizer->GetFrameCount() : 1u;
    m_localShadowSlotCount = frameSlotCount;
    m_localShadowWorkBudget = workBudget;
    m_gpuDrivenFrameOwner->InitializeLanes(*m_renderContext, m_shaderProgramProvider.get(), frameSlotCount);

    // Create pipeline cache with shader reflection
    m_pipelineCache = std::make_unique<PipelineCache>(
        *m_shaderProgramProvider, CreateToneBloomPipelines(),
        CreateDeferredLightingPipelines(), CreateRayTracingPipelines(), CreateRasterPipelines(),
        CreatePostProcessPipelines());

    // Create material system after pipeline layouts are available.
    m_materialSystem = std::make_unique<MaterialSystem>();
    m_lightManager = std::make_unique<LightManager>();
    m_lightManager->Initialize(renderContext->GetDevice());
    m_clusteredLighting = std::make_unique<ClusteredLighting>();
    if (!m_clusteredLighting->Initialize(renderContext->GetDevice()))
    {
        m_clusteredLightingStats.fallbackReason = m_clusteredLighting->GetLastError();
        RVX_CORE_WARN("SceneRenderer: ClusteredLighting unavailable: {}",
                      m_clusteredLightingStats.fallbackReason);
    }

    // Create transient resource pool for RenderGraph
    m_transientResourcePool = std::make_unique<TransientResourcePool>();
    RenderSubmissionTracker* submissionTracker =
        RenderContextInternalAccess::GetSubmissionTracker(*m_renderContext);
    m_transientResourcePool->Initialize(m_renderContext->GetDevice(),
                                        submissionTracker,
                                        m_retirementQueue,
                                        frameSlotCount,
                                        std::move(workBudget));

    // Create resource view cache for automatic view management
    m_resourceViewCache = std::make_unique<ResourceViewCache>();
    m_resourceViewCache->Initialize(m_renderContext->GetDevice(),
                                    submissionTracker,
                                    m_retirementQueue);

    // Get render target format from swap chain
    RHIFormat rtFormat = RHIFormat::BGRA8_UNORM;
    if (m_renderContext->GetSwapChain())
    {
        rtFormat = m_renderContext->GetSwapChain()->GetFormat();
        RVX_CORE_INFO("SceneRenderer: Render target format from swap chain: {}", static_cast<int>(rtFormat));
    }
    else
    {
        RVX_CORE_WARN("SceneRenderer: Swap chain not ready, using default render target format: {}", static_cast<int>(rtFormat));
    }
    m_sceneColorFormatPolicy = ResolveSceneColorFormatPolicy(rtFormat, true);
    m_pipelineCache->SetRenderTargetFormats(m_sceneColorFormatPolicy.actualSceneColorFormat,
                                            m_sceneColorFormatPolicy.actualSceneColorFormat,
                                            m_sceneColorFormatPolicy.toneMappingOutputFormat);
    RVX_CORE_INFO("SceneRenderer: Pipeline formats scene={}, postProcessIntermediate={}, toneMappingOutput={}",
                  static_cast<int>(m_sceneColorFormatPolicy.actualSceneColorFormat),
                  static_cast<int>(m_sceneColorFormatPolicy.actualSceneColorFormat),
                  static_cast<int>(m_sceneColorFormatPolicy.toneMappingOutputFormat));
    if (!m_sceneColorFormatPolicy.hdrSceneColorEnabled)
    {
        RVX_CORE_WARN("SceneRenderer: HDR scene color fallback: {}",
                      m_sceneColorFormatPolicy.hdrFallbackReason);
    }

    // Initialize pipeline cache
    RVX_CORE_INFO("SceneRenderer: Initializing PipelineCache...");
    // Render owns logical shader asset IDs only.  Development and shipping
    // providers resolve those IDs to source or cooked artifacts respectively.
    if (m_pipelineCache->Initialize(m_renderContext->GetDevice(), "."))
    {
        m_pipelineCache->SetObjectConstantSubmissionTracker(
            RenderContextInternalAccess::GetSubmissionTracker(*m_renderContext));
        RVX_CORE_INFO("SceneRenderer: PipelineCache initialized successfully!");
        RVX_CORE_INFO("  OpaquePipeline: {}", m_pipelineCache->GetOpaquePipeline() ? "created" : "null");
    }
    else
    {
        RVX_CORE_ERROR("SceneRenderer: PipelineCache failed to initialize - rendering will be limited");
    }

    if (m_pipelineCache && m_pipelineCache->IsInitialized() && m_materialSystem)
    {
        if (!m_materialSystem->Initialize(
                m_renderContext->GetDevice(),
                m_pipelineCache->GetMaterialSetLayout(),
                m_renderResourceRegistry,
                m_resourceViewCache.get()))
        {
            RVX_CORE_ERROR("SceneRenderer: MaterialSystem failed to initialize");
        }
        else
        {
            m_materialSystem->SetMaterialConstantSubmissionTracker(
                RenderContextInternalAccess::GetSubmissionTracker(*m_renderContext));
        }
    }

    // Seal the compatibility ForwardStandard composition before any frame.
    if (!SetupDefaultRenderFeatures())
    {
        // A failed registration attempt must not leave an "installed" marker
        // paired with a cleared or partially composed pass set. Tear down the
        // entire private composition so a later Initialize retry starts from
        // a coherent ownership boundary.
        if (m_defaultRenderComposition != nullptr)
        {
            m_defaultRenderComposition->Shutdown();
            m_defaultRenderComposition.reset();
        }
        return;
    }
    SetupDefaultPostProcess();

    m_loggedInitialRenderGraphStats = false;
    m_initialized = true;
    RVX_CORE_DEBUG("SceneRenderer initialized");
}

void SceneRenderer::Shutdown(bool deviceLost)
{
    if (m_staticLocalShadows)
        m_staticLocalShadows->Shutdown(deviceLost);
    m_staticLocalShadows.reset();
    m_localShadowWorkBudget.reset();
    m_localShadowCapture.reset();
    m_localShadowBudgetEpoch = 0;
    m_localShadowSlotCount = 0;
    InvalidateRenderFramePlan();
    // The tracker is borrowed. A late completion cannot belong to a recording
    // after its device is gone, even if the new device reuses the same slot.
    ClearRecordingSubmissionBoundary();
    if (deviceLost)
        m_frameAccessSnapshotRollback = {};
    else
        RestoreProvisionalFrameAccessSnapshots();
    m_instanceBatchCache->Clear();
    m_rasterCopyCache.reset();
    // Do not release timing query/readback resources while their submission is
    // still completion-owned.  The timing owner is responsible for retaining
    // a terminal sample; a shutdown path must never turn an in-flight sample
    // into fabricated "unavailable" evidence.
    const RenderGraphPassTimingState timingState =
        m_qualificationPassTiming->GetDiagnostics().state;
    if (timingState == RenderGraphPassTimingState::Unavailable ||
        timingState == RenderGraphPassTimingState::Idle ||
        timingState == RenderGraphPassTimingState::Completed ||
        timingState == RenderGraphPassTimingState::Rejected)
    {
        m_qualificationPassTiming->Shutdown(false);
    }
    if (deviceLost || !m_qualityPerformanceSession.HasPendingCompletion())
        m_qualityPerformanceSession.Shutdown(deviceLost);
    AbandonAcceptedFrameHistory();
    if (GetPostProcessStack())
    {
        GetPostProcessStack()->GetExposureController()
            .CancelQualificationProbe();
    }
    m_exposureProbeCompletion.reset();
    m_exposureProbeHistoryIdentity.reset();
    m_exposureProbeSourceExecutionReceipt.reset();
    m_exposureProbePresented = false;
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasAmbientOcclusion())
    {
        m_defaultRenderComposition->AmbientOcclusionAbandonQualificationProbe();
    }
    m_ambientOcclusionProbeHistoryIdentity.reset();
    m_ambientOcclusionProbeSourceExecutionReceipt.reset();
    m_ambientOcclusionProbeSubmissionAccepted = false;
    m_ambientOcclusionProbePresented = false;
    m_ambientOcclusionProbeAbandoned = false;
    if (FindPostProcessEffect<ScreenSpaceOutlinePass>() != nullptr)
    {
        FindPostProcessEffect<ScreenSpaceOutlinePass>()->AbandonQualificationProbe();
    }
    m_toonOutlineProbeSourceExecutionReceipt.reset();
    m_toonOutlineProbeSubmissionAccepted = false;
    m_toonOutlineProbePresented = false;
    m_toonOutlineProbeAbandoned = false;
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasReflection())
    {
        m_defaultRenderComposition->ReflectionAbandonSSRQualificationProbe();
    }
    m_reflectionProbeSourceExecutionReceipt.reset();
    m_reflectionProbeSourceDiagnostics.reset();
    m_hiZReflectionProbeBinding = {};
    m_reflectionProbeSubmissionAccepted = false;
    m_reflectionProbePresented = false;
    m_reflectionProbeAbandoned = false;
    if (m_viewHistoryCoordinator)
    {
        m_viewHistoryCoordinator->Clear();
    }
    m_environmentIBLRequested = false;
    m_lightingFrameOwner->ClearLightingPlan();
    m_lightingFramePlanFailureReason.clear();
    if (m_gpuSceneUploader)
    {
        m_gpuSceneUploader->ReleaseUnsubmittedFrame();
        m_gpuSceneUploader->Shutdown();
        m_gpuSceneUploader.reset();
    }
    if (m_gpuSceneUpdate)
    {
        m_gpuSceneUpdate->Clear();
    }
    if (m_submissionBatch)
    {
        RVX_ASSERT_MSG(m_retirementQueue != nullptr,
                       "Pending submission ownership requires retirement queue");
        m_submissionBatch->ReleaseUnsubmitted(*m_retirementQueue);
        m_submissionBatch.reset();
    }

    // The composition owns both the registry adapter and post-process stack,
    // while the adapter still borrows the stack. Sever that internal binding
    // before the composition tears both sides down.
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasPostProcessPipeline())
    {
        m_defaultRenderComposition->PostProcessSetStack(nullptr);
    }
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasAmbientOcclusion())
    {
        m_defaultRenderComposition->AmbientOcclusionShutdown();
    }
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasVolumetricLighting())
    {
        m_defaultRenderComposition->VolumetricLightingShutdown();
    }
    if (m_defaultRenderComposition) m_defaultRenderComposition->ResetLocalShadowRecording();
    if (m_defaultRenderComposition != nullptr)
    {
        m_defaultRenderComposition->Shutdown();
        m_defaultRenderComposition.reset();
    }
    m_pendingRenderExecutionReceipt.reset();
    m_pendingReflectionDiagnostics.reset();
    m_lastAttemptedRenderExecutionReceipt = {};
    m_completedRenderExecutionReceipt = {};
    m_completedReflectionDiagnostics = {};
    m_completedHiZReflectionQualificationReceipt = {};
    m_completedHiZReflectionQualificationDiagnostics = {};
    m_nextHiZReflectionProbeGeneration = 0;
    // The public copies must expire with their device. Apply alone does not
    // publish new diagnostics, even when the recovered frame reuses a sequence.
    m_frameDiagnostics = {};
    m_toolDiagnosticsSnapshot = {};
    m_submissionQualifiedFrameDiagnostics = false;
    m_activeRenderPassResults.reset();
    m_activeRenderPassIdentity = {};
    m_presentedTemporalPresentationState.reset();
    m_activeRenderDeformationResources.reset();
    m_featureCompositionFailureReason.clear();
    if (m_materialSystem)
    {
        m_materialSystem->Shutdown();
        m_materialSystem.reset();
    }
    if (m_lightManager)
    {
        m_lightManager->Shutdown();
        m_lightManager.reset();
    }
    if (m_clusteredLighting)
    {
        m_clusteredLighting->Shutdown();
        m_clusteredLighting.reset();
    }

    if (m_pipelineCache)
    {
        m_pipelineCache->Shutdown();
        m_pipelineCache.reset();
    }

    if (m_transientResourcePool)
    {
        m_transientResourcePool->Shutdown();
        m_transientResourcePool.reset();
    }

    if (m_resourceViewCache)
    {
        m_resourceViewCache->Shutdown();
        m_resourceViewCache.reset();
    }

    m_rayTracingFrameOwner->Shutdown();
    m_hybridRayTracingFramePlan.reset();
    m_pendingHybridRayTracingObservation = {};
    m_hybridRayTracingExecutionReceipt.reset();

    m_gpuDrivenFrameOwner->ShutdownLanes();

    m_renderGraph.reset();
    // Invalidate the graph import first. Release the depth view before its
    // backing image while the RenderContext still owns the device.
    m_viewData.depthTarget = {};
    m_depthGraphHandle = {};
    m_depthAccessSnapshot = MakeRHITextureAccessSnapshot(
        RHIResourceState::Undefined,
        RHIShaderStage::None,
        GPUQueueDomain::Graphics,
        RHIContentValidity::Invalid);
    m_depthTextureView.Reset();
    m_depthTexture.Reset();
    m_depthWidth = 0;
    m_depthHeight = 0;
    ClearBackBufferState();
    m_externalRenderTarget = {};
    m_externalRenderTargetStats = {};
    m_evidence->ResetDeviceEvidence();
    m_pendingTemporalHistoryReset = false;
    m_renderScene.Clear();
    m_preGraphPrepareCallbacks.clear();
    m_renderResourceRegistry = nullptr;
    m_retirementQueue = nullptr;
    m_renderContext = nullptr;
    m_initialized = false;

    if (Log::GetCoreLogger())
    {
        RVX_CORE_DEBUG("SceneRenderer shutdown");
    }
}

void SceneRenderer::RequestTemporalHistoryReset()
{
    m_pendingTemporalHistoryReset = true;
    m_presentedTemporalPresentationState.reset();
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasAmbientOcclusion())
    {
        m_defaultRenderComposition->AmbientOcclusionResetHistory();
    }
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasVolumetricLighting())
    {
        m_defaultRenderComposition->VolumetricLightingResetHistory();
    }
    if (m_viewHistoryCoordinator)
    {
        m_viewHistoryCoordinator->RequestReset(
            RenderHistoryResetReason::ExplicitDiscontinuity);
    }
}

void SceneRenderer::EvaluateAcceptedFrameHistory(
    const RenderFramePacketV5& frame,
    RenderFrameApplyResult& result) noexcept
{
    // A newer accepted packet supersedes an unpresented candidate. The old
    // identity must never become reusable merely because a later candidate
    // happened to reach presentation.
    if (m_pendingRenderExecutionReceipt.has_value())
    {
        RenderExecutionReceipt superseded =
            *m_pendingRenderExecutionReceipt;
        if (m_staticLocalShadows)
            m_staticLocalShadows->Discard();
        m_localShadowCapture.reset();
        superseded.presented = false;
        superseded.succeeded = false;
        superseded.diagnostic =
            "Render execution receipt was superseded before presentation";
        m_lastAttemptedRenderExecutionReceipt = std::move(superseded);
        m_pendingRenderExecutionReceipt.reset();
    }
    AbandonAcceptedFrameHistory();

    if (!m_viewHistoryCoordinator)
    {
        // Construction creates the coordinator, but keep this boundary
        // fail-closed if a future lifecycle path changes that invariant.
        result.temporalHistoryReset = true;
        return;
    }

    // The retained RenderScene advances this state only from
    // MarkAcceptedFramePresented(), after RenderSubsystem has presented the
    // submitted frame. It is therefore the sole source for the legacy camera
    // reprojection input. This deliberately says nothing about TAA, shadow,
    // reflection, or any other effect-owned temporal resource.
    const bool committedCameraProjectionAvailable =
        m_renderScene.GetLastRenderedFrameSequence() != 0;
    const RenderHistoryAvailability availability =
        m_viewHistoryCoordinator->Evaluate(
            frame, committedCameraProjectionAvailable);

    result.temporalHistoryReset = result.temporalHistoryReset ||
        m_pendingTemporalHistoryReset || !availability.available;
    if (availability.identity.IsValid())
    {
        m_activeViewHistoryCandidate = availability.identity;
        m_activeViewHistoryAvailability = availability;
    }
}

void SceneRenderer::AbandonAcceptedFrameHistory() noexcept
{
    if (m_defaultRenderComposition)
        m_defaultRenderComposition->AbandonIndirectHistoryCandidates();
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasVolumetricLighting())
    {
        m_defaultRenderComposition->VolumetricLightingAbandonHistoryCandidate();
    }
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasAmbientOcclusion())
    {
        if (m_ambientOcclusionProbeSubmissionAccepted &&
            !m_ambientOcclusionProbePresented)
        {
            m_defaultRenderComposition->AmbientOcclusionAbandonQualificationProbe();
            m_ambientOcclusionProbeAbandoned = true;
        }
        m_defaultRenderComposition->AmbientOcclusionAbandonHistoryCandidate();
    }
    if (FindPostProcessEffect<ScreenSpaceOutlinePass>() != nullptr)
    {
        if (m_toonOutlineProbeSubmissionAccepted &&
            !m_toonOutlineProbePresented)
        {
            FindPostProcessEffect<ScreenSpaceOutlinePass>()->AbandonQualificationProbe();
            m_toonOutlineProbeAbandoned = true;
        }
    }
    const bool reflectionProbeBoundToAcceptedFrame =
        (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasReflection()) &&
        m_defaultRenderComposition->ReflectionGetPendingSSRQualificationProbeIdentity()
            .has_value();
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasReflection() &&
        !m_reflectionProbePresented &&
        (m_reflectionProbeSubmissionAccepted ||
         reflectionProbeBoundToAcceptedFrame))
    {
        m_defaultRenderComposition->ReflectionAbandonSSRQualificationProbe();
        m_reflectionProbeSourceExecutionReceipt.reset();
        m_reflectionProbeSourceDiagnostics.reset();
        m_hiZReflectionProbeBinding = {};
        m_reflectionProbeSubmissionAccepted = false;
        m_reflectionProbePresented = false;
        m_reflectionProbeAbandoned = true;
    }
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasPostProcessPipeline())
    {
        m_defaultRenderComposition->PostProcessAbandonTemporalHistoryCandidate();
    }
    if (FindCompositionPass<RayTracedReflectionPass>() != nullptr &&
        m_activeViewHistoryCandidate.has_value())
    {
        FindCompositionPass<RayTracedReflectionPass>()->AbandonSubmittedHistory(
            *m_activeViewHistoryCandidate);
    }
    if (m_activeViewHistoryCandidate.has_value() &&
        m_viewHistoryCoordinator)
    {
        m_viewHistoryCoordinator->Abandon(*m_activeViewHistoryCandidate);
    }
    m_activeViewHistoryCandidate.reset();
    m_activeViewHistoryAvailability.reset();
    m_pendingTemporalPresentationState.reset();
}

void SceneRenderer::PrepareForSwapChainResize()
{
    if (m_staticLocalShadows)
        m_staticLocalShadows->Discard();
    m_localShadowCapture.reset();
    InvalidateRenderFramePlan();
    if (!m_initialized)
        return;

    if (m_pipelineCache)
    {
        m_pipelineCache->ResetFrameResourceBindings();
    }

    if (m_renderGraph)
    {
        m_renderGraph.reset();
    }

    if (m_resourceViewCache)
    {
        m_resourceViewCache->Clear();
    }

    m_depthTextureView.Reset();
    m_depthTexture.Reset();
    m_depthWidth = 0;
    m_depthHeight = 0;
    m_depthAccessSnapshot = MakeRHITextureAccessSnapshot(
        RHIResourceState::Undefined,
        RHIShaderStage::None,
        GPUQueueDomain::Graphics,
        RHIContentValidity::Invalid);

    m_depthGraphHandle = {};
    m_viewData.depthTarget = {};
    ClearBackBufferState();
    RequestTemporalHistoryReset();
}

void SceneRenderer::ClearBackBufferState() noexcept
{
    m_backBufferAccessSnapshots.clear();
    m_backBufferGraphHandle = {};
    m_activeBackBufferIndex = RVX_INVALID_INDEX;
    m_lastSwapChainWidth = 0;
    m_lastSwapChainHeight = 0;
    m_viewData.colorTarget = {};
    m_viewData.velocityTarget = {};
    m_viewData.reactiveMaskTarget = {};
}

void SceneRenderer::SetExternalRenderTarget(const SceneRendererExternalTargetDesc& desc)
{
    const bool targetChanged =
        m_externalRenderTarget.colorTarget != desc.colorTarget ||
        m_externalRenderTarget.depthTarget != desc.depthTarget ||
        m_externalRenderTarget.colorInitialState != desc.colorInitialState ||
        m_externalRenderTarget.colorFinalState != desc.colorFinalState ||
        m_externalRenderTarget.depthInitialState != desc.depthInitialState ||
        m_externalRenderTarget.depthFinalState != desc.depthFinalState ||
        (m_externalRenderTargetStats.width != 0 &&
         desc.colorTarget &&
         (m_externalRenderTargetStats.width != desc.colorTarget->GetWidth() ||
          m_externalRenderTargetStats.height != desc.colorTarget->GetHeight() ||
          m_externalRenderTargetStats.colorFormat != desc.colorTarget->GetFormat())) ||
        (m_externalRenderTargetStats.depthFormat != RHIFormat::Unknown &&
         desc.depthTarget &&
         m_externalRenderTargetStats.depthFormat != desc.depthTarget->GetFormat());

    m_externalRenderTarget = desc;
    if (targetChanged)
    {
        InvalidateRenderFramePlan();
        RequestTemporalHistoryReset();
    }
}

void SceneRenderer::ClearExternalRenderTarget()
{
    InvalidateRenderFramePlan();
    m_externalRenderTarget = {};
    m_externalRenderTargetStats = {};
    RequestTemporalHistoryReset();
}

const SceneGPUDrivenCullingStats& SceneRenderer::GetGPUDrivenCullingStats() const
{
    return m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats;
}

namespace
{
    void ApplyCullingSettings(GPUCulling* depth, GPUCulling* opaque, const GPUCullingConfig& config)
    {
        if (depth)
            depth->SetConfig(config);
        if (opaque)
            opaque->SetConfig(config);
    }
}

void SceneRenderer::SetGPUDrivenCullingConfig(const GPUCullingConfig& config)
{
    InvalidateRenderFramePlan();
    ApplyCullingSettings(m_gpuDrivenFrameOwner->m_depthGPUCulling.get(),
                         m_gpuDrivenFrameOwner->m_opaqueGPUCulling.get(), config);
}

GPUCullingConfig SceneRenderer::GetGPUDrivenCullingConfig() const
    {
        const GPUCulling* owner = m_gpuDrivenFrameOwner->m_opaqueGPUCulling
            ? m_gpuDrivenFrameOwner->m_opaqueGPUCulling.get()
            : m_gpuDrivenFrameOwner->m_depthGPUCulling.get();
        return owner ? owner->GetConfig() : GPUCullingConfig{};
    }

void SceneRenderer::SetGPUDrivenCullingMode(RenderGPUDrivenMode mode)
{
    m_gpuDrivenCullingMode = mode;
    InvalidateRenderFramePlan();
    m_gpuDrivenCullingEnabled = false;
}

void SceneRenderer::SetGPUDrivenCullingEnabled(bool enabled)
{
    SetGPUDrivenCullingMode(enabled
                                ? RenderGPUDrivenMode::ForceEnabled
                                : RenderGPUDrivenMode::ForceDisabled);
}

void SceneRenderer::RefreshFrameDiagnostics(bool renderAttempted,
                                            bool rendered,
                                            bool graphBuilt,
                                            bool graphCompiled,
                                            const char* skippedReason,
                                            DiagnosticsUpdate update)
{
    // Only NotifySubmission with the exact post-recording token can refine
    // this snapshot. The live graph can already contain a different definition.
    const bool refining = update == DiagnosticsUpdate::Submission;
    const bool recordedGraph = refining && graphBuilt &&
        m_toolDiagnosticsSnapshot.renderGraphDiagnosticsAvailable;
    SceneRendererFrameDiagnostics diagnostics;
    diagnostics.frameCount = refining
        ? m_frameDiagnostics.frameCount : ++m_frameDiagnosticsCounter;
    diagnostics.renderAttempted = renderAttempted;
    diagnostics.rendered = rendered;
    diagnostics.graphBuilt = graphBuilt;
    diagnostics.graphCompiled = graphCompiled;
    diagnostics.graphExecutionSkipped = renderAttempted && !rendered;
    diagnostics.skippedReason = skippedReason ? skippedReason : "";
    diagnostics.attemptedExecutionReceipt =
        m_lastAttemptedRenderExecutionReceipt;
    diagnostics.presentedExecutionReceipt =
        m_completedRenderExecutionReceipt;
    diagnostics.mutationEvidence = m_evidence->GetCompletedMutationEvidence();
    m_evidence->ProjectPresentedBindings(diagnostics);

    diagnostics.renderSceneObjectCount = m_renderScene.GetObjectCount();
    diagnostics.renderSceneLightCount = m_renderScene.GetLightCount();
    diagnostics.visibleObjectCount = m_preparedSceneDraws->visibleObjectIndices.size();
    if (const auto* taa = FindPostProcessEffect<TAA>())
    {
        const auto& resolved = taa->GetLastResolveStats();
        diagnostics.stationaryRasterCoverage = rendered && resolved.executed &&
            resolved.historySampled && resolved.stationaryRasterCoverage &&
            resolved.historyIdentity.previousFrame.frameSequence == m_renderScene.GetAcceptedHeader().sequence;
    }
    diagnostics.opaqueDrawItemCount = m_preparedSceneDraws->opaqueDrawItems.size();
    diagnostics.maskedDrawItemCount = m_preparedSceneDraws->maskedDrawItems.size();
    diagnostics.transparentDrawItemCount = m_preparedSceneDraws->transparentDrawItems.size();
    diagnostics.transparentRejectedNonFiniteDepthCount =
        m_preparedSceneDraws->transparentDrawListDiagnostics.rejectedNonFiniteDepthCount;
    diagnostics.transparentOrderValid =
        m_preparedSceneDraws->transparentDrawListDiagnostics.orderValid;
    diagnostics.transparentOrderHash =
        m_preparedSceneDraws->transparentDrawListDiagnostics.orderHash;
    if (m_activeRenderPassResults != nullptr &&
        m_activeRenderPassResults->identity == m_activeRenderPassIdentity)
    {
        const TransparentPassDrawStats& transparentStats =
            m_activeRenderPassResults->transparentStats;
        diagnostics.transparentCandidateDrawItemCount =
            transparentStats.candidateDrawItemCount;
        diagnostics.transparentPreparedDrawItemCount =
            transparentStats.preparedDrawItemCount;
        diagnostics.transparentExecutedPacketCount =
            transparentStats.executedPacketCount;
        diagnostics.transparentExecutedDrawCount =
            transparentStats.executedDrawCount;
        diagnostics.transparentAlphaBlendDrawCount =
            transparentStats.alphaBlendDrawCount;
        diagnostics.transparentPremultipliedDrawCount =
            transparentStats.premultipliedDrawCount;
        diagnostics.transparentAdditiveDrawCount =
            transparentStats.additiveDrawCount;
        diagnostics.transparentThinTransmissionDrawCount =
            transparentStats.thinTransmissionDrawCount;
        diagnostics.transparentOpaqueSceneColorPyramidReady =
            transparentStats.opaqueSceneColorPyramidReady;
        diagnostics.transparentOpaqueSceneColorPyramidBuilt =
            transparentStats.opaqueSceneColorPyramidBuilt;
        diagnostics.transparentReactiveMaskAttachmentBound =
            transparentStats.reactiveMaskAttachmentBound;
        diagnostics.transparentReactiveMaskWriteDrawCount =
            transparentStats.reactiveMaskWriteDrawCount;
        diagnostics.transparentTranslucencyPriorityBucketCount =
            transparentStats.translucencyPriorityBucketCount;
        diagnostics.transparentTranslucencyFallbackCount =
            transparentStats.translucencyFallbackCount;
        diagnostics.transparentSkippedMaterialBindingCount =
            transparentStats.skippedMaterialBindingCount;
        diagnostics.transparentSkippedResourceCount =
            transparentStats.skippedResourceCount;
        diagnostics.transparentSkippedExecutionDrawCount =
            transparentStats.skippedExecutionDrawCount;
        diagnostics.transparentMaterialBindingCount =
            transparentStats.materialBindingCount;
        diagnostics.transparentMaterialFallbackBindingCount =
            transparentStats.materialFallbackBindingCount;
        diagnostics.transparentMaterialTextureFlags =
            transparentStats.materialTextureFlags;
        diagnostics.transparentMaterialFallbackTextureFlags =
            transparentStats.materialFallbackTextureFlags;
        diagnostics.transparentNoWork = transparentStats.noWork;
        diagnostics.transparentPreflightFailed = transparentStats.preflightFailed;
        diagnostics.transparentExecutionFailed = transparentStats.executionFailed;
    }
    diagnostics.featureExtractionStats = m_featureExtractionStats;
    diagnostics.pointLightCount = m_localLightingStats.pointLightCount;
    diagnostics.spotLightCount = m_localLightingStats.spotLightCount;
    diagnostics.lightConstantsBufferReady = m_localLightingStats.lightConstantsBufferReady;
    diagnostics.pointLightsBufferReady = m_localLightingStats.pointLightsBufferReady;
    diagnostics.spotLightsBufferReady = m_localLightingStats.spotLightsBufferReady;
    if (m_pipelineCache)
    {
        const FrameLightBindingResult& frameLightBinding =
            m_pipelineCache->GetLastFrameLightBindingResult();
        m_localLightingStats.frameLightResourcesBound = frameLightBinding.lightResourcesBound;
        m_localLightingStats.frameLightFallbackReason = frameLightBinding.fallbackReason;
    }
    diagnostics.frameLightResourcesBound = m_localLightingStats.frameLightResourcesBound;
    diagnostics.frameLightFallbackReason = m_localLightingStats.frameLightFallbackReason;
    diagnostics.pointShadowRequestCount = m_localLightingStats.pointShadowRequestCount;
    diagnostics.spotShadowRequestCount = m_localLightingStats.spotShadowRequestCount;
    diagnostics.localShadowRequestCount = m_localLightingStats.localShadowRequestCount;
    diagnostics.localShadowCasterDrawCount =
        m_localLightingStats.localShadowCasterDrawCount;
    diagnostics.localShadowAtlasReady = m_localLightingStats.localShadowAtlasReady;
    diagnostics.localShadowFallbackReason = m_localLightingStats.localShadowFallbackReason;
    diagnostics.localLightingAvailable = m_lightManager != nullptr;
    diagnostics.pointLightRequestedCount =
        m_localLightingStats.pointLightRequestedCount;
    diagnostics.pointLightAdmittedCount =
        m_localLightingStats.pointLightAdmittedCount;
    diagnostics.pointLightCapacity = m_localLightingStats.pointLightCapacity;
    diagnostics.pointLightOverflowCount =
        m_localLightingStats.pointLightOverflowCount;
    diagnostics.spotLightRequestedCount =
        m_localLightingStats.spotLightRequestedCount;
    diagnostics.spotLightAdmittedCount =
        m_localLightingStats.spotLightAdmittedCount;
    diagnostics.spotLightCapacity = m_localLightingStats.spotLightCapacity;
    diagnostics.spotLightOverflowCount =
        m_localLightingStats.spotLightOverflowCount;
    diagnostics.pointShadowSupported =
        m_localLightingStats.pointShadowSupported;
    diagnostics.pointShadowUnsupportedReason =
        m_localLightingStats.pointShadowUnsupportedReason;
    diagnostics.spotShadowSupported =
        m_localLightingStats.spotShadowSupported;
    diagnostics.spotShadowUnsupportedReason =
        m_localLightingStats.spotShadowUnsupportedReason;
    diagnostics.reflection = m_completedReflectionDiagnostics;
    diagnostics.hiZReflectionQualificationReceipt =
        m_completedHiZReflectionQualificationReceipt;
    diagnostics.hiZReflectionQualification =
        m_completedHiZReflectionQualificationDiagnostics;
    diagnostics.clusteredLightingInitialized = m_clusteredLightingStats.initialized;
    diagnostics.clusteredLightingFrameBegun = m_clusteredLightingStats.frameBegun;
    diagnostics.clusteredLightingLightsAssigned = m_clusteredLightingStats.lightsAssigned;
    diagnostics.clusteredLightingGpuBuffersUploaded = m_clusteredLightingStats.gpuBuffersUploaded;
    diagnostics.clusteredLightingClusterAABBBufferReady = m_clusteredLightingStats.clusterAABBBufferReady;
    diagnostics.clusteredLightingClusterBufferReady = m_clusteredLightingStats.clusterBufferReady;
    diagnostics.clusteredLightingLightIndexBufferReady = m_clusteredLightingStats.lightIndexBufferReady;
    diagnostics.clusteredLightingConstantsBufferReady = m_clusteredLightingStats.clusterConstantsBufferReady;
    diagnostics.clusteredLightingClusterCount = m_clusteredLightingStats.clusterCount;
    diagnostics.clusteredLightingLightIndexCount = m_clusteredLightingStats.lightIndexCount;
    diagnostics.clusteredLightingActiveClusters = m_clusteredLightingStats.activeClusters;
    diagnostics.clusteredLightingTotalLightAssignments = m_clusteredLightingStats.totalLightAssignments;
    diagnostics.clusteredLightingMaxLightsInCluster = m_clusteredLightingStats.maxLightsInCluster;
    diagnostics.clusteredLightingAvgLightsPerCluster = m_clusteredLightingStats.avgLightsPerCluster;
    diagnostics.clusteredLightingFallbackReason = m_clusteredLightingStats.fallbackReason;

    diagnostics.registeredPassCount = m_passChainStats.registeredPassCount;
    diagnostics.graphPassCount = m_passChainStats.graphPassCount;
    diagnostics.skippedDisabledPassCount = m_passChainStats.skippedDisabledPassCount;
    diagnostics.skippedUnsupportedPassCount = m_passChainStats.skippedUnsupportedPassCount;
    diagnostics.passStatuses = m_passChainStats.passStatuses;
    const RenderPassStatus* directionalShadowStatus = nullptr;
    for (const RenderPassStatus& status : diagnostics.passStatuses)
    {
        if (status.name == "ShadowPass")
        {
            directionalShadowStatus = &status;
            break;
        }
    }

    diagnostics.directionalShadowRequested =
        directionalShadowStatus != nullptr &&
        directionalShadowStatus->requestedEnabled;
    diagnostics.directionalShadowSupported =
        directionalShadowStatus != nullptr &&
        directionalShadowStatus->supported;

    const bool hasCurrentDirectionalShadowResults =
        m_activeRenderPassResults != nullptr &&
        m_activeRenderPassResults->identity == m_activeRenderPassIdentity;
    diagnostics.directionalShadowAvailable = hasCurrentDirectionalShadowResults;
    if (hasCurrentDirectionalShadowResults)
    {
        const DirectionalShadowRecordOutput& directionalShadowOutput =
            m_activeRenderPassResults->directionalShadowOutput;
        const ShadowPassStats& shadowStats =
            m_activeRenderPassResults->shadowStats;
        diagnostics.directionalShadowRequestedCascadeCount =
            diagnostics.directionalShadowRequested
                ? m_shadowPassConfig.numCascades
                : 0u;
        diagnostics.directionalShadowProducedCascadeCount =
            static_cast<uint32>(
                directionalShadowOutput.cascadeViewProjections.size());
        diagnostics.directionalShadowResolvedCascadeCount =
            shadowStats.resolvedCascadeViewCount;
        diagnostics.directionalShadowMapSize =
            directionalShadowOutput.shadowMapSize;
        diagnostics.directionalShadowCasterCount =
            shadowStats.shadowCasterCount;
        diagnostics.directionalShadowDrawCount = shadowStats.drawCount;
        diagnostics.directionalShadowOutputReady =
            directionalShadowOutput.enabled &&
            directionalShadowOutput.IsCompatibleWith(
                m_activeRenderPassIdentity);
        diagnostics.directionalShadowSamplingEnabled =
            diagnostics.directionalShadowOutputReady &&
            m_activeRenderPassResults->opaqueShadowStats.frameShadowReady;
    }

    if (diagnostics.directionalShadowRequested)
    {
        if (!diagnostics.directionalShadowSupported)
        {
            diagnostics.directionalShadowReason =
                directionalShadowStatus->unsupportedReason.empty()
                    ? "directional shadow pass is unsupported"
                    : directionalShadowStatus->unsupportedReason;
        }
        else if (!diagnostics.directionalShadowAvailable)
        {
            diagnostics.directionalShadowReason =
                "directional shadow record results are unavailable for the active graph";
        }
        else if (!m_primaryDirectionalLight.IsShadowEligible())
        {
            diagnostics.directionalShadowReason =
                "no shadow-eligible primary directional light is available";
        }
        else if (!std::isfinite(m_shadowPassConfig.maxDistance) ||
                 m_shadowPassConfig.maxDistance <=
                     std::max(0.001f, m_viewData.nearPlane))
        {
            diagnostics.directionalShadowReason =
                "directional shadow maximum distance does not cover the near clip plane";
        }
        else if (!diagnostics.directionalShadowOutputReady)
        {
            diagnostics.directionalShadowReason =
                "directional shadow output is not ready for the active graph";
        }
        else if (!diagnostics.directionalShadowSamplingEnabled)
        {
            diagnostics.directionalShadowReason =
                "directional shadow output was not sampled by the opaque pass";
        }
    }
    if (m_renderResourceRegistry)
    {
        diagnostics.gpuResourceStats = m_renderResourceRegistry->GetStats();
    }
    diagnostics.gpuDrivenCullingStats = m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats;
    diagnostics.gpuDrivenCullingStats.gpuSceneDepthQualification =
        m_gpuDrivenFrameOwner->m_depthGPUCulling
            ? m_gpuDrivenFrameOwner->m_depthGPUCulling->GetGPUSceneQualificationDiagnostics()
            : GPUSceneCullingQualificationDiagnostics{};
    diagnostics.gpuDrivenCullingStats.gpuSceneOpaqueQualification =
        m_gpuDrivenFrameOwner->m_opaqueGPUCulling
            ? m_gpuDrivenFrameOwner->m_opaqueGPUCulling->GetGPUSceneQualificationDiagnostics()
            : GPUSceneCullingQualificationDiagnostics{};
    diagnostics.gpuDrivenCullingStats.directOpaqueRasterReadbackQualification =
        m_directOpaqueRasterReadbackQualification.GetDiagnostics();
    const RasterFrameInput rasterInput{
        .identity = m_activeRenderPassIdentity,
        .instancing = m_instancingDiagnostics,
        .results = m_activeRenderPassResults.get(),
        .depthCulling = m_gpuDrivenFrameOwner->m_depthGPUCulling.get(),
        .opaqueCulling = m_gpuDrivenFrameOwner->m_opaqueGPUCulling.get(),
        .velocityTarget = m_viewData.velocityTarget,
        .rendered = rendered,
        .submissionQualified = m_submissionQualifiedFrameDiagnostics,
        .deferredDirectInstancing = m_viewData.deferredDirectInstancing};
    auto raster = RasterFrameDiagnostics::Project(
        rasterInput, std::move(diagnostics.gpuDrivenCullingStats));
    diagnostics.gpuDrivenCullingStats = std::move(raster.culling);
    diagnostics.instancing = raster.instancing;
    diagnostics.vegetationVelocityDraws = raster.vegetationVelocityDraws;
    diagnostics.hzbRequested =
        m_preparedSceneDraws->visibility.diagnostics.occlusionRequested ||
        diagnostics.gpuDrivenCullingStats.occlusionRequestedButUnavailable;
    diagnostics.hzbSupported = false;
    diagnostics.hzbEnabled = false;
    diagnostics.hzbReason = diagnostics.hzbRequested
        ? "hierarchical depth buffer occlusion culling is not implemented"
        : "";
    diagnostics.policy = RenderPolicyFrameSummary::Capture(m_renderPolicyDiagnostics);
    diagnostics.rayTracingSceneStats = m_rayTracingFrameOwner->GetStats();
    diagnostics.diffuseGIRequested = m_diffuseGIEnabled;
    if (m_defaultRenderComposition && m_defaultRenderComposition->GetDiffuseGI())
    {
        m_defaultRenderComposition->GetDiffuseGI()->Poll();
        diagnostics.diffuseGI = m_defaultRenderComposition->GetDiffuseGI()->GetCompletedStats();
        ReadDiffuseGIHistory(diagnostics.diffuseGI, *m_defaultRenderComposition->GetDiffuseGIHistory(),
                             diagnostics.presentedExecutionReceipt,
                             m_renderScene.GetSettings().rayTracing.enableSplitPointLightGIHistory);
        MatchDiffuseGIPresentation(diagnostics, m_renderScene);
    }

    diagnostics.requestedPostProcessEffectCount = m_postProcessStats.stackStats.requestedEffectCount;
    diagnostics.enabledPostProcessEffectCount = m_postProcessStats.stackStats.enabledEffectCount;
    diagnostics.unsupportedPostProcessSkippedCount = m_postProcessStats.stackStats.unsupportedSkippedCount;
    diagnostics.scheduledPostProcessEffectCount = m_postProcessStats.stackStats.scheduledEffectCount;
    diagnostics.postProcessGraphPassCount = m_postProcessStats.stackStats.graphPassCount;
    diagnostics.requestedVisualQualityPreset = m_postProcessStats.stackStats.requestedQualityPreset;
    diagnostics.appliedVisualQualityPreset = m_postProcessStats.stackStats.appliedQualityPreset;
    diagnostics.hdrSceneColorEnabled = m_postProcessStats.hdrSceneColorEnabled;
    diagnostics.toneMappingOutputColorSpace = m_postProcessStats.toneMappingOutputColorSpace;
    diagnostics.postProcessFinalOutputFormat = m_postProcessStats.stackStats.finalOutputFormat;
    diagnostics.hdrFallbackReason = m_postProcessStats.hdrFallbackReason;
    diagnostics.postProcessToneMappingBoundaryValid = m_postProcessStats.stackStats.toneMappingBoundaryValid;
    diagnostics.postProcessFallbackCopyApplied = m_postProcessStats.stackStats.fallbackCopyApplied;
    diagnostics.postProcessFallbackCopyPassCount = m_postProcessStats.stackStats.fallbackCopyPassCount;
    diagnostics.postProcessFallbackCopyReason = m_postProcessStats.stackStats.fallbackCopyReason;
    diagnostics.postProcessDepthInputAvailable = m_postProcessStats.frameInputDepthAvailable;
    diagnostics.postProcessVelocityInputAvailable = m_postProcessStats.frameInputVelocityAvailable;
    diagnostics.postProcessTemporalHistoryAvailable = m_postProcessStats.frameInputTemporalHistoryAvailable;
    diagnostics.postProcessToneMappingBoundaryWarning = m_postProcessStats.stackStats.toneMappingBoundaryWarning;
    diagnostics.postProcessEffectPlans = m_postProcessStats.stackStats.effectPlans;

    diagnostics.externalTargetRequested = m_externalRenderTargetStats.requested;
    diagnostics.externalTargetActive = m_externalRenderTargetStats.active;
    diagnostics.externalColorImported = m_externalRenderTargetStats.importedColor;
    diagnostics.externalDepthImported = m_externalRenderTargetStats.importedDepth;
    diagnostics.externalTargetFallbackReason = m_externalRenderTargetStats.fallbackReason;

    if (graphCompiled && (recordedGraph || m_renderGraph))
    {
        const RenderGraph::CompileStats& stats = recordedGraph
            ? m_toolDiagnosticsSnapshot.renderGraph.compileStats
            : m_renderGraph->GetCompileStats();
        diagnostics.graphCompileValid = stats.compileValid;
        diagnostics.renderGraphTotalPasses = stats.totalPasses;
        diagnostics.renderGraphCulledPasses = stats.culledPasses;
        diagnostics.renderGraphBarrierCount = stats.barrierCount;
        diagnostics.renderGraphTextureBarrierCount = stats.textureBarrierCount;
        diagnostics.renderGraphBufferBarrierCount = stats.bufferBarrierCount;
        diagnostics.renderGraphValidationWarningCount = stats.validationWarningCount;
        diagnostics.renderGraphValidationErrorCount = stats.validationErrorCount;
        diagnostics.renderGraphMemorySavingsPercent = stats.GetMemorySavingsPercent();
        diagnostics.graphDiagnostics = recordedGraph
            ? m_frameDiagnostics.graphDiagnostics : m_renderGraph->GetCompileDiagnostics();

        if (!diagnostics.graphCompileValid && diagnostics.skippedReason.empty())
        {
            diagnostics.skippedReason = "RenderGraph compile reported validation errors";
        }
    }

    diagnostics.featureReport = BuildRenderFeatureReport(diagnostics);

    if (!diagnostics.skippedReason.empty())
    {
        diagnostics.graphExecutionSkipped = true;
    }

    m_frameDiagnostics = std::move(diagnostics);

    if (!refining)
        m_toolDiagnosticsSnapshot = {};
    m_toolDiagnosticsSnapshot.frameDiagnosticsAvailable = true;
    m_toolDiagnosticsSnapshot.frame = m_frameDiagnostics;
    const IRHIDevice* device = m_renderContext
        ? m_renderContext->GetDevice()
        : m_featureReportDeviceForTesting;
    if (device)
    {
        m_toolDiagnosticsSnapshot.rhiCapabilityReportAvailable = true;
        m_toolDiagnosticsSnapshot.rhiCapabilityReport = device->GetCapabilityReport();
    }
    else if (m_toolDiagnosticsSnapshot.rhiCapabilityReportAvailable)
    {
        m_toolDiagnosticsSnapshot.rhiCapabilityReportAvailable = false;
        m_toolDiagnosticsSnapshot.rhiCapabilityReport = {};
    }
    if (graphBuilt && m_renderGraph && !recordedGraph)
    {
        m_toolDiagnosticsSnapshot.renderGraphDiagnosticsAvailable = true;
        const ScopedRenderSetupMeasurement measure("Diagnostics.GraphSnapshot");
        m_toolDiagnosticsSnapshot.renderGraph = m_renderGraph->GetDiagnostics();
    }
}

void SceneRenderer::RefreshSubmissionQualifiedFrameDiagnostics()
{
    const auto& frame = m_frameDiagnostics;
    RefreshFrameDiagnostics(frame.renderAttempted,
                            frame.rendered,
                            frame.graphBuilt,
                            frame.graphCompiled,
                            frame.skippedReason.c_str(),
                            DiagnosticsUpdate::Submission);
}

void SceneRenderer::UpdateLiveMutationEvidence()
{
    // The watermark remains the last completed presentation while a newer
    // frame is only recorded or submitted. Sample each persistent owner once
    // here, even if a pass had no instance batches in the presented frame.
    DirectRasterMutationSnapshot direct;
    if (m_submissionQualifiedFrameDiagnostics && m_frameDiagnostics.rendered &&
        m_activeRenderPassResults && m_activeRenderPassIdentity.IsValid() &&
        m_activeRenderPassResults->identity == m_activeRenderPassIdentity &&
        m_activeRenderPassIdentity.frameSequence == m_renderScene.GetLastRenderedFrameSequence())
    {
        const auto sample = [](const auto* pass)
        {
            return pass ? pass->GetDirectMutationSnapshot() : DirectRasterMutationSnapshot{};
        };
        direct = RasterFrameDiagnostics::CombineOwners({
            sample(FindCompositionPass<DepthPrepass>()),
            sample(FindCompositionPass<OpaquePass>()),
            sample(FindCompositionPass<ShadowPass>())});
    }
    m_evidence->UpdateLiveMutationEvidence(
        m_renderScene, m_gpuSceneUpdate.get(), m_gpuSceneUploader.get(),
        m_gpuDrivenFrameOwner->m_depthGPUCulling.get(),
        m_gpuDrivenFrameOwner->m_opaqueGPUCulling.get(),
        direct);
}

void SceneRenderer::FreezeMutationEvidenceForPresentedFrame(bool sceneQualified)
{
    UpdateLiveMutationEvidence();
    m_evidence->FreezeMutationEvidenceForPresentedFrame(
        m_renderScene, m_frameDiagnostics, m_toolDiagnosticsSnapshot, sceneQualified);
}

void SceneRenderer::FreezePresentedMaterialBindingsForPresentedFrame()
{
    m_evidence->FreezePresentedMaterialBindingsForPresentedFrame(
        m_renderScene.GetLastRenderedFrameSequence(),
        m_submissionQualifiedFrameDiagnostics, m_activeRenderPassResults.get(),
        m_activeRenderPassIdentity, m_frameDiagnostics, m_toolDiagnosticsSnapshot);
}

void SceneRenderer::PrepareFrameApplyResources(
    RenderResourceRegistry& registry)
{
    FrameInstanceBatchCache::PriorDirect prior;
    if (m_renderPolicyDiagnostics.planAvailable &&
        m_renderPolicyDiagnostics.selectedPlan.viewPolicy.requestedMode == RenderGPUDrivenMode::ForceDisabled &&
        m_renderPolicyDiagnostics.selectedPlan.viewPolicy.selectedTier == GPUDrivenTier::Direct)
    {
        prior.draws = m_preparedSceneDraws;
        prior.plan = std::move(m_renderPolicyDiagnostics.selectedPlan);
    }
    // A rejected apply must not expose visibility or preparation telemetry
    // from the previously accepted frame as if it belonged to this attempt.
    ClearPreparedDrawState();
    InvalidateRenderFramePlan();
    m_instanceBatchCache->m_priorDirect = std::move(prior);
    m_renderResourceRegistry = &registry;
    if (FindCompositionPass<DepthPrepass>())
    {
        FindCompositionPass<DepthPrepass>()->SetResourceRegistry(&registry);
    }
    if (FindCompositionPass<ShadowPass>())
    {
        FindCompositionPass<ShadowPass>()->SetResourceRegistry(&registry);
    }
    if (FindCompositionPass<ObjectVelocityPass>())
    {
        FindCompositionPass<ObjectVelocityPass>()->SetResourceRegistry(&registry);
    }
    if (FindCompositionPass<OpaquePass>())
    {
        FindCompositionPass<OpaquePass>()->SetResourceRegistry(&registry);
    }
    if (FindCompositionPass<TransparentPass>())
    {
        FindCompositionPass<TransparentPass>()->SetResourceRegistry(&registry);
    }
    if (FindCompositionPass<ParticleFeaturePass>())
    {
        FindCompositionPass<ParticleFeaturePass>()->SetResourceRegistry(&registry);
    }
    if (FindCompositionPass<SkyboxPass>())
    {
        FindCompositionPass<SkyboxPass>()->SetResourceRegistry(&registry);
    }
    if (FindCompositionPass<RayTracedShadowPass>())
    {
        FindCompositionPass<RayTracedShadowPass>()->SetResourceRegistry(&registry);
    }
    if (FindCompositionPass<RayTracedReflectionPass>())
    {
        FindCompositionPass<RayTracedReflectionPass>()->SetResourceRegistry(&registry);
    }
}

RenderFrameApplyResult SceneRenderer::ApplyFrameV5(
    const RenderFramePacketV5& frame,
    const RenderSceneDatabase& scene,
    RenderResourceRegistry& registry)
{
    PrepareFrameApplyResources(registry);
    // A changed revision or a pending motion settle cannot reuse the static
    // draw projection. Drop our own cached table reference before mutating it.
    // In-flight graph snapshots and external readers still cause a COW detach.
    if (!m_renderScene.CanReuseFrozenObjects(scene))
    {
        m_preparedSceneDraws = m_sceneDrawPreparation->Clear();
    }
    const std::optional<RenderEnvironmentSnapshot> environment =
        scene.GetEnvironment();
    const bool environmentIBLRequested = environment.has_value() &&
        (environment->irradianceTexture.IsValid() ||
         environment->prefilteredTexture.IsValid() ||
         environment->brdfLutTexture.IsValid());
    RenderFrameApplyResult result =
        m_renderScene.ApplyFrameV5(frame, scene, registry);
    if (result.IsApplied())
    {
        // RenderScene intentionally clears incomplete handles before they can
        // reach RHI binding. Preserve the accepted scene's request separately
        // so diagnostics can still distinguish it from no IBL request.
        m_environmentIBLRequested = environmentIBLRequested;
        m_reflectionFrameOwner->CaptureProbeSnapshots(scene);
    }
    return FinalizeFrameApply(frame, std::move(result), registry);
}

RenderFrameApplyResult SceneRenderer::FinalizeFrameApply(
    const RenderFramePacketV5& frame,
    RenderFrameApplyResult result,
    RenderResourceRegistry& registry)
{
    if (!result.IsApplied())
    {
        m_instanceBatchCache->Clear();
        return result;
    }

    EvaluateAcceptedFrameHistory(frame, result);

    // RenderScene is authoritative. A failed GPUScene publication records
    // diagnostics and leaves the previously committed resident generation intact.
    if (m_gpuSceneUpdate)
    {
        try
        {
            const uint64 previousCommittedVersion =
                m_gpuSceneUpdate->GetStats().committedVersion;
            bool publicationAttempted = false;
            GPUScenePublicationStats publication;
            if (m_forceFullGPUScenePublication ||
                m_renderScene.IsFullGPUSceneMutation())
            {
                publication = m_gpuSceneUpdate->Publish(
                    m_renderScene, registry);
                publicationAttempted = true;
            }
            else if (!m_renderScene.GetGPUSceneChangedObjectIds().empty() ||
                     !m_renderScene.GetGPUSceneRemovedObjectIds().empty())
            {
                publication = m_gpuSceneUpdate->PublishIncremental(
                    m_renderScene,
                    m_renderScene.GetGPUSceneChangedObjectIds(),
                    m_renderScene.GetGPUSceneRemovedObjectIds(),
                    registry);
                publicationAttempted = true;
            }
            else if (m_gpuSceneUpdate->GetStats().committedSourceSequence !=
                     m_renderScene.GetAcceptedHeader().sequence)
            {
                // Persistent scene content is unchanged, but execution policy
                // still needs an exact accepted-frame identity. The empty
                // incremental transaction advances only that identity: the
                // database version and GPU upload ranges remain unchanged.
                publication = m_gpuSceneUpdate->PublishIncremental(
                    m_renderScene, {}, {}, registry);
                publicationAttempted = true;
            }
            if (publicationAttempted)
            {
                if (publication.committedVersion != previousCommittedVersion)
                    SynchronizeGPUSceneUploader();
                m_forceFullGPUScenePublication =
                    publication.failureReason ==
                        GPUScenePublicationFailureReason::AllocationFailed ||
                    publication.failureReason ==
                        GPUScenePublicationFailureReason::DatabaseCommitFailed ||
                    publication.failureReason ==
                        GPUScenePublicationFailureReason::UnexpectedFailure;
            }
            m_lastGPUSceneResourceContentRevision =
                registry.GetContentRevision();
        }
        catch (const std::bad_alloc&)
        {
            m_forceFullGPUScenePublication = true;
            m_gpuSceneUpdate->RecordFailure(
                m_renderScene.GetAcceptedHeader().sequence,
                GPUScenePublicationFailureReason::AllocationFailed);
        }
        catch (...)
        {
            m_forceFullGPUScenePublication = true;
            m_gpuSceneUpdate->RecordUnexpectedFailure(
                m_renderScene.GetAcceptedHeader().sequence);
        }
    }

    const bool previousViewValid =
        m_renderScene.GetLastRenderedFrameSequence() != 0;
    const Mat4& previousViewProjection = previousViewValid
                                             ? m_renderScene.GetLastRenderedView()
                                                   .viewProjectionMatrix
                                             : m_renderScene.GetView()
                                                   .viewProjectionMatrix;
    m_viewData.SetupFromSnapshot(m_renderScene.GetView(),
                                 previousViewProjection,
                                 previousViewValid,
                                 result.temporalHistoryReset);
    // Keep shader-facing frame constants and post-process qualification
    // identities bound to the accepted packet, not to a process-local render
    // loop counter.  This is also the exact sequence carried by the temporal
    // history candidate used at submission and Present.
    m_viewData.frameNumber = m_renderScene.GetAcceptedHeader().sequence;

    const RenderFrameSettings& frameSettings = m_renderScene.GetSettings();
    m_viewData.froxelFarDepthMeters = frameSettings.volumetricLighting.enabled
        ? std::max(frameSettings.volumetricLighting.maxDistanceMeters,
                   std::max(m_viewData.nearPlane, 0.001f) + 0.001f)
        : 0.0f;
    const RenderAntiAliasingMode requestedAntiAliasingMode =
        frameSettings.postProcess.antiAliasingMode;
    const bool temporalAntiAliasingRequested =
        frameSettings.postProcess.enabled &&
        requestedAntiAliasingMode == RenderAntiAliasingMode::TAA;
    const RenderOutputExtent temporalExtent{
        m_viewData.viewportWidth, m_viewData.viewportHeight};
    const bool presentedStateMatchesView =
        m_presentedTemporalPresentationState && m_viewHistoryCoordinator &&
        m_viewHistoryCoordinator->GetLastPresentedIdentity() ==
            m_presentedTemporalPresentationState->historyIdentity;
    const bool previousTemporalStateReusable =
        temporalAntiAliasingRequested && !result.temporalHistoryReset &&
        m_activeViewHistoryAvailability.has_value() &&
        m_activeViewHistoryAvailability->available &&
        presentedStateMatchesView &&
        IsValidRenderTemporalJitter(
            m_presentedTemporalPresentationState->jitter);
    // The temporal sampling sequence belongs to presentation-qualified view
    // history, not to accepted scene-packet ordinals.  A packet that never
    // presents cannot advance the presentation-owned phase, while a reset
    // starts at phase zero regardless of how many startup packets preceded it.
    const uint32 currentTemporalPhase = previousTemporalStateReusable
        ? (m_presentedTemporalPresentationState->jitter.phaseIndex + 1U) %
              RVX_RENDER_TEMPORAL_JITTER_PHASE_COUNT
        : 0U;
    const RenderTemporalJitter currentTemporalJitter =
        temporalAntiAliasingRequested
            ? MakeRenderTemporalJitterForPhase(currentTemporalPhase,
                                               temporalExtent)
            : RenderTemporalJitter{};
    const RenderTemporalJitter previousTemporalJitter =
        previousTemporalStateReusable
            ? m_presentedTemporalPresentationState->jitter
            : RenderTemporalJitter{};
    const Mat4 previousJitteredViewProjection =
        previousTemporalStateReusable
            ? m_presentedTemporalPresentationState->jitteredViewProjection
            : m_viewData.previousViewProjectionMatrix;
    m_viewData.SetTemporalJitter(
        currentTemporalJitter,
        previousTemporalJitter,
        previousJitteredViewProjection,
        previousTemporalStateReusable);
    if (m_activeViewHistoryCandidate.has_value())
    {
        m_pendingTemporalPresentationState = PendingTemporalPresentationState{
            *m_activeViewHistoryCandidate,
            currentTemporalJitter,
            m_viewData.jitteredViewProjectionMatrix};
    }

    m_viewData.instancingMode = frameSettings.instancingMode;
    m_viewData.deferredDirectInstancing = frameSettings.deferredDirectInstancing;
    m_viewData.directionalShadowLightAngularRadius = frameSettings.shadows.softContactHardening
        ? frameSettings.shadows.lightAngularRadiusRadians : 0.0f;
    m_viewData.specularAntialiasing = frameSettings.shadows.specularAntialiasing;
    // PrepareFrameApplyResources already invalidated this frame's state.
    // The public setter also discards the previous Direct partition. Only
    // invoke that extra invalidation when the requested policy changes.
    if (m_gpuDrivenCullingMode != frameSettings.gpuCulling.mode)
        SetGPUDrivenCullingMode(frameSettings.gpuCulling.mode);
    const RenderAmbientOcclusionSettings resolvedAmbientOcclusion =
        ResolveAmbientOcclusionSettings(frameSettings);
    m_postProcessSettings.enableBloom =
        frameSettings.postProcess.enabled &&
        frameSettings.postProcess.enableBloom;
    if (FindCompositionPass<DepthPrepass>() != nullptr)
    {
        FindCompositionPass<DepthPrepass>()->SetEnabled(
            resolvedAmbientOcclusion.enabled &&
            frameSettings.pipelineRequest.recipe ==
                RenderPipelineRecipe::ForwardStandard);
    }
    m_postProcessSettings.enableSSR =
        frameSettings.postProcess.enabled &&
        frameSettings.postProcess.enableSSR;
    m_postProcessSettings.antiAliasingMode =
        frameSettings.postProcess.enabled
            ? requestedAntiAliasingMode
            : RenderAntiAliasingMode::None;
    m_postProcessSettings.enableVelocityOutput =
        frameSettings.postProcess.enabled &&
        (frameSettings.postProcess.enableVelocityOutput ||
         requestedAntiAliasingMode == RenderAntiAliasingMode::TAA ||
         resolvedAmbientOcclusion.enabled);
    m_postProcessSettings.enableColorGrading =
        frameSettings.postProcess.enabled &&
        frameSettings.postProcess.enableColorGrading;
    m_postProcessSettings.enableToonOutline =
        frameSettings.postProcess.enabled &&
        frameSettings.postProcess.enableToonOutline;
    m_postProcessSettings.toonOutlineDepthThreshold =
        frameSettings.postProcess.toonOutlineDepthThreshold;
    m_postProcessSettings.toonOutlineNormalThreshold =
        frameSettings.postProcess.toonOutlineNormalThreshold;
    m_postProcessSettings.enableRayTracedReflectionDenoise =
        frameSettings.postProcess.enableRayTracedReflectionDenoise;
    m_postProcessSettings.toneMappingOperator =
        static_cast<ToneMappingOperator>(
            frameSettings.postProcess.toneMappingOperator);
    m_postProcessSettings.exposureSettings =
        frameSettings.postProcess.exposureSettings;
    m_postProcessSettings.gamma = frameSettings.postProcess.gamma;
    m_postProcessSettings.displayResponse = frameSettings.postProcess.displayResponse;
    m_postProcessSettings.captureDisplayInput = frameSettings.postProcess.captureDisplayInput;
    m_postProcessSettings.bloomThreshold =
        frameSettings.postProcess.bloomThreshold;
    m_postProcessSettings.bloomIntensity =
        frameSettings.postProcess.bloomIntensity;
    m_postProcessSettings.bloomRadius =
        frameSettings.postProcess.bloomRadius;
    m_postProcessSettings.contrast =
        frameSettings.postProcess.colorGradingContrast;
    m_postProcessSettings.saturation =
        frameSettings.postProcess.colorGradingSaturation;
    m_postProcessSettings.brightness =
        frameSettings.postProcess.colorGradingBrightness;
    m_postProcessSettings.enableRayTracedReflections =
        frameSettings.rayTracing.enabled &&
        frameSettings.rayTracing.enableReflections;
    m_diffuseGIEnabled = frameSettings.rayTracing.enabled && frameSettings.rayTracing.enableDiffuseGI;
    if (!frameSettings.rayTracing.enableSceneGI && m_defaultRenderComposition &&
        m_defaultRenderComposition->GetDiffuseGI())
        m_defaultRenderComposition->GetDiffuseGI()->ReleaseSceneTables();
    m_litReflectionsEnabled = m_diffuseGIEnabled && frameSettings.rayTracing.enableLitReflections;
    m_diffuseGISamplesPerPixel = frameSettings.rayTracing.maxRaysPerPixel;
    m_diffuseGIDiagnosticView = frameSettings.rayTracing.diffuseGIDiagnosticView;
    ApplyPostProcessSettings(m_postProcessSettings);

    m_shadowPassConfig.shadowMapSize =
        frameSettings.shadows.atlasResolution;
    m_shadowPassConfig.numCascades = frameSettings.shadows.cascadeCount;
    m_shadowPassConfig.maxDistance = frameSettings.shadows.maxDistance;
    m_shadowPassConfig.cascadeSplitLambda =
        frameSettings.shadows.cascadeSplitLambda;
    m_shadowPassConfig.filterRadiusTexels =
        frameSettings.shadows.filterRadiusTexels;
    m_shadowPassConfig.shadowBias = frameSettings.shadows.shadowBias;
    m_shadowPassConfig.normalBias = frameSettings.shadows.normalBias;
    m_shadowPassConfig.cascadeBlendRatio =
        frameSettings.shadows.cascadeBlendRatio;
    ApplyShadowPassConfig(m_shadowPassConfig);
    if (FindCompositionPass<ShadowPass>())
    {
        FindCompositionPass<ShadowPass>()->SetEnabled(frameSettings.shadows.enabled);
    }
    if (FindCompositionPass<RayTracedShadowPass>())
    {
        FindCompositionPass<RayTracedShadowPass>()->SetEnabled(
            frameSettings.rayTracing.enabled &&
            frameSettings.rayTracing.enableShadows);
    }

    GPUCullingConfig gpuCullingConfig = GetGPUDrivenCullingConfig();
    gpuCullingConfig.maxInstances = frameSettings.gpuCulling.maxVisibleObjects;
    gpuCullingConfig.enableOcclusionCulling =
        frameSettings.gpuCulling.enableOcclusionCulling;
    gpuCullingConfig.enableDistanceCulling =
        frameSettings.gpuCulling.enableDistanceCulling;
    gpuCullingConfig.maxDrawDistance =
        frameSettings.gpuCulling.maxDrawDistance;
    // The accepted-frame entry already invalidated all published plan state.
    // Refresh both cullers, including requested flags they may normalize, while
    // preserving the private partition candidate for full policy revalidation.
    ApplyCullingSettings(m_gpuDrivenFrameOwner->m_depthGPUCulling.get(),
                         m_gpuDrivenFrameOwner->m_opaqueGPUCulling.get(), gpuCullingConfig);

    SceneRayTracingBudgetSettings rayTracingBudget =
        GetRayTracingBudgetSettings();
    rayTracingBudget.enabled = frameSettings.rayTracing.budgetEnabled;
    rayTracingBudget.maxRayCount = frameSettings.rayTracing.maxRayCount;
    rayTracingBudget.maxDenoiseTapCount =
        frameSettings.rayTracing.maxDenoiseTapCount;
    rayTracingBudget.maxTrackedResourceBytes =
        frameSettings.rayTracing.maxTrackedResourceBytes;
    rayTracingBudget.maxMeasuredGpuMs =
        frameSettings.rayTracing.maxMeasuredGpuMs;
    rayTracingBudget.maxShadowMeasuredGpuMs =
        frameSettings.rayTracing.maxShadowMeasuredGpuMs;
    rayTracingBudget.maxReflectionMeasuredGpuMs =
        frameSettings.rayTracing.maxReflectionMeasuredGpuMs;
    rayTracingBudget.gpuTimingAdjustmentFrameCount =
        frameSettings.rayTracing.gpuTimingAdjustmentFrameCount;
    ApplyRayTracingBudgetSettings(rayTracingBudget);

    m_featureSnapshot = std::make_shared<const RenderFeatureSnapshot>(
        m_renderScene.GetFeatures());
    const RenderFeatureSnapshotMetadata featureMetadata =
        m_featureSnapshot->GetMetadata();
    m_viewData.currentVegetationWind = Vec4(0.0f);
    m_viewData.previousVegetationWind = Vec4(0.0f);
    m_viewData.natureAttributeFlags = 0;
    if (featureMetadata.complete && m_featureSnapshot->landscape.size() == 1 &&
        m_featureSnapshot->landscape.front().ValidateChannel() == RenderFeatureChannelValidationCode::Valid &&
        m_featureSnapshot->landscape.front().IsStructurallyValid())
    {
        m_viewData.natureAttributeFlags |= ViewData::RVX_LANDSCAPE_ATTRIBUTES;
    }
    // The first Nature implementation is one wind field over a Direct scene.
    if (featureMetadata.complete && m_featureSnapshot->vegetation.size() == 1 &&
        frameSettings.gpuCulling.mode == RenderGPUDrivenMode::ForceDisabled &&
        frameSettings.instancingMode == RenderInstancingMode::Disabled)
    {
        const VegetationRenderSnapshotItem& vegetation = m_featureSnapshot->vegetation.front();
        const double time = m_renderScene.GetViewFamily().effectTime.simulationSeconds;
        if (vegetation.ValidateChannel() == RenderFeatureChannelValidationCode::Valid &&
            vegetation.IsStructurallyValid() && vegetation.density > 0.0f &&
            std::isfinite(time))
        {
            m_viewData.natureAttributeFlags |= ViewData::RVX_FOLIAGE_ATTRIBUTES;
            const double magnitude = std::hypot(
                static_cast<double>(vegetation.wind.x), static_cast<double>(vegetation.wind.z));
            if (magnitude > 0.0)
            {
                const double displacementScale =
                    RVX_NATURE_MAX_WIND_OFFSET_METERS / std::max(1.0, magnitude);
                constexpr double RVX_WIND_ANGULAR_FREQUENCY = 1.8;
                constexpr double RVX_WIND_PERIOD = 6.283185307179586 / RVX_WIND_ANGULAR_FREQUENCY;
                const float phase = static_cast<float>(
                    std::fmod(time, RVX_WIND_PERIOD) * RVX_WIND_ANGULAR_FREQUENCY);
                m_viewData.currentVegetationWind = Vec4(
                    static_cast<float>(vegetation.wind.x * displacementScale),
                    static_cast<float>(vegetation.wind.z * displacementScale), phase, 1.0f);
            }
        }
    }
    const bool previousWindAvailable = !result.temporalHistoryReset &&
        m_activeViewHistoryAvailability.has_value() &&
        m_activeViewHistoryAvailability->available &&
        presentedStateMatchesView;
    m_viewData.previousVegetationWind = previousWindAvailable
        ? m_presentedTemporalPresentationState->vegetationWind
        : m_viewData.currentVegetationWind;
    if (m_pendingTemporalPresentationState)
    {
        m_pendingTemporalPresentationState->vegetationWind = m_viewData.currentVegetationWind;
    }
    m_featureExtractionStats = {};
    m_featureExtractionStats.attempted = true;
    m_featureExtractionStats.usedProviderPath = true;
    m_featureExtractionStats.requiresLegacyFallback = false;
    m_featureExtractionStats.snapshotSchemaVersion =
        featureMetadata.schemaVersion;
    m_featureExtractionStats.snapshotSequence = featureMetadata.sequence;
    m_featureExtractionStats.snapshotComplete = featureMetadata.complete;
    m_featureExtractionStats.providerCount = featureMetadata.providerCount;
    m_featureExtractionStats.skippedProviderCount =
        featureMetadata.skippedProviderCount;
    m_featureExtractionStats.particleItemCount =
        featureMetadata.particleItemCount;
    m_featureExtractionStats.waterItemCount =
        featureMetadata.waterItemCount;
    m_featureExtractionStats.terrainItemCount =
        featureMetadata.terrainItemCount;
    for (const ParticleRenderSnapshotItem& item :
         m_featureSnapshot->particles.items)
    {
        if (item.payloadStatus ==
            ParticleRenderSnapshotPayloadStatus::MetadataOnly)
        {
            ++m_featureExtractionStats.particleMetadataOnlyCount;
        }
        if (item.IsCpuPacketReady())
        {
            ++m_featureExtractionStats.particleCpuPacketReadyCount;
        }
        if (item.sortingSupported)
        {
            ++m_featureExtractionStats.particleSortingSupportedCount;
        }
    }
      if (FindCompositionPass<ParticleFeaturePass>())
      {
          FindCompositionPass<ParticleFeaturePass>()->SetSnapshot(&m_featureSnapshot->particles);
      }
      if (FindCompositionPass<WaterFeaturePass>())
      {
          FindCompositionPass<WaterFeaturePass>()->SetSnapshot(&m_featureSnapshot->water);
      }

    const RenderEnvironmentSnapshot& environment =
        m_renderScene.GetEnvironment();
    const RenderTextureResourceData* irradianceResource =
        registry.ResolveTexture(environment.irradianceTexture);
    const RenderTextureResourceData* prefilteredResource =
        registry.ResolveTexture(environment.prefilteredTexture);
    const RenderTextureResourceData* brdfLUTResource =
        registry.ResolveTexture(environment.brdfLutTexture);
    const bool textureIBLReady =
        environment.irradianceTexture.IsValid() &&
        environment.prefilteredTexture.IsValid() &&
        environment.brdfLutTexture.IsValid() &&
        irradianceResource && irradianceResource->texture &&
        prefilteredResource && prefilteredResource->texture &&
        brdfLUTResource && brdfLUTResource->texture;
    ++m_environmentIBLStats.frameCount;
    // A removal snapshot has no environment consumer. It must be able to
    // present so the previous environment's resources can actually retire.
    // A requested but incomplete environment still fails the graph checks.
    m_environmentIBLStats.localIrradianceRequested =
        m_environmentIBLRequested && m_renderScene.GetSettings().enableLocalIrradiance;
    m_environmentIBLStats.localIrradianceReady = false;
    m_environmentIBLStats.localIrradianceExecutedFrame = 0;
    m_environmentIBLStats.localIrradiancePresentedFrame = 0;
    m_environmentIBLStats.skyboxFound =
        m_renderScene.GetSky().skyTexture.IsValid();
    m_environmentIBLStats.uploadRequested = false;
    m_environmentIBLStats.prefilteredMipLevels = 1;
    m_environmentIBLStats.intensity = environment.intensity;
    UpdateEnvironmentIBLBindingDiagnostics(
        m_environmentIBLRequested,
        textureIBLReady,
        "PacketEnvironmentResourcesUnavailable");
    if (textureIBLReady)
    {
        m_environmentIBLStats.prefilteredMipLevels =
            std::max(1U, prefilteredResource->texture->GetMipLevels());
    }
    m_viewData.textureIBLEnabled =
        m_environmentIBLStats.textureIBLEnabled ? 1 : 0;
    m_viewData.textureIBLPrefilteredMipLevels =
        m_environmentIBLStats.prefilteredMipLevels;
    m_viewData.textureIBLIntensity = environment.intensity;
    m_viewData.ambientFloorIntensity =
        m_environmentIBLStats.textureIBLEnabled ? 0.0f : 0.08f;

    const auto visibilityAndDrawPlanningStart =
        std::chrono::steady_clock::now();
    BuildMaterialDrawLists();
    m_pendingVisibilityAndDrawPlanningNanoseconds =
        static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() -
            visibilityAndDrawPlanningStart)
                                .count());
    return result;
}

RenderFrameExecutionResult SceneRenderer::RenderAcceptedFrame()
{
    RenderFrameExecutionResult result;
    if (!m_renderScene.HasAcceptedFrame())
    {
        return result;
    }
    if (m_gpuSceneUpdate && m_renderResourceRegistry &&
        m_renderResourceRegistry->GetContentRevision() !=
            m_lastGPUSceneResourceContentRevision)
    {
        // Exact-generation revalidation prevents an evicted/reloaded resource
        // from ever making an old accepted resident row appear current.
        try
        {
            static_cast<void>(
                m_gpuSceneUpdate->Revalidate(*m_renderResourceRegistry));
            m_lastGPUSceneResourceContentRevision =
                m_renderResourceRegistry->GetContentRevision();
        }
        catch (const std::bad_alloc&)
        {
            m_gpuSceneUpdate->RecordFailure(
                m_renderScene.GetAcceptedHeader().sequence,
                GPUScenePublicationFailureReason::AllocationFailed);
        }
        catch (...)
        {
            m_gpuSceneUpdate->RecordUnexpectedFailure(
                m_renderScene.GetAcceptedHeader().sequence);
        }
    }
    ReclaimGPUSceneRetiredRows();
    RVX_ASSERT_MSG(!m_submissionBatch,
                   "Previous frame submission ownership was not resolved");
    m_submissionBatch = std::make_unique<RenderSubmissionResourceBatch>();
    m_submissionQualifiedFrameDiagnostics = false;
    ClearRecordingSubmissionBoundary();
    m_currentCpuFrameTiming = {};
    m_currentCpuFrameTiming.visibilityAndDrawPlanning =
        m_pendingVisibilityAndDrawPlanningNanoseconds;
    result.frameSequence = m_renderScene.GetAcceptedHeader().sequence;
    result.referencedResources = m_renderScene.GetReferencedResources();
    if (FindPostProcessEffect<ToneMappingPass>())
    {
        const RenderFrameHeaderV5& header = m_renderScene.GetAcceptedHeader();
        const auto& request = m_renderScene.GetCaptureRequest();
        const bool recordDisplay = m_renderScene.GetSettings().postProcess.captureDisplayInput &&
            request.kind == RenderFrameCaptureKind::Color && !request.pixelProbeEnabled;
        FindPostProcessEffect<ToneMappingPass>()->SetDisplayRequest(
            header.sequence, recordDisplay ? request.requestId : 0);
        FindPostProcessEffect<ToneMappingPass>()->SetPixelProbeRequest(
            m_renderScene.GetCaptureRequest(),
            header.sequence,
            header.requiredSceneRevision,
            m_renderContext ? m_renderContext->GetSurface().generation : 0);
    }
    Render();
    if (HasSubmissionFailure())
    {
        RVX_RENDER_ERROR(
            "SceneRenderer: rejected recorded frame {} (rendered={}, graphCompileValid={}, executionStatus={}, gpuDrivenFailureStage={})",
            result.frameSequence,
            m_frameDiagnostics.rendered,
            m_frameDiagnostics.graphCompileValid,
            GetRenderExecutionStatusName(
                m_renderPolicyDiagnostics.executionReport.status),
            GetGPUDrivenFrameFailureStageName(
                m_gpuDrivenFrameOwner->m_gpuDrivenFrameFailureStage));
        if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasFeatureRegistry() &&
            !m_pendingRenderExecutionReceipt.has_value())
        {
            const RenderExecutionReceipt& attempted =
                m_lastAttemptedRenderExecutionReceipt;
            RVX_RENDER_ERROR(
                "SceneRenderer: execution receipt rejected (available={}, graphComposed={}, executionSucceeded={}, structurallyValid={}, diagnostic={})",
                attempted.available,
                attempted.graphComposed,
                attempted.executionSucceeded,
                attempted.IsStructurallyValid(),
                attempted.diagnostic.empty() ? "none" : attempted.diagnostic);
        }
        for (const RenderPassExecutionReport& pass :
             m_renderPolicyDiagnostics.executionReport.passes)
        {
            if (pass.status != RenderExecutionStatus::Failed)
            {
                continue;
            }
            RVX_RENDER_ERROR(
                "SceneRenderer: failed pass={} reason={} gpuLane={} directLane={} skippedPackets={}",
                GetRenderPassKindName(pass.pass),
                GetRenderPolicyReasonName(pass.reason),
                GetRenderExecutionStatusName(pass.gpuDrivenLane.status),
                GetRenderExecutionStatusName(pass.directLane.status),
                pass.skippedPacketCount);
        }
        result.code = RenderFrameExecutionCode::SubmissionFailed;
        return result;
    }
    if (!m_gpuDrivenFrameOwner->RetainSubmissionResources(*m_submissionBatch))
    {
        result.code = RenderFrameExecutionCode::SubmissionFailed;
        return result;
    }
    RenderSubmissionTracker* const tracker = m_renderContext
        ? RenderContextInternalAccess::GetSubmissionTracker(*m_renderContext)
        : nullptr;
    if (tracker == nullptr)
    {
        result.code = RenderFrameExecutionCode::SubmissionFailed;
        return result;
    }
    // Capture after graph realization and every submission-owned resource has
    // been retained.  The next accepted token must advance this exact floor.
    m_recordingGraphicsSubmissionBaseline =
        tracker->GetLastSubmittedValue(GPUQueueDomain::Graphics);
    m_recordingSubmissionTracker = tracker;
    m_hasRecordingSubmissionBoundary = true;
    result.code = RenderFrameExecutionCode::Rendered;
    return result;
}

bool SceneRenderer::CompleteVirtualGeometryCapture(RenderFrameCaptureResult& result)
{
    auto* pass = FindCompositionPass<OpaquePass>();
    return !pass || pass->CompleteVirtualGeometryCapture(result);
}

bool SceneRenderer::CompleteDisplayCapture(RenderFrameCaptureResult& result)
{
    auto* pass = FindPostProcessEffect<ToneMappingPass>();
    if (!m_renderScene.GetSettings().postProcess.captureDisplayInput)
        return true;
    return pass && !result.pixelProbe.requestId && pass->CompleteDisplayRequest(result) &&
        result.displayInput != nullptr;
}

bool SceneRenderer::CompleteToneMappingPixelProbe(
    uint64 requestId,
    uint64 frameSequence,
    RenderFramePixelProbeResult& outResult)
{
    const bool completed =
        FindPostProcessEffect<ToneMappingPass>() != nullptr &&
        FindPostProcessEffect<ToneMappingPass>()->CompletePixelProbe(
            requestId, frameSequence, outResult);
    return completed;
}

bool SceneRenderer::ArmGPUSceneCullingQualificationCapture()
{
    bool armed = false;
    if (m_gpuDrivenFrameOwner->m_depthGPUCulling)
    {
        armed = m_gpuDrivenFrameOwner->m_depthGPUCulling->ArmGPUSceneQualificationCapture() || armed;
    }
    if (m_gpuDrivenFrameOwner->m_opaqueGPUCulling)
    {
        armed = m_gpuDrivenFrameOwner->m_opaqueGPUCulling->ArmGPUSceneQualificationCapture() || armed;
    }
    return armed;
}

bool SceneRenderer::ArmDirectOpaqueRasterReadbackQualificationCapture()
{
    return m_directOpaqueRasterReadbackQualification.Arm();
}

bool SceneRenderer::ArmQualificationCaptureBundle()
{
    return m_qualificationCaptureBridge.Arm();
}

bool SceneRenderer::ArmRenderQualityPerformanceSession()
{
    RenderQualityPerformanceHardwareIdentity hardware;
    uint64 initialCumulativeTrackedUploadBytes = 0;
    if (!BuildRenderQualityPerformanceHardwareIdentity(hardware))
    {
        m_qualityPerformanceSession.RejectAdmission(
            RenderQualityPerformanceFailure::InvalidHardwareIdentity,
            "Render could not freeze a backend capability identity for performance evidence.");
        return false;
    }
    if (!CollectRenderQualityCumulativeTrackedUploadBytes(
            initialCumulativeTrackedUploadBytes))
    {
        m_qualityPerformanceSession.RejectAdmission(
            RenderQualityPerformanceFailure::TelemetryUnavailable,
            "Render could not freeze the tracked upload baseline for performance evidence.");
        return false;
    }
    return m_qualityPerformanceSession.Arm(
        hardware, initialCumulativeTrackedUploadBytes);
}

void SceneRenderer::RejectRenderQualityPerformanceSessionAdmission(
    const char* diagnostic) noexcept
{
    m_qualityPerformanceSession.RejectAdmission(
        RenderQualityPerformanceFailure::SubmissionRejected,
        diagnostic != nullptr
            ? diagnostic
            : "RenderThreadRuntime could not admit the performance session.");
}

bool SceneRenderer::RecordRenderQualityPerformanceCpuTiming(
    const RenderFrameIdentity& frameIdentity,
    const RenderQualityPerformanceCpuTiming& timing) noexcept
{
    return m_qualityPerformanceSession.RecordCpuTiming(frameIdentity, timing);
}

bool SceneRenderer::BuildRenderQualityPerformanceHardwareIdentity(
    RenderQualityPerformanceHardwareIdentity& outIdentity) const noexcept
{
    outIdentity = {};
    const IRHIDevice* const device = m_renderContext != nullptr
        ? m_renderContext->GetDevice()
        : nullptr;
    if (device == nullptr)
        return false;

    try
    {
        const RHICapabilities& capabilities = device->GetCapabilities();
        outIdentity.backend =
            GetPerformanceQualificationBackendName(capabilities.backendType);
        const std::string report = ExportRHICapabilityReportJson(
            BuildRHICapabilityReport(capabilities));
        outIdentity.capabilityReportSha256 = Hash::FormatSHA256Digest(
            Hash::ComputeSHA256(report));
    }
    catch (...)
    {
        outIdentity = {};
        return false;
    }
    return outIdentity.IsValid();
}

bool SceneRenderer::CollectRenderQualityCumulativeTrackedUploadBytes(
    uint64& outTrackedUploadBytes) const noexcept
{
    outTrackedUploadBytes = 0;
    const RenderMutationEvidenceDiagnostics& evidence =
        m_evidence->GetCompletedMutationEvidence();
    if (!evidence.completion.available || evidence.completion.saturated)
    {
        return false;
    }

    return TryAccumulatePerformanceBytes(
               outTrackedUploadBytes, evidence.gpuSceneUpload.uploadBytes) &&
           TryAccumulatePerformanceBytes(
               outTrackedUploadBytes, evidence.gpuCulling.instanceUploadBytes) &&
           TryAccumulatePerformanceBytes(
               outTrackedUploadBytes, evidence.gpuCulling.candidateUploadBytes) &&
           TryAccumulatePerformanceBytes(
               outTrackedUploadBytes, evidence.gpuCulling.activeRowUploadBytes) &&
           TryAccumulatePerformanceBytes(
               outTrackedUploadBytes, evidence.directRaster.instanceUploadBytes) &&
           TryAccumulatePerformanceBytes(
               outTrackedUploadBytes, evidence.directRaster.indexUploadBytes);
}

bool SceneRenderer::CollectRenderQualityPerformanceTelemetry(
    const RenderFrameIdentity& frameIdentity,
    RenderQualityPerformanceFrameTelemetry& outTelemetry) const noexcept
{
    outTelemetry = {};
    if (!frameIdentity.IsValid() ||
        !m_toolDiagnosticsSnapshot.renderGraphDiagnosticsAvailable ||
        !m_toolDiagnosticsSnapshot.frameDiagnosticsAvailable ||
        m_toolDiagnosticsSnapshot.frame.attemptedExecutionReceipt.frameIdentity != frameIdentity ||
        m_transientResourcePool == nullptr ||
        m_renderResourceRegistry == nullptr ||
        !m_evidence->GetCompletedMutationEvidence().completion.available ||
        m_evidence->GetCompletedMutationEvidence().completion.completedFrameSequence !=
            frameIdentity.frameSequence)
    {
        return false;
    }

    try
    {
        const TransientResourcePool::Stats poolStats =
            m_transientResourcePool->GetStats();
        const RenderResourceRegistryStats registryStats =
            m_renderResourceRegistry->GetStats();
        const auto& graphDiagnostics = m_toolDiagnosticsSnapshot.renderGraph;
        if (registryStats.residentMeshCount >
                std::numeric_limits<uint32>::max() ||
            registryStats.residentTextureCount >
                std::numeric_limits<uint32>::max() ||
            registryStats.residentMaterialCount >
                std::numeric_limits<uint32>::max())
        {
            return false;
        }

        uint64 importedHistoryBytes = 0;
        uint64 importedPersistentBytes = 0;
        uint32 stableImportedTextureCount = 0;
        uint32 stableImportedBufferCount = 0;
        for (const RenderGraph::ResourceDiagnostic& resource :
             graphDiagnostics.resources)
        {
            if (!resource.used || !resource.imported)
                continue;
            if (resource.importedResourceClass !=
                    RGImportedResourceClass::Persistent &&
                resource.importedResourceClass !=
                    RGImportedResourceClass::History)
            {
                continue;
            }
            // A saturated diagnostic cannot be a trustworthy performance
            // footprint. Reject it at the renderer projection boundary before
            // a later policy check could mistake it for usable telemetry.
            if (resource.estimatedMemoryBytes ==
                std::numeric_limits<uint64>::max())
            {
                return false;
            }
            uint32& importedCount = resource.type ==
                    RenderGraph::DiagnosticResourceType::Texture
                ? stableImportedTextureCount
                : stableImportedBufferCount;
            if (importedCount == std::numeric_limits<uint32>::max())
                return false;
            ++importedCount;

            // Lifetime class is explicit import metadata. RHI/debug names are
            // diagnostic-only and must never decide performance accounting.
            if (resource.importedResourceClass ==
                    RGImportedResourceClass::History &&
                !TryAccumulatePerformanceBytes(
                    importedHistoryBytes, resource.estimatedMemoryBytes))
            {
                return false;
            }
            if (resource.importedResourceClass ==
                    RGImportedResourceClass::Persistent &&
                !TryAccumulatePerformanceBytes(
                    importedPersistentBytes, resource.estimatedMemoryBytes))
            {
                return false;
            }
        }

        uint64 cumulativeUploadBytes = 0;
        if (!CollectRenderQualityCumulativeTrackedUploadBytes(
                cumulativeUploadBytes))
            return false;

        // Particle and water uploads are not monotonic mutation totals. We
        // retain them separately and fold them into the exact-frame delta in
        // the session.  A stale stats record would otherwise attribute a later
        // frame's VFX upload to this presented receipt.
        const ParticleFeaturePassStats& particleStats =
            GetParticleFeaturePassStats();
        const WaterFeaturePassStats& waterStats = GetWaterFeaturePassStats();
        const auto& header = m_renderScene.GetAcceptedHeader();
        const RenderFrameIdentity accepted = m_renderScene.HasAcceptedFrame()
            ? RenderFrameIdentity{header.sequence, header.requiredSceneRevision,
                                  header.surfaceGeneration, header.configurationRevision}
            : RenderFrameIdentity{};
        if (!Detail::HasExactFeatureUploadEvidence(
                frameIdentity, accepted, m_renderScene.GetFeatures(), particleStats, waterStats))
        {
            RVX_RENDER_WARN("Performance telemetry rejected feature upload identities for frame {} "
                            "(accepted {}, particle {}, water {}, snapshot {})",
                            frameIdentity.frameSequence, accepted.frameSequence,
                            particleStats.recordFrameIdentity.frameSequence,
                            waterStats.recordFrameIdentity.frameSequence,
                            m_renderScene.GetFeatures().metadata.sequence);
            return false;
        }
        uint64 frameTrackedUploadBytes = 0;
        if (!TryAccumulatePerformanceBytes(
                frameTrackedUploadBytes, particleStats.uploadBytes) ||
            !TryAccumulatePerformanceBytes(
                frameTrackedUploadBytes, waterStats.uploadBytes))
        {
            return false;
        }

        outTelemetry.frameIdentity = frameIdentity;
        outTelemetry.trackedUploadCoverageMask =
            RVX_RENDER_QUALITY_PERFORMANCE_REQUIRED_UPLOAD_COVERAGE;
        outTelemetry.cumulativeTrackedUploadBytes = cumulativeUploadBytes;
        outTelemetry.frameTrackedUploadBytes = frameTrackedUploadBytes;
        outTelemetry.cumulativeTrackedUploadBytesAvailable = true;
        // These are deliberately tracked estimated footprint domains, not a
        // full GPU memory report. Imported temporal history is an explicit
        // RenderGraph lifetime class, never a name-derived heuristic.
        outTelemetry.trackedEstimatedFootprint.coverageMask =
            RVX_RENDER_QUALITY_PERFORMANCE_REQUIRED_FOOTPRINT_COVERAGE;
        outTelemetry.trackedEstimatedFootprint
            .transientPoolPhysicalEstimatedBytes = poolStats.totalPooledMemory;
        outTelemetry.trackedEstimatedFootprint
            .importedPersistentEstimatedBytes = importedPersistentBytes;
        outTelemetry.trackedEstimatedFootprint
            .importedHistoryEstimatedBytes = importedHistoryBytes;
        outTelemetry.trackedEstimatedFootprint
            .resourceRegistryResidentEstimatedBytes =
            static_cast<uint64>(registryStats.usedMemory);
        outTelemetry.trackedEstimatedFootprint.available = true;
        outTelemetry.resourceCounts.transientTextureCount =
            poolStats.texturePoolSize;
        outTelemetry.resourceCounts.transientBufferCount =
            poolStats.bufferPoolSize;
        outTelemetry.resourceCounts.stableImportedTextureCount =
            stableImportedTextureCount;
        outTelemetry.resourceCounts.stableImportedBufferCount =
            stableImportedBufferCount;
        outTelemetry.resourceCounts.residentMeshCount =
            static_cast<uint32>(registryStats.residentMeshCount);
        outTelemetry.resourceCounts.residentTextureCount =
            static_cast<uint32>(registryStats.residentTextureCount);
        outTelemetry.resourceCounts.residentMaterialCount =
            static_cast<uint32>(registryStats.residentMaterialCount);
        outTelemetry.resourceCounts.available = true;
    }
    catch (...)
    {
        outTelemetry = {};
        return false;
    }
    return outTelemetry.IsValid();
}

bool SceneRenderer::ArmExposureQualificationProbe()
{
    if ((m_defaultRenderComposition == nullptr || !m_defaultRenderComposition->HasPostProcessPipeline()) || m_exposureProbeCompletion ||
        m_exposureProbeHistoryIdentity.has_value() ||
        m_exposureProbeSourceExecutionReceipt.has_value() ||
        !m_defaultRenderComposition->PostProcessRequestExposureQualificationProbe())
    {
        return false;
    }
    m_exposureProbeSourceExecutionReceipt.reset();
    return true;
}

bool SceneRenderer::ArmAmbientOcclusionQualificationProbe()
{
    if ((m_defaultRenderComposition == nullptr || !m_defaultRenderComposition->HasAmbientOcclusion()) ||
        m_ambientOcclusionProbeSubmissionAccepted ||
        m_ambientOcclusionProbeHistoryIdentity.has_value() ||
        m_ambientOcclusionProbeSourceExecutionReceipt.has_value() ||
        !m_defaultRenderComposition->AmbientOcclusionRequestQualificationProbe())
    {
        return false;
    }
    m_ambientOcclusionProbePresented = false;
    m_ambientOcclusionProbeAbandoned = false;
    return true;
}

bool SceneRenderer::ArmToonOutlineQualificationProbe()
{
    if (FindPostProcessEffect<ScreenSpaceOutlinePass>() == nullptr ||
        m_toonOutlineProbeSubmissionAccepted ||
        m_toonOutlineProbeSourceExecutionReceipt.has_value() ||
        FindPostProcessEffect<ScreenSpaceOutlinePass>()->HasPendingQualificationProbe() ||
        !FindPostProcessEffect<ScreenSpaceOutlinePass>()->ArmQualificationProbe())
    {
        return false;
    }
    m_toonOutlineProbePresented = false;
    m_toonOutlineProbeAbandoned = false;
    return true;
}

void SceneRenderer::ClearHiZReflectionQualificationCompletion() noexcept
{
    // A completion-owned SSR result is deliberately independent of the
    // latest ordinary presentation diagnostics. Clear every projection as
    // one owner-thread operation before a new probe can bind a source frame.
    m_completedHiZReflectionQualificationReceipt = {};
    m_completedHiZReflectionQualificationDiagnostics = {};
    m_frameDiagnostics.hiZReflectionQualificationReceipt = {};
    m_frameDiagnostics.hiZReflectionQualification = {};
    if (m_toolDiagnosticsSnapshot.frameDiagnosticsAvailable)
    {
        m_toolDiagnosticsSnapshot.frame.hiZReflectionQualificationReceipt =
            {};
        m_toolDiagnosticsSnapshot.frame.hiZReflectionQualification = {};
    }
}

bool SceneRenderer::ArmHiZReflectionQualificationProbe()
{
    if ((m_defaultRenderComposition == nullptr || !m_defaultRenderComposition->HasReflection()) ||
        m_reflectionProbeSubmissionAccepted ||
        m_reflectionProbeSourceExecutionReceipt.has_value() ||
        m_reflectionProbeSourceDiagnostics.has_value() ||
        m_defaultRenderComposition->ReflectionHasPendingSSRQualificationProbe() ||
        !m_defaultRenderComposition->ReflectionArmSSRQualificationProbe())
    {
        return false;
    }
    ++m_nextHiZReflectionProbeGeneration;
    if (m_nextHiZReflectionProbeGeneration == 0)
    {
        ++m_nextHiZReflectionProbeGeneration;
    }
    m_hiZReflectionProbeBinding = {};
    m_hiZReflectionProbeBinding.generation =
        m_nextHiZReflectionProbeGeneration;
    ClearHiZReflectionQualificationCompletion();
    m_reflectionProbePresented = false;
    m_reflectionProbeAbandoned = false;
    return true;
}

void SceneRenderer::PollGPUSceneCullingQualificationCompletion(
    const RenderSubmissionTracker& tracker)
{
    if (m_gpuDrivenFrameOwner->m_depthGPUCulling)
    {
        static_cast<void>(
            m_gpuDrivenFrameOwner->m_depthGPUCulling->PollGPUSceneQualificationCapture(tracker));
    }
    if (m_gpuDrivenFrameOwner->m_opaqueGPUCulling)
    {
        static_cast<void>(
            m_gpuDrivenFrameOwner->m_opaqueGPUCulling->PollGPUSceneQualificationCapture(tracker));
    }
    static_cast<void>(
        m_directOpaqueRasterReadbackQualification.PollCompletion(tracker));
    static_cast<void>(m_qualificationCaptureBridge.PollCompletion(tracker));
    if (m_qualificationPassTiming->IsEnabled() &&
        m_qualificationPassTiming->GetDiagnostics().state ==
            RenderGraphPassTimingState::PendingCompletion)
    {
        static_cast<void>(m_qualificationPassTiming->PollCompletion(tracker));
    }
    if (m_exposureProbeCompletion &&
        m_exposureProbeHistoryIdentity.has_value())
    {
        const GPUCompletionStatus status =
            tracker.Query(*m_exposureProbeCompletion);
        if ((status == GPUCompletionStatus::Completed ||
             status == GPUCompletionStatus::CompatibilityWaitIdle) &&
            m_exposureProbePresented && (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasPostProcessPipeline()))
        {
            const RenderViewHistoryIdentity identity =
                *m_exposureProbeHistoryIdentity;
            RenderPostProcessExecutionReceipt postProcess;
            if (m_defaultRenderComposition->PostProcessCompleteExposureQualificationProbe(
                    identity, postProcess))
            {
                if (m_exposureProbeSourceExecutionReceipt.has_value() &&
                    m_exposureProbeSourceExecutionReceipt->presented &&
                    m_exposureProbeSourceExecutionReceipt->frameIdentity ==
                        identity.previousFrame &&
                    m_exposureProbeSourceExecutionReceipt->viewIdentity ==
                        identity.view)
                {
                    RenderExecutionReceipt qualified =
                        *m_exposureProbeSourceExecutionReceipt;
                    qualified.postProcess = std::move(postProcess);
                    if (qualified.IsStructurallyValid())
                    {
                        // Qualification completion is an explicit result for
                        // its frozen source frame. Publish that source receipt
                        // even when ordinary rendering advanced meanwhile.
                        m_completedRenderExecutionReceipt = qualified;
                        m_lastAttemptedRenderExecutionReceipt =
                            std::move(qualified);
                    }
                    else
                    {
                        m_lastAttemptedRenderExecutionReceipt = qualified;
                        m_lastAttemptedRenderExecutionReceipt.succeeded = false;
                        m_lastAttemptedRenderExecutionReceipt.diagnostic =
                            "Completed exposure probe invalidated its source receipt";
                    }
                }
                else
                {
                    m_lastAttemptedRenderExecutionReceipt =
                        m_completedRenderExecutionReceipt;
                    m_lastAttemptedRenderExecutionReceipt.succeeded = false;
                    m_lastAttemptedRenderExecutionReceipt.diagnostic =
                        "Exposure qualification source receipt was lost or mismatched";
                }
            }
            else
            {
                m_lastAttemptedRenderExecutionReceipt.succeeded = false;
                m_lastAttemptedRenderExecutionReceipt.diagnostic =
                    "Exposure qualification probe failed after GPU completion";
            }
            m_exposureProbeCompletion.reset();
            m_exposureProbeHistoryIdentity.reset();
            m_exposureProbeSourceExecutionReceipt.reset();
            m_exposureProbePresented = false;
        }
        else if (status == GPUCompletionStatus::Lost)
        {
            if (GetPostProcessStack())
            {
                GetPostProcessStack()->GetExposureController()
                    .CancelQualificationProbe();
            }
            m_exposureProbeCompletion.reset();
            m_exposureProbeHistoryIdentity.reset();
            m_exposureProbeSourceExecutionReceipt.reset();
            m_exposureProbePresented = false;
        }
    }

    if (m_ambientOcclusionProbeSubmissionAccepted &&
        (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasAmbientOcclusion()) &&
        (m_ambientOcclusionProbePresented ||
         m_ambientOcclusionProbeAbandoned))
    {
        RenderExecutionReceipt qualified =
            m_ambientOcclusionProbeSourceExecutionReceipt.has_value()
                ? *m_ambientOcclusionProbeSourceExecutionReceipt
                : RenderExecutionReceipt{};
        const bool completed =
            m_defaultRenderComposition->AmbientOcclusionCompleteQualificationProbe(
                tracker, qualified.ambientOcclusion);
        if (completed && m_ambientOcclusionProbePresented &&
            m_ambientOcclusionProbeHistoryIdentity.has_value() &&
            qualified.presented &&
            qualified.frameIdentity ==
                m_ambientOcclusionProbeHistoryIdentity->previousFrame &&
            qualified.viewIdentity ==
                m_ambientOcclusionProbeHistoryIdentity->view &&
            qualified.IsStructurallyValid())
        {
            m_completedRenderExecutionReceipt = qualified;
            m_lastAttemptedRenderExecutionReceipt = std::move(qualified);
            m_ambientOcclusionProbeSubmissionAccepted = false;
            m_ambientOcclusionProbeHistoryIdentity.reset();
            m_ambientOcclusionProbeSourceExecutionReceipt.reset();
            m_ambientOcclusionProbePresented = false;
            m_ambientOcclusionProbeAbandoned = false;
        }
        else if (!m_defaultRenderComposition->AmbientOcclusionHasPendingQualificationProbe())
        {
            m_lastAttemptedRenderExecutionReceipt =
                m_ambientOcclusionProbeSourceExecutionReceipt.has_value()
                    ? *m_ambientOcclusionProbeSourceExecutionReceipt
                    : m_completedRenderExecutionReceipt;
            m_lastAttemptedRenderExecutionReceipt.succeeded = false;
            m_lastAttemptedRenderExecutionReceipt.diagnostic =
                "Ambient-occlusion qualification probe failed or lost its presented source";
            m_ambientOcclusionProbeSubmissionAccepted = false;
            m_ambientOcclusionProbeHistoryIdentity.reset();
            m_ambientOcclusionProbeSourceExecutionReceipt.reset();
            m_ambientOcclusionProbePresented = false;
            m_ambientOcclusionProbeAbandoned = false;
        }
    }

    if (m_toonOutlineProbeSubmissionAccepted &&
        FindPostProcessEffect<ScreenSpaceOutlinePass>() != nullptr &&
        (m_toonOutlineProbePresented || m_toonOutlineProbeAbandoned))
    {
        ScreenSpaceOutlineQualificationProbeStats probeStats;
        const bool completed =
            FindPostProcessEffect<ScreenSpaceOutlinePass>()->PollQualificationProbe(
                tracker, probeStats);
        RenderExecutionReceipt qualified =
            m_toonOutlineProbeSourceExecutionReceipt.has_value()
                ? *m_toonOutlineProbeSourceExecutionReceipt
                : RenderExecutionReceipt{};
        const bool sourceMatches =
            completed && probeStats.IsValid() &&
            m_toonOutlineProbePresented &&
            m_toonOutlineProbeSourceExecutionReceipt.has_value() &&
            qualified.presented &&
            qualified.frameIdentity ==
                probeStats.identity.historyIdentity.previousFrame &&
            qualified.viewIdentity ==
                probeStats.identity.historyIdentity.view &&
            qualified.toonLighting.IsExecutionReady() &&
            qualified.toonOutline.IsExecutionReady() &&
            qualified.toonOutline.qualificationRequested &&
            !qualified.toonOutline.qualificationReady &&
            qualified.toonOutline.settingsHash ==
                probeStats.identity.settingsHash &&
            qualified.toonOutline.materialTableContentHash ==
                probeStats.identity.materialTableContentHash &&
            qualified.toonLighting.materialTableContentHash ==
                probeStats.identity.materialTableContentHash;
        if (sourceMatches)
        {
            qualified.toonOutline.qualificationReady = true;
            qualified.toonOutline.outlinedPixelCount =
                probeStats.outlinedPixelCount;
            qualified.toonOutline.nonToonAffectedPixelCount =
                probeStats.nonToonAffectedPixelCount;
            qualified.toonOutline.resolutionAware =
                probeStats.resolutionAware;
            qualified.toonOutline.renderWidth =
                probeStats.identity.extent.width;
            qualified.toonOutline.renderHeight =
                probeStats.identity.extent.height;
            qualified.toonOutline.diagnostic.clear();
            if (qualified.IsStructurallyValid())
            {
                // A completed physical observation remains valid evidence even
                // when it exposes zero Toon coverage or non-Toon damage.  The
                // Sample qualification contract evaluates those semantic
                // counts without falsifying successful render/present state.
                m_completedRenderExecutionReceipt = qualified;
                m_lastAttemptedRenderExecutionReceipt =
                    std::move(qualified);
            }
            else
            {
                const std::string failure =
                    "Completed Toon-outline probe invalidated its source receipt";
                m_lastAttemptedRenderExecutionReceipt =
                    m_toonOutlineProbeSourceExecutionReceipt.has_value()
                        ? *m_toonOutlineProbeSourceExecutionReceipt
                        : m_completedRenderExecutionReceipt;
                m_lastAttemptedRenderExecutionReceipt.toonOutline.diagnostic =
                    failure;
                m_lastAttemptedRenderExecutionReceipt.diagnostic = failure;
            }
            m_toonOutlineProbeSubmissionAccepted = false;
            m_toonOutlineProbeSourceExecutionReceipt.reset();
            m_toonOutlineProbePresented = false;
            m_toonOutlineProbeAbandoned = false;
        }
        else if (!FindPostProcessEffect<ScreenSpaceOutlinePass>()
                      ->HasPendingQualificationProbe())
        {
            const std::string failure = probeStats.failure.empty()
                ? "Toon-outline qualification probe failed or lost its presented source"
                : probeStats.failure;
            m_lastAttemptedRenderExecutionReceipt =
                m_toonOutlineProbeSourceExecutionReceipt.has_value()
                    ? *m_toonOutlineProbeSourceExecutionReceipt
                    : m_completedRenderExecutionReceipt;
            m_lastAttemptedRenderExecutionReceipt.toonOutline.diagnostic =
                failure;
            m_lastAttemptedRenderExecutionReceipt.diagnostic = failure;
            m_toonOutlineProbeSubmissionAccepted = false;
            m_toonOutlineProbeSourceExecutionReceipt.reset();
            m_toonOutlineProbePresented = false;
            m_toonOutlineProbeAbandoned = false;
        }
    }

    if (m_reflectionProbeSubmissionAccepted &&
        (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasReflection()) &&
        (m_reflectionProbePresented || m_reflectionProbeAbandoned))
    {
        SSRQualificationProbeStats probeStats;
        const bool completed = m_defaultRenderComposition->ReflectionPollSSRQualificationProbe(
            tracker, probeStats);
        const bool sourceMatches = completed && probeStats.IsValid() &&
            m_reflectionProbePresented &&
            m_hiZReflectionProbeBinding.IsBound() &&
            m_reflectionProbeSourceExecutionReceipt.has_value() &&
            m_reflectionProbeSourceDiagnostics.has_value() &&
            m_reflectionProbeSourceExecutionReceipt->presented &&
            m_reflectionProbeSourceExecutionReceipt->IsStructurallyValid() &&
            m_reflectionProbeSourceExecutionReceipt->frameIdentity ==
                probeStats.identity.frameIdentity &&
            m_reflectionProbeSourceExecutionReceipt->viewIdentity ==
                probeStats.identity.viewIdentity &&
            m_hiZReflectionProbeBinding.frameIdentity ==
                probeStats.identity.frameIdentity &&
            m_hiZReflectionProbeBinding.viewIdentity ==
                probeStats.identity.viewIdentity &&
            m_hiZReflectionProbeBinding.reflectionPlanIdentity ==
                probeStats.identity.reflectionPlanIdentity &&
            m_hiZReflectionProbeBinding.lightingPlanIdentity ==
                probeStats.identity.lightingPlanIdentity &&
            m_hiZReflectionProbeBinding.configurationIdentity ==
                probeStats.identity.configurationIdentity &&
            m_hiZReflectionProbeBinding.pipelineIdentity ==
                probeStats.identity.pipelineIdentity &&
            m_hiZReflectionProbeBinding.depthPyramidIdentity ==
                probeStats.identity.depthPyramidIdentity &&
            m_hiZReflectionProbeBinding.reflectionSurfaceIdentity ==
                probeStats.identity.reflectionSurfaceIdentity &&
            m_hiZReflectionProbeBinding.exposureStateContentHash ==
                probeStats.identity.exposureStateContentHash &&
            m_reflectionProbeSourceDiagnostics->frameSequence ==
                probeStats.identity.frameIdentity.frameSequence &&
            m_reflectionProbeSourceDiagnostics->reflectionPlanIdentity ==
                probeStats.identity.reflectionPlanIdentity &&
            m_reflectionProbeSourceDiagnostics->lightingPlanIdentity ==
                probeStats.identity.lightingPlanIdentity &&
            m_reflectionProbeSourceDiagnostics->configurationIdentity ==
                probeStats.identity.configurationIdentity &&
            m_reflectionProbeSourceDiagnostics->pipelineIdentity ==
                probeStats.identity.pipelineIdentity &&
            m_reflectionProbeSourceDiagnostics->depthPyramidIdentity ==
                probeStats.identity.depthPyramidIdentity &&
            m_reflectionProbeSourceDiagnostics->reflectionSurfaceIdentity ==
                probeStats.identity.reflectionSurfaceIdentity &&
            m_reflectionProbeSourceDiagnostics->exposureStateContentHash ==
                probeStats.identity.exposureStateContentHash &&
            m_reflectionProbeSourceDiagnostics->requested &&
            m_reflectionProbeSourceDiagnostics->supported &&
            m_reflectionProbeSourceDiagnostics->scheduled &&
            m_reflectionProbeSourceDiagnostics->executed &&
            m_reflectionProbeSourceDiagnostics->hiZBuilt &&
            m_reflectionProbeSourceDiagnostics->globalIBLReady &&
            m_reflectionProbeSourceDiagnostics->fallbackChainResolved &&
            probeStats.routeMaskRadianceSchemaVersion == 1 &&
            probeStats.localProbeRadianceQualified &&
            probeStats.globalIBLRadianceQualified &&
            probeStats.sampleCount != 0 &&
            probeStats.screenSpaceHitPixelCount != 0 &&
            probeStats.localProbePixelCount != 0 &&
            probeStats.globalIBLPixelCount != 0 &&
            probeStats.receiverSampleCount ==
                probeStats.screenSpaceHitPixelCount +
                    probeStats.localProbePixelCount +
                    probeStats.globalIBLPixelCount &&
            probeStats.backgroundPixelCount +
                    probeStats.nonReflectivePixelCount +
                    probeStats.receiverSampleCount ==
                probeStats.sampleCount &&
            probeStats.screenSpaceHitPixelCount <=
                probeStats.receiverSampleCount;
        if (sourceMatches)
        {
            RenderReflectionDiagnostics qualified =
                *m_reflectionProbeSourceDiagnostics;
            qualified.available = true;
            qualified.screenSpaceApplied = true;
            qualified.probesApplied = probeStats.localProbePixelCount != 0;
            qualified.reflectionRouteEvidenceReady = true;
            qualified.routeMaskRadianceSchemaVersion =
                probeStats.routeMaskRadianceSchemaVersion;
            qualified.localProbeRadianceQualified =
                probeStats.localProbeRadianceQualified;
            qualified.globalIBLRadianceQualified =
                probeStats.globalIBLRadianceQualified;
            qualified.reflectionRouteSampleCount =
                probeStats.receiverSampleCount;
            qualified.reflectionReadbackSampleCount = probeStats.sampleCount;
            qualified.backgroundPixelCount = probeStats.backgroundPixelCount;
            qualified.nonReflectivePixelCount =
                probeStats.nonReflectivePixelCount;
            qualified.screenSpaceHitPixelCount =
                probeStats.screenSpaceHitPixelCount;
            qualified.localProbePixelCount = probeStats.localProbePixelCount;
            qualified.globalIBLPixelCount = probeStats.globalIBLPixelCount;
            qualified.fallbackReason.clear();

            // Publish an independent source-frame pair. The newest presented
            // receipt/diagnostics remain untouched while this delayed N-frame
            // readback completes after N+1/N+2 have already presented.
            m_completedHiZReflectionQualificationDiagnostics =
                std::move(qualified);
            m_completedHiZReflectionQualificationReceipt =
                *m_reflectionProbeSourceExecutionReceipt;
            m_reflectionProbeSubmissionAccepted = false;
            m_reflectionProbeSourceExecutionReceipt.reset();
            m_reflectionProbeSourceDiagnostics.reset();
            m_hiZReflectionProbeBinding = {};
            m_reflectionProbePresented = false;
            m_reflectionProbeAbandoned = false;
        }
        else if (!m_defaultRenderComposition->ReflectionHasPendingSSRQualificationProbe())
        {
            const std::string failure = probeStats.failure.empty()
                ? "Hi-Z reflection qualification probe failed or lost its presented source"
                : probeStats.failure;
            m_lastAttemptedRenderExecutionReceipt =
                m_reflectionProbeSourceExecutionReceipt.has_value()
                    ? *m_reflectionProbeSourceExecutionReceipt
                    : m_completedRenderExecutionReceipt;
            m_lastAttemptedRenderExecutionReceipt.diagnostic = failure;
            m_reflectionProbeSubmissionAccepted = false;
            m_reflectionProbeSourceExecutionReceipt.reset();
            m_reflectionProbeSourceDiagnostics.reset();
            m_hiZReflectionProbeBinding = {};
            m_reflectionProbePresented = false;
            m_reflectionProbeAbandoned = false;
        }
    }

    // Completion can arrive while the runtime is deliberately progressing no
    // replacement frame.  Project only the post-fence evidence into the
    // already-published source-frame diagnostics; rebuilding the complete
    // snapshot here would incorrectly restamp it with mutable current-frame
    // state.
    m_frameDiagnostics.gpuDrivenCullingStats.gpuSceneDepthQualification =
        m_gpuDrivenFrameOwner->m_depthGPUCulling
        ? m_gpuDrivenFrameOwner->m_depthGPUCulling->GetGPUSceneQualificationDiagnostics()
        : GPUSceneCullingQualificationDiagnostics{};
    m_frameDiagnostics.gpuDrivenCullingStats.gpuSceneOpaqueQualification =
        m_gpuDrivenFrameOwner->m_opaqueGPUCulling
        ? m_gpuDrivenFrameOwner->m_opaqueGPUCulling->GetGPUSceneQualificationDiagnostics()
        : GPUSceneCullingQualificationDiagnostics{};
    m_frameDiagnostics.gpuDrivenCullingStats
        .directOpaqueRasterReadbackQualification =
        m_directOpaqueRasterReadbackQualification.GetDiagnostics();
    m_frameDiagnostics.attemptedExecutionReceipt =
        m_lastAttemptedRenderExecutionReceipt;
    m_frameDiagnostics.presentedExecutionReceipt =
        m_completedRenderExecutionReceipt;
    MatchDiffuseGIPresentation(m_frameDiagnostics, m_renderScene);
    m_frameDiagnostics.hiZReflectionQualificationReceipt =
        m_completedHiZReflectionQualificationReceipt;
    m_frameDiagnostics.hiZReflectionQualification =
        m_completedHiZReflectionQualificationDiagnostics;
    if (m_toolDiagnosticsSnapshot.frameDiagnosticsAvailable)
    {
        m_toolDiagnosticsSnapshot.frame.gpuDrivenCullingStats
            .gpuSceneDepthQualification =
            m_frameDiagnostics.gpuDrivenCullingStats
                .gpuSceneDepthQualification;
        m_toolDiagnosticsSnapshot.frame.gpuDrivenCullingStats
            .gpuSceneOpaqueQualification =
            m_frameDiagnostics.gpuDrivenCullingStats
                .gpuSceneOpaqueQualification;
        m_toolDiagnosticsSnapshot.frame.gpuDrivenCullingStats
            .directOpaqueRasterReadbackQualification =
            m_frameDiagnostics.gpuDrivenCullingStats
                .directOpaqueRasterReadbackQualification;
        m_toolDiagnosticsSnapshot.frame.attemptedExecutionReceipt =
            m_lastAttemptedRenderExecutionReceipt;
        m_toolDiagnosticsSnapshot.frame.presentedExecutionReceipt =
            m_completedRenderExecutionReceipt;
        MatchDiffuseGIPresentation(m_toolDiagnosticsSnapshot.frame, m_renderScene);
        m_toolDiagnosticsSnapshot.frame.hiZReflectionQualificationReceipt =
            m_completedHiZReflectionQualificationReceipt;
        m_toolDiagnosticsSnapshot.frame.hiZReflectionQualification =
            m_completedHiZReflectionQualificationDiagnostics;
    }
}

void SceneRenderer::PollRenderQualityPerformanceCompletion(
    const RenderSubmissionTracker& tracker,
    const RenderGpuFrameTimingSampleBatch& graphicsTerminalSpans)
{
    // The source-bound RenderContext span is the Graphics prelude-to-terminal
    // command interval. It must bind before polling this session's RenderGraph pass
    // owners, otherwise a completed per-pass sample could be finalized
    // without proof that it belongs to the same terminal submission.
    static_cast<void>(
        m_qualityPerformanceSession.BindGraphicsTerminalCommandSpans(
            graphicsTerminalSpans));
    m_qualityPerformanceSession.PollCompletion(tracker);
}

bool SceneRenderer::HasPendingGPUSceneCullingQualificationCompletion()
    const noexcept
{
    return (m_gpuDrivenFrameOwner->m_depthGPUCulling &&
            m_gpuDrivenFrameOwner->m_depthGPUCulling->HasPendingGPUSceneQualificationCapture()) ||
        (m_gpuDrivenFrameOwner->m_opaqueGPUCulling &&
         m_gpuDrivenFrameOwner->m_opaqueGPUCulling->HasPendingGPUSceneQualificationCapture());
}

bool SceneRenderer::HasPendingDirectOpaqueRasterReadbackQualificationCompletion()
    const noexcept
{
    return m_directOpaqueRasterReadbackQualification.HasPendingCompletion();
}

bool SceneRenderer::HasPendingQualificationCaptureCompletion() const noexcept
{
    return m_qualificationCaptureBridge.HasPendingCompletion() ||
        (m_qualificationPassTiming->IsEnabled() &&
         m_qualificationPassTiming->GetDiagnostics().state ==
             RenderGraphPassTimingState::PendingCompletion);
}

bool SceneRenderer::IsQualificationCaptureAwaitingGraphRecord() const noexcept
{
    return m_qualificationCaptureBridge.IsAwaitingGraphRecord();
}

const QualificationCaptureDiagnostics&
SceneRenderer::GetQualificationCaptureDiagnostics() const noexcept
{
    return m_qualificationCaptureBridge.GetDiagnostics();
}

std::shared_ptr<const QualificationCaptureBundle>
SceneRenderer::GetQualificationCaptureBundle() const noexcept
{
    return m_qualificationCaptureBridge.GetCompletedBundle();
}

const RenderGraphPassTimingDiagnostics&
SceneRenderer::GetQualificationPassTimingDiagnostics() const noexcept
{
    return m_qualificationPassTiming->GetDiagnostics();
}

std::span<const RenderGraphPassTimingSample>
SceneRenderer::GetQualificationPassTimingSamples() const noexcept
{
    return m_qualificationPassTiming->GetCompletedSamples();
}

bool SceneRenderer::HasPendingRenderQualityPerformanceCompletion()
    const noexcept
{
    return m_qualityPerformanceSession.HasPendingCompletion();
}

bool SceneRenderer::IsRenderQualityPerformanceAwaitingFrame() const noexcept
{
    return m_qualityPerformanceSession.RequiresExactGraphicsFrame();
}

const RenderQualityPerformanceSessionDiagnostics&
SceneRenderer::GetRenderQualityPerformanceDiagnostics() const noexcept
{
    return m_qualityPerformanceSession.GetDiagnostics();
}

std::shared_ptr<const RenderQualityPerformanceEvidence>
SceneRenderer::GetRenderQualityPerformanceEvidence() const noexcept
{
    return m_qualityPerformanceSession.GetCompletedEvidence();
}

bool SceneRenderer::HasPendingExposureQualificationCompletion() const noexcept
{
    return m_exposureProbeCompletion != nullptr;
}

bool SceneRenderer::HasPendingAmbientOcclusionQualificationCompletion()
    const noexcept
{
    return m_ambientOcclusionProbeSubmissionAccepted;
}

bool SceneRenderer::HasPendingToonOutlineQualificationCompletion()
    const noexcept
{
    return m_toonOutlineProbeSubmissionAccepted;
}

bool SceneRenderer::HasPendingHiZReflectionQualificationCompletion()
    const noexcept
{
    return m_reflectionProbeSubmissionAccepted;
}

bool SceneRenderer::NotifySubmission(const GPUCompletionToken& completion)
{
    RenderSubmissionTracker* const tracker = m_recordingSubmissionTracker;
    if (tracker == nullptr || !m_hasRecordingSubmissionBoundary ||
        !IsExactPostRecordingGraphicsSubmission(
            *tracker, m_recordingGraphicsSubmissionBaseline, completion))
    {
        // Do not mutate any completion-owned component or transfer the batch.
        // A caller may have supplied P0 after the graph reached the GPU at P1;
        // keeping the whole recording intact permits the exact P1 retry.
        return false;
    }

    bool submissionSemanticsAccepted = true;
    if (m_defaultRenderComposition && !m_defaultRenderComposition->NotifyDiffuseGISubmission(
        m_activeRenderPassIdentity.frameSequence,completion))
    {
        RVX_RENDER_ERROR("Diffuse GI rejected the exact submitted frame identity");
        submissionSemanticsAccepted=false;
    }
    if (!m_qualityPerformanceSession.NotifyGraphicsSubmission(completion))
    {
        // GFX24 performance evidence is completion-qualified independently
        // from physical submission ownership. Keep the already-submitted
        // presentation lifecycle intact while the session records its first
        // exact admission failure.
        RVX_RENDER_WARN(
            "SceneRenderer: GFX24 performance session rejected the submitted Graphics completion value");
    }
    if (m_rayTracingFrameOwner->HasMissingRecordingToken())
    {
        // The command stream is already submitted. Reject its qualification,
        // but continue transferring every owner so the acquired presentation
        // image can complete its physical lifecycle.
        RVX_RENDER_ERROR(
            "SceneRenderer: prepared ray-tracing scene has no exact graph recording token");
        submissionSemanticsAccepted = false;
    }

    if (m_gpuSceneUploader && !m_gpuSceneUploader->NotifySubmission(completion))
    {
        RVX_RENDER_ERROR(
            "SceneRenderer: GPU-scene upload ownership rejected exact submission evidence");
        submissionSemanticsAccepted = false;
    }
    const bool rayTracingSceneSubmissionAccepted =
        m_rayTracingFrameOwner->NotifySubmission(
            completion, *tracker, GetHybridRayTracingFramePlan(),
            submissionSemanticsAccepted);
    const auto notifyGPUSceneQualification =
        [&completion, tracker](GPUCulling* owner,
                                const std::shared_ptr<GPUCullingRecordedState>& recorded)
    {
        if (owner == nullptr || !recorded)
        {
            return;
        }
        if (!recorded->NotifyGPUSceneQualificationSubmission(
                *owner, completion, *tracker))
        {
            // The frame is already submitted and its normal ownership is
            // valid. Preserve that work; qualification diagnostics fail
            // closed instead of retroactively releasing in-flight resources.
            RVX_RENDER_WARN(
                "SceneRenderer: GPU-scene culling qualification completion evidence was rejected");
        }
    };
    notifyGPUSceneQualification(
        m_gpuDrivenFrameOwner->m_depthGPUCulling.get(), m_gpuDrivenFrameOwner->m_depthGPUCullingRecordedState);
    notifyGPUSceneQualification(
        m_gpuDrivenFrameOwner->m_opaqueGPUCulling.get(), m_gpuDrivenFrameOwner->m_opaqueGPUCullingRecordedState);
    const DirectRasterReadbackRecordingIdentity directQualificationIdentity{
        m_activeRenderPassIdentity.graphIdentity,
        m_activeRenderPassIdentity.graphRecordingGeneration,
        m_activeRenderPassIdentity.frameSequence,
        m_activeRenderPassIdentity.recordEpoch,
        m_directOpaqueRasterReadbackSourceFrameSlot};
    // An armed request which did not reach OpaquePass must be consumed at the
    // target frame boundary.  It is deliberately not allowed to bleed into a
    // later frame that happens to have a Direct lane.
    if (m_directOpaqueRasterReadbackQualification.IsArmed())
    {
        m_directOpaqueRasterReadbackQualification.RejectNoDirectLane(
            directQualificationIdentity);
    }
    if (!m_directOpaqueRasterReadbackQualification.NotifySubmission(
            directQualificationIdentity, completion, *tracker))
    {
        RVX_RENDER_WARN(
            "SceneRenderer: Direct Opaque readback qualification completion evidence was rejected");
    }
    if (m_qualificationCaptureBridge.GetDiagnostics().state ==
        QualificationCaptureState::Recorded)
    {
        if (!m_qualificationCaptureBridge.NotifySubmission(completion, *tracker))
        {
            // The normal frame has an exact owner boundary and must still be
            // presented. The optional qualification bundle alone fails closed.
            RVX_RENDER_WARN(
                "SceneRenderer: RenderQuality qualification capture rejected exact submission evidence");
        }
    }
    if (GetPostProcessStack() != nullptr)
    {
        const ExposureControllerStats& exposureStats =
            GetPostProcessStack()->GetExposureController().GetLastStats();
        if (exposureStats.qualificationProbeRequested)
        {
            if (!exposureStats.qualificationProbeRecorded ||
                !m_activeViewHistoryCandidate.has_value() ||
                exposureStats.historyIdentity !=
                    *m_activeViewHistoryCandidate ||
                m_exposureProbeCompletion)
            {
                GetPostProcessStack()->GetExposureController()
                    .CancelQualificationProbe();
                RVX_RENDER_WARN(
                    "SceneRenderer: exposure qualification probe did not bind exact submission evidence");
            }
            else
            {
                m_exposureProbeCompletion =
                    std::make_shared<GPUCompletionToken>(completion);
                m_exposureProbeHistoryIdentity =
                    *m_activeViewHistoryCandidate;
                m_exposureProbePresented = false;
            }
        }
    }
    if (m_defaultRenderComposition &&
        !m_defaultRenderComposition->NotifyLightingHistorySubmission(
            m_activeViewHistoryCandidate ? &*m_activeViewHistoryCandidate : nullptr))
    {
        submissionSemanticsAccepted = false;
    }
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasAmbientOcclusion() &&
        m_defaultRenderComposition->AmbientOcclusionHasPendingQualificationProbe())
    {
        const bool exactIdentityAvailable =
            m_activeViewHistoryCandidate.has_value();
        const bool accepted = exactIdentityAvailable &&
            !m_ambientOcclusionProbeSubmissionAccepted &&
            m_defaultRenderComposition->AmbientOcclusionNotifyQualificationProbeSubmission(
                *m_activeViewHistoryCandidate, completion, *tracker);
        if (!accepted)
        {
            m_defaultRenderComposition->AmbientOcclusionAbandonQualificationProbe();
            RVX_RENDER_WARN(
                "SceneRenderer: ambient-occlusion qualification probe did not bind exact submission evidence");
        }
        else
        {
            m_ambientOcclusionProbeHistoryIdentity =
                *m_activeViewHistoryCandidate;
            m_ambientOcclusionProbeSourceExecutionReceipt.reset();
            m_ambientOcclusionProbeSubmissionAccepted = true;
            m_ambientOcclusionProbePresented = false;
            m_ambientOcclusionProbeAbandoned = false;
        }
    }
    if (FindPostProcessEffect<ScreenSpaceOutlinePass>() != nullptr &&
        FindPostProcessEffect<ScreenSpaceOutlinePass>()->HasPendingQualificationProbe())
    {
        const auto pendingIdentity =
            FindPostProcessEffect<ScreenSpaceOutlinePass>()
                ->GetPendingQualificationProbeIdentity();
        const bool exactIdentityAvailable =
            pendingIdentity.has_value() &&
            m_activeViewHistoryCandidate.has_value() &&
            pendingIdentity->historyIdentity ==
                *m_activeViewHistoryCandidate &&
            pendingIdentity->frameIndex == m_viewData.frameNumber;
        const bool accepted = exactIdentityAvailable &&
            !m_toonOutlineProbeSubmissionAccepted &&
            FindPostProcessEffect<ScreenSpaceOutlinePass>()
                ->NotifyQualificationProbeSubmission(
                    *pendingIdentity, completion, *tracker);
        if (!accepted)
        {
            FindPostProcessEffect<ScreenSpaceOutlinePass>()->AbandonQualificationProbe();
            m_toonOutlineProbeSubmissionAccepted = false;
            m_toonOutlineProbePresented = false;
            m_toonOutlineProbeAbandoned = true;
            RVX_RENDER_WARN(
                "SceneRenderer: Toon-outline qualification probe did not bind exact submission evidence");
        }
        else
        {
            m_toonOutlineProbeSourceExecutionReceipt.reset();
            m_toonOutlineProbeSubmissionAccepted = true;
            m_toonOutlineProbePresented = false;
            m_toonOutlineProbeAbandoned = false;
        }
    }
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasReflection() &&
        m_defaultRenderComposition->ReflectionHasPendingSSRQualificationProbe())
    {
        const auto pendingIdentity =
            m_defaultRenderComposition->ReflectionGetPendingSSRQualificationProbeIdentity();
        const bool exactIdentityAvailable = pendingIdentity.has_value() &&
            pendingIdentity->IsValid() &&
            m_hiZReflectionProbeBinding.generation != 0 &&
            m_pendingRenderExecutionReceipt.has_value() &&
            m_pendingReflectionDiagnostics.has_value() &&
            m_pendingRenderExecutionReceipt->frameIdentity ==
                pendingIdentity->frameIdentity &&
            m_pendingRenderExecutionReceipt->viewIdentity ==
                pendingIdentity->viewIdentity &&
            m_pendingReflectionDiagnostics->frameSequence ==
                pendingIdentity->frameIdentity.frameSequence &&
            m_pendingReflectionDiagnostics->reflectionPlanIdentity ==
                pendingIdentity->reflectionPlanIdentity &&
            m_pendingReflectionDiagnostics->lightingPlanIdentity ==
                pendingIdentity->lightingPlanIdentity &&
            m_pendingReflectionDiagnostics->configurationIdentity ==
                pendingIdentity->configurationIdentity &&
            m_pendingReflectionDiagnostics->pipelineIdentity ==
                pendingIdentity->pipelineIdentity &&
            m_pendingReflectionDiagnostics->depthPyramidIdentity ==
                pendingIdentity->depthPyramidIdentity;
        const bool accepted = exactIdentityAvailable &&
            !m_reflectionProbeSubmissionAccepted &&
            m_defaultRenderComposition->ReflectionNotifySSRQualificationProbeSubmission(
                *pendingIdentity, completion, *tracker);
        if (!accepted)
        {
            m_defaultRenderComposition->ReflectionAbandonSSRQualificationProbe();
            m_hiZReflectionProbeBinding = {};
            m_reflectionProbeSubmissionAccepted = false;
            m_reflectionProbePresented = false;
            m_reflectionProbeAbandoned = true;
            RVX_RENDER_WARN(
                "SceneRenderer: Hi-Z reflection qualification probe did not bind exact submission evidence");
        }
        else
        {
            m_reflectionProbeSourceExecutionReceipt =
                *m_pendingRenderExecutionReceipt;
            m_reflectionProbeSourceDiagnostics =
                *m_pendingReflectionDiagnostics;
            m_hiZReflectionProbeBinding.frameIdentity =
                pendingIdentity->frameIdentity;
            m_hiZReflectionProbeBinding.viewIdentity =
                pendingIdentity->viewIdentity;
            m_hiZReflectionProbeBinding.reflectionPlanIdentity =
                pendingIdentity->reflectionPlanIdentity;
            m_hiZReflectionProbeBinding.lightingPlanIdentity =
                pendingIdentity->lightingPlanIdentity;
            m_hiZReflectionProbeBinding.configurationIdentity =
                pendingIdentity->configurationIdentity;
            m_hiZReflectionProbeBinding.pipelineIdentity =
                pendingIdentity->pipelineIdentity;
            m_hiZReflectionProbeBinding.depthPyramidIdentity =
                pendingIdentity->depthPyramidIdentity;
            m_hiZReflectionProbeBinding.reflectionSurfaceIdentity =
                pendingIdentity->reflectionSurfaceIdentity;
            m_hiZReflectionProbeBinding.exposureStateContentHash =
                pendingIdentity->exposureStateContentHash;
            m_reflectionProbeSubmissionAccepted = true;
            m_reflectionProbePresented = false;
            m_reflectionProbeAbandoned = false;
        }
    }
    if (m_pipelineCache && !m_pipelineCache->NotifyObjectConstantSubmission(completion))
    {
        RVX_RENDER_ERROR("SceneRenderer: object constant pages rejected invalid completion evidence");
    }
    if (m_materialSystem && !m_materialSystem->NotifyMaterialConstantSubmission(completion))
    {
        RVX_RENDER_ERROR("SceneRenderer: material constant pages rejected invalid completion evidence");
    }
    if (m_gpuSceneUploader)
    {
        ReclaimGPUSceneRetiredRows();
    }
    const bool hybridReflectionRecorded = m_hybridRayTracingFramePlan.has_value() &&
        m_hybridRayTracingFramePlan->GetReflectionRoute() ==
            HybridRayTracingReflectionRoute::RayTraced;
    const bool rayTracedReflectionHistorySubmissionAccepted =
        m_defaultRenderComposition
            ? m_defaultRenderComposition->NotifyRayTracingPassSubmission(
                  m_activeRenderPassIdentity, completion,
                  m_activeViewHistoryCandidate ? &*m_activeViewHistoryCandidate : nullptr,
                  m_hybridRayTracingFramePlan.has_value(), hybridReflectionRecorded,
                  submissionSemanticsAccepted)
            : !m_hybridRayTracingFramePlan.has_value();
    if (m_hybridRayTracingFramePlan.has_value())
    {
        const RenderHybridRayTracingExecutionReceipt* frozenHybrid = nullptr;
        if (m_pendingRenderExecutionReceipt.has_value())
        {
            const RenderExecutionReceipt& pending =
                *m_pendingRenderExecutionReceipt;
            const RenderHybridRayTracingExecutionReceipt& candidate =
                pending.hybridRayTracing;
            if (pending.executionSucceeded && candidate.available &&
                candidate.planIdentityHash ==
                    m_hybridRayTracingFramePlan->GetIdentityHash() &&
                candidate.frameIdentity ==
                    m_hybridRayTracingFramePlan->GetFrameIdentity() &&
                candidate.viewIdentity ==
                    m_hybridRayTracingFramePlan->GetViewIdentity())
            {
                frozenHybrid = &candidate;
            }
        }
        const bool frozenGraphExecutionAccepted =
            frozenHybrid != nullptr && frozenHybrid->IsGraphExecutionReady();
        m_pendingHybridRayTracingObservation.graphExecutionSucceeded =
            frozenGraphExecutionAccepted;
        m_pendingHybridRayTracingObservation.sceneBuildAccepted =
            rayTracingSceneSubmissionAccepted;
        m_pendingHybridRayTracingObservation.shadowDispatchRecorded =
            frozenHybrid != nullptr &&
            frozenHybrid->shadowDispatchRecorded;
        m_pendingHybridRayTracingObservation.reflectionDispatchRecorded =
            frozenHybrid != nullptr &&
            frozenHybrid->reflectionDispatchRecorded;
        m_pendingHybridRayTracingObservation
            .reflectionSpatialDenoiseRecorded =
                frozenHybrid != nullptr &&
                frozenHybrid->spatialDenoiseRecorded;
        m_pendingHybridRayTracingObservation
            .reflectionTemporalDenoiseRecorded =
                frozenHybrid != nullptr &&
                frozenHybrid->temporalResolveRecorded;
        m_pendingHybridRayTracingObservation.reflectionCompositeRecorded =
            frozenHybrid != nullptr && frozenHybrid->compositeRecorded;
        m_pendingHybridRayTracingObservation
            .reflectionCompositeUsedDenoisedSource =
                frozenHybrid != nullptr &&
                frozenHybrid->compositeUsedDenoisedSource;
        m_pendingHybridRayTracingObservation.submissionAccepted =
            submissionSemanticsAccepted &&
            rayTracedReflectionHistorySubmissionAccepted;
        m_hybridRayTracingExecutionReceipt =
            HybridRayTracingExecutionReceipt::FromPlan(
                *m_hybridRayTracingFramePlan,
                m_pendingHybridRayTracingObservation);
        const bool hybridSubmissionAccepted =
            m_hybridRayTracingExecutionReceipt->IsExecutionSuccessfulFor(
                *m_hybridRayTracingFramePlan);
        if (!hybridSubmissionAccepted)
        {
            RVX_RENDER_ERROR(
                "SceneRenderer: required HybridRayTracing execution evidence is incomplete");
            submissionSemanticsAccepted = false;
        }
        if (m_pendingRenderExecutionReceipt.has_value())
        {
            RenderHybridRayTracingExecutionReceipt& hybrid =
                m_pendingRenderExecutionReceipt->hybridRayTracing;
            hybrid.sceneBuildAccepted = rayTracingSceneSubmissionAccepted;
            hybrid.submissionAccepted = hybridSubmissionAccepted;
            hybrid.presentationQualified = false;
            hybrid.succeeded = false;
            if (!hybrid.IsStructurallyValid())
            {
                RVX_RENDER_ERROR(
                    "SceneRenderer: public HybridRayTracing submission receipt is structurally invalid");
                submissionSemanticsAccepted = false;
            }
        }
    }
    RetireOwnerSnapshots(completion);
    if (m_resourceViewCache)
    {
        m_resourceViewCache->NotifySubmission(completion);
    }
    if (m_submissionBatch)
    {
        RVX_ASSERT_MSG(m_retirementQueue != nullptr,
                       "Submission ownership requires retirement queue");
        m_submissionBatch->SealAndTransfer(completion, *m_retirementQueue);
        m_submissionBatch.reset();
    }
    // RenderSubsystem calls this only after EndFrame produced the exact
    // graphics completion point. The provisional RenderGraph access state now
    // describes submitted GPU work and must survive into the next frame.
    ConfirmProvisionalFrameAccessSnapshots();
    m_submissionQualifiedFrameDiagnostics = true;
    ClearRecordingSubmissionBoundary();
    {
        const ScopedRenderSetupMeasurement measure("Diagnostics.Submission");
        RefreshSubmissionQualifiedFrameDiagnostics();
    }
    if (!submissionSemanticsAccepted &&
        m_pendingRenderExecutionReceipt.has_value())
    {
        RenderExecutionReceipt& rejected =
            *m_pendingRenderExecutionReceipt;
        rejected.executionSucceeded = false;
        rejected.presented = false;
        rejected.succeeded = false;
        if (rejected.diagnostic.empty())
        {
            rejected.diagnostic =
                "Submitted render work failed exact semantic qualification";
        }
        m_lastAttemptedRenderExecutionReceipt = rejected;
    }
    const bool retainedShadowSubmitted = m_staticLocalShadows &&
        m_staticLocalShadows->NotifySubmission(completion);
    if (m_staticLocalShadows && !submissionSemanticsAccepted)
        m_staticLocalShadows->Discard();
    if (m_localShadowCapture)
    {
        auto& s = *m_localShadowCapture;
        s.submitted = submissionSemanticsAccepted &&
            (!s.atlas.retainedBytes || retainedShadowSubmitted) &&
            s.frame == m_activeRenderPassIdentity.frameSequence &&
            s.graphIdentity == m_activeRenderPassIdentity.graphIdentity &&
            s.generation == m_activeRenderPassIdentity.graphRecordingGeneration;
    }
    // The exact outer boundary was accepted and all ordinary submission
    // owners have now transferred. Semantic qualification is deliberately
    // separate: a submitted swapchain image must still reach Present.
    return true;
}

bool SceneRenderer::IsPendingSubmissionSemanticallyQualified() const noexcept
{
    if (!m_pendingRenderExecutionReceipt.has_value())
    {
        return false;
    }

    const RenderExecutionReceipt& receipt =
        *m_pendingRenderExecutionReceipt;
    if (!receipt.executionSucceeded || !receipt.IsStructurallyValid())
    {
        return false;
    }
    if (receipt.resolvedRecipe == RenderPipelineRecipe::HybridRayTracing)
    {
        return receipt.hybridRayTracing.IsSubmissionReady();
    }
    return true;
}

void SceneRenderer::ReleaseUnsubmittedFrame()
{
    if (m_staticLocalShadows)
        m_staticLocalShadows->Discard();
    m_localShadowCapture.reset();
    if(m_defaultRenderComposition) m_defaultRenderComposition->AbandonDiffuseGIRecording();
    // This path covers failed graph recording, failed submission, and frames
    // discarded before recording begins. None reached Present, so their
    // compatibility candidate must not advance committed temporal history.
    AbandonAcceptedFrameHistory();
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasAmbientOcclusion() &&
        !m_ambientOcclusionProbeSubmissionAccepted)
    {
        // A one-shot request may be armed before frame consumption. Preserve
        // it across ApplyFrameV5, but explicitly cancel it once that frame is
        // known not to have reached a real submission boundary.
        m_defaultRenderComposition->AmbientOcclusionAbandonQualificationProbe();
        m_ambientOcclusionProbeHistoryIdentity.reset();
        m_ambientOcclusionProbeSourceExecutionReceipt.reset();
        m_ambientOcclusionProbePresented = false;
        m_ambientOcclusionProbeAbandoned = false;
    }
    if (FindPostProcessEffect<ScreenSpaceOutlinePass>() != nullptr &&
        !m_toonOutlineProbeSubmissionAccepted &&
        FindPostProcessEffect<ScreenSpaceOutlinePass>()->HasPendingQualificationProbe())
    {
        // Match the AO lifecycle above: accepting a frame must preserve a
        // Render-owner-armed request until that frame can record it.  Once
        // the frame is known not to have reached submission, however, the
        // one-shot request must fail closed instead of leaking to a later
        // frame.
        FindPostProcessEffect<ScreenSpaceOutlinePass>()->AbandonQualificationProbe();
        m_toonOutlineProbeSourceExecutionReceipt.reset();
        m_toonOutlineProbePresented = false;
        m_toonOutlineProbeAbandoned = false;
    }
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasReflection() &&
        !m_reflectionProbeSubmissionAccepted &&
        m_defaultRenderComposition->ReflectionHasPendingSSRQualificationProbe())
    {
        // A render-owner request is armed before ApplyFrameV5 so it can bind
        // the exact admitted frame.  Accepting that frame must preserve the
        // still-unbound request, while a frame that never reaches submission
        // must cancel it rather than allowing it to attach to a later frame.
        m_defaultRenderComposition->ReflectionAbandonSSRQualificationProbe();
        m_reflectionProbeSourceExecutionReceipt.reset();
        m_reflectionProbeSourceDiagnostics.reset();
        m_hiZReflectionProbeBinding = {};
        m_reflectionProbePresented = false;
        m_reflectionProbeAbandoned = true;
    }
    const bool preservePresentedExposureProbe =
        m_exposureProbeCompletion && m_exposureProbePresented &&
        m_exposureProbeSourceExecutionReceipt.has_value();
    if (!preservePresentedExposureProbe && GetPostProcessStack())
    {
        GetPostProcessStack()->GetExposureController()
            .CancelQualificationProbe();
    }
    if (!preservePresentedExposureProbe)
    {
        m_exposureProbeCompletion.reset();
        m_exposureProbeHistoryIdentity.reset();
        m_exposureProbeSourceExecutionReceipt.reset();
        m_exposureProbePresented = false;
    }
    if (m_pendingRenderExecutionReceipt.has_value())
    {
        // Abandoning a graph-backed TAA candidate changes its immutable
        // lifecycle evidence. Copy that post-process receipt before exposing
        // this failed attempt, otherwise diagnostics could falsely claim an
        // unpresented candidate was still pending.
        if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasPostProcessPipeline())
        {
            m_pendingRenderExecutionReceipt->postProcess =
                m_defaultRenderComposition->PostProcessGetLastExecutionReceipt();
        }
        if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasAmbientOcclusion())
        {
            RenderAmbientOcclusionExecutionReceipt ambientOcclusion =
                m_defaultRenderComposition->AmbientOcclusionGetLastExecutionReceipt();
            ambientOcclusion.lightingConsumerExecuted =
                m_pendingRenderExecutionReceipt->ambientOcclusion
                    .lightingConsumerExecuted;
            ambientOcclusion.lightingAOFieldContentHash =
                m_pendingRenderExecutionReceipt->ambientOcclusion
                    .lightingAOFieldContentHash;
            m_pendingRenderExecutionReceipt->ambientOcclusion =
                std::move(ambientOcclusion);
        }
        RenderExecutionReceipt rejected =
            *m_pendingRenderExecutionReceipt;
        rejected.presented = false;
        rejected.succeeded = false;
        rejected.diagnostic =
            "Render execution did not reach successful submission and presentation";
        m_lastAttemptedRenderExecutionReceipt = std::move(rejected);
        m_pendingRenderExecutionReceipt.reset();
        m_frameDiagnostics.attemptedExecutionReceipt =
            m_lastAttemptedRenderExecutionReceipt;
        m_toolDiagnosticsSnapshot.frame.attemptedExecutionReceipt =
            m_lastAttemptedRenderExecutionReceipt;
    }
    const bool hadUnsubmittedRecording = m_submissionBatch != nullptr ||
        m_hasRecordingSubmissionBoundary;
    m_submissionQualifiedFrameDiagnostics = false;
    const DirectRasterReadbackRecordingIdentity directQualificationIdentity{
        m_activeRenderPassIdentity.graphIdentity,
        m_activeRenderPassIdentity.graphRecordingGeneration,
        m_activeRenderPassIdentity.frameSequence,
        m_activeRenderPassIdentity.recordEpoch,
        m_directOpaqueRasterReadbackSourceFrameSlot};
    ClearRecordingSubmissionBoundary();
    if (m_directOpaqueRasterReadbackQualification.IsArmed())
    {
        m_directOpaqueRasterReadbackQualification.RejectNoDirectLane(
            directQualificationIdentity);
    }
    m_directOpaqueRasterReadbackQualification.ReleaseUnsubmitted(
        directQualificationIdentity);
    m_qualificationCaptureBridge.RejectPending();
    const RenderGraphPassTimingState timingState =
        m_qualificationPassTiming->GetDiagnostics().state;
    if (timingState == RenderGraphPassTimingState::Recording ||
        timingState == RenderGraphPassTimingState::AwaitingSubmission)
    {
        m_qualificationPassTiming->AbortExactGraphicsExecution(
            "Frame did not reach an exact graphics submission.");
    }
    m_qualityPerformanceSession.AbortCurrentFrame(
        RenderQualityPerformanceFailure::GraphRecordingFailed,
        "Sampled performance frame did not reach exact graphics submission.");
    // RenderGraph execution may have realized final depth/back-buffer states,
    // but those states are not persistent until EndFrame submits the frame.
    // Restore the import snapshots first so a failed recording or zero
    // submission cannot poison the next frame's barrier planning.
    RestoreProvisionalFrameAccessSnapshots();
    if (m_pipelineCache)
    {
        m_pipelineCache->ReleaseUnsubmittedObjectConstants();
    }
    if (m_materialSystem)
    {
        m_materialSystem->ReleaseUnsubmittedMaterialConstants();
    }
    if (m_gpuSceneUploader)
    {
        m_gpuSceneUploader->ReleaseUnsubmittedFrame();
    }
    if (FindCompositionPass<RayTracedShadowPass>())
    {
        FindCompositionPass<RayTracedShadowPass>()->ReleaseUnsubmittedFrame(
            m_activeRenderPassIdentity);
    }
    if (FindCompositionPass<RayTracedReflectionPass>())
    {
        FindCompositionPass<RayTracedReflectionPass>()->ReleaseUnsubmittedFrame(
            m_activeRenderPassIdentity);
    }
    m_rayTracingFrameOwner->ReleaseUnsubmitted();
    if (m_hybridRayTracingFramePlan.has_value())
    {
        HybridRayTracingExecutionObservation abandoned;
        abandoned.diagnostic =
            "HybridRayTracing recording was abandoned before submission";
        m_hybridRayTracingExecutionReceipt =
            HybridRayTracingExecutionReceipt::FromPlan(
                *m_hybridRayTracingFramePlan, std::move(abandoned));
    }
    if (m_renderContext)
    {
        if (RenderSubmissionTracker* tracker =
                RenderContextInternalAccess::GetSubmissionTracker(
                    *m_renderContext))
        {
            RetireOwnerSnapshots(tracker->CaptureLastSubmittedToken());
        }
    }
    const GPUCompletionToken emptyCompletion;
    if (m_resourceViewCache)
    {
        m_resourceViewCache->NotifySubmission(emptyCompletion);
    }
    if (m_submissionBatch)
    {
        RVX_ASSERT_MSG(m_retirementQueue != nullptr,
                       "Unsubmitted ownership requires retirement queue");
        m_submissionBatch->ReleaseUnsubmitted(*m_retirementQueue);
        m_submissionBatch.reset();
    }
    // Pass record results are graph-owned.  Leaving this identity live after a
    // zero/failed submission would expose direct-stream receipt evidence as a
    // completed frame and let it bleed into the next diagnostic projection.
    m_activeRenderPassResults.reset();
    m_activeRenderDeformationResources.reset();
    m_activeRenderPassIdentity = {};
    if (hadUnsubmittedRecording)
    {
        RefreshFrameDiagnostics(true,
                                false,
                                m_frameDiagnostics.graphBuilt,
                                m_frameDiagnostics.graphCompiled,
                                "Frame recording was not submitted");
    }
}

void SceneRenderer::PublishProvisionalFrameAccessSnapshots(
    const RHITextureAccessSnapshot* depthAccess,
    const RHITextureAccessSnapshot* backBufferAccess) noexcept
{
    RVX_ASSERT_MSG(!m_frameAccessSnapshotRollback.pending,
                   "Previous frame access snapshots were not resolved");

    if (depthAccess != nullptr)
    {
        m_frameAccessSnapshotRollback.depthAccess = m_depthAccessSnapshot;
        m_frameAccessSnapshotRollback.restoreDepth = true;
        m_frameAccessSnapshotRollback.pending = true;
        m_depthAccessSnapshot = *depthAccess;
    }

    if (backBufferAccess != nullptr &&
        m_activeBackBufferIndex < m_backBufferAccessSnapshots.size())
    {
        m_frameAccessSnapshotRollback.backBufferIndex =
            m_activeBackBufferIndex;
        m_frameAccessSnapshotRollback.backBufferAccess =
            m_backBufferAccessSnapshots[m_activeBackBufferIndex];
        m_frameAccessSnapshotRollback.pending = true;
        m_backBufferAccessSnapshots[m_activeBackBufferIndex] =
            *backBufferAccess;
    }

    // Dense slot lookup avoids repeatedly scanning all prior imported textures.
    // Mark a handle only after its provisional state was accepted.
    std::array<uint32, 4096> publishedGenerations{};
    const auto publishExternalTexture =
        [this, &publishedGenerations](const RenderGraphExternalTextureAccess& access)
    {
        if (!access.resource.IsValid() ||
            !access.graphTexture.IsValid() ||
            m_renderResourceRegistry == nullptr ||
            m_renderGraph == nullptr)
        {
            return;
        }
        const auto slot = access.resource.slot;
        const auto& prior = m_frameAccessSnapshotRollback.resourceTextures;
        if (slot < publishedGenerations.size())
        {
            if (publishedGenerations[slot] == access.resource.generation)
                return;
        }
        else if (std::any_of(prior.begin(), prior.end(), [&access](const auto& rollback)
                 { return rollback.resource == access.resource; }))
        {
            return;
        }
        const RenderTextureResourceData* texture =
            m_renderResourceRegistry->ResolveTexture(access.resource);
        if (texture == nullptr || !texture->texture)
        {
            return;
        }
        const RHITextureAccessSnapshot realized =
            m_renderGraph->GetRealizedAccess(access.graphTexture);
        m_frameAccessSnapshotRollback.resourceTextures.push_back(
            {access.resource, texture->accessSnapshot});
        if (!m_renderResourceRegistry->CommitTextureAccessSnapshot(
                access.resource, realized))
        {
            m_frameAccessSnapshotRollback.resourceTextures.pop_back();
            RVX_RENDER_ERROR(
                "SceneRenderer: failed to publish provisional texture access for resource {}:{}",
                access.resource.slot,
                access.resource.generation);
            return;
        }
        if (slot < publishedGenerations.size())
            publishedGenerations[slot] = access.resource.generation;
        m_frameAccessSnapshotRollback.pending = true;
    };
    for (const RenderGraphExternalTextureAccess& access :
         m_frameExternalTextureAccesses)
    {
        publishExternalTexture(access);
    }
    if (m_activeRenderPassResults != nullptr &&
        m_activeRenderPassResults->identity == m_activeRenderPassIdentity)
    {
        for (const RenderGraphExternalTextureAccess& access :
             m_activeRenderPassResults->externalTextureAccesses)
        {
            publishExternalTexture(access);
        }
    }
}

void SceneRenderer::ClearRecordingSubmissionBoundary() noexcept
{
    m_hasRecordingSubmissionBoundary = false;
    m_recordingGraphicsSubmissionBaseline = 0;
    m_recordingSubmissionTracker = nullptr;
    m_directOpaqueRasterReadbackSourceFrameSlot = RVX_INVALID_INDEX;
}

void SceneRenderer::ConfirmProvisionalFrameAccessSnapshots() noexcept
{
    m_frameAccessSnapshotRollback = {};
}

void SceneRenderer::RestoreProvisionalFrameAccessSnapshots() noexcept
{
    if (!m_frameAccessSnapshotRollback.pending)
    {
        return;
    }

    if (m_frameAccessSnapshotRollback.restoreDepth)
    {
        m_depthAccessSnapshot = m_frameAccessSnapshotRollback.depthAccess;
    }
    if (m_frameAccessSnapshotRollback.backBufferIndex <
        m_backBufferAccessSnapshots.size())
    {
        m_backBufferAccessSnapshots[
            m_frameAccessSnapshotRollback.backBufferIndex] =
            m_frameAccessSnapshotRollback.backBufferAccess;
    }
    if (m_renderResourceRegistry != nullptr)
    {
        for (auto it =
                 m_frameAccessSnapshotRollback.resourceTextures.rbegin();
             it != m_frameAccessSnapshotRollback.resourceTextures.rend();
             ++it)
        {
            if (!m_renderResourceRegistry->CommitTextureAccessSnapshot(
                    it->resource, it->access))
            {
                RVX_RENDER_ERROR(
                    "SceneRenderer: failed to restore texture access for resource {}:{}",
                    it->resource.slot,
                    it->resource.generation);
            }
        }
    }
    m_frameAccessSnapshotRollback = {};
}

void SceneRenderer::RetireOwnerSnapshots(
    const GPUCompletionToken& completion)
{
    if (!m_retirementQueue)
    {
        return;
    }
    if (m_gpuDrivenFrameOwner->m_depthGPUCulling)
    {
        m_gpuDrivenFrameOwner->m_depthGPUCulling->RetireOwnerSnapshots(completion, *m_retirementQueue);
    }
    if (m_gpuDrivenFrameOwner->m_opaqueGPUCulling)
    {
        m_gpuDrivenFrameOwner->m_opaqueGPUCulling->RetireOwnerSnapshots(completion, *m_retirementQueue);
    }
    if (m_pipelineCache)
    {
        m_pipelineCache->RetireOwnerSnapshots(
            completion, *m_retirementQueue);
    }
    if (m_materialSystem)
    {
        m_materialSystem->RetireOwnerSnapshots(
            completion, *m_retirementQueue);
    }
    m_rayTracingFrameOwner->RetireOwnerSnapshots(completion, *m_retirementQueue);
    if (FindCompositionPass<RayTracedShadowPass>())
    {
        FindCompositionPass<RayTracedShadowPass>()->RetireOwnerSnapshots(
            completion, *m_retirementQueue);
    }
    if (FindCompositionPass<RayTracedReflectionPass>())
    {
        FindCompositionPass<RayTracedReflectionPass>()->RetireOwnerSnapshots(
            completion, *m_retirementQueue);
    }
}

void SceneRenderer::MarkAcceptedFramePresented(
    bool externalQualificationAccepted, bool terminalTimingBound)
{
    // The last measured slot is already draining, so checking only whether
    // the next frame needs Graphics timing would miss this failure.
    if (!terminalTimingBound && m_qualityPerformanceSession.RequiresFrameTelemetry(
            m_lastAttemptedRenderExecutionReceipt.frameIdentity))
    {
        m_qualityPerformanceSession.RejectAdmission(
            RenderQualityPerformanceFailure::QueryReadbackFailed,
            "No Graphics terminal timing was bound to the sampled frame.");
    }
    FinalizeFramePresentation(true, externalQualificationAccepted);
}

void SceneRenderer::DiscardUnpresentedFrame()
{
    FinalizeFramePresentation(false, false);
}

void SceneRenderer::FinalizeFramePresentation(
    bool presentationAccepted, bool externalQualificationAccepted)
{
    const uint64 presentedFrameSequence =
        m_renderScene.GetAcceptedHeader().sequence;
    const RenderViewIdentity presentedViewIdentity =
        m_renderScene.GetView().identity;

    const bool hybridRayTracingReceiptMatches =
        !m_hybridRayTracingFramePlan.has_value() ||
        (m_hybridRayTracingExecutionReceipt.has_value() &&
         m_hybridRayTracingExecutionReceipt->IsExecutionSuccessfulFor(
             *m_hybridRayTracingFramePlan) &&
         m_pendingRenderExecutionReceipt.has_value() &&
         m_pendingRenderExecutionReceipt->hybridRayTracing.available &&
         m_pendingRenderExecutionReceipt->hybridRayTracing
                 .planIdentityHash ==
             m_hybridRayTracingFramePlan->GetIdentityHash() &&
         m_pendingRenderExecutionReceipt->hybridRayTracing
             .submissionAccepted);
    const bool receiptMatches = presentationAccepted && externalQualificationAccepted &&
        m_pendingRenderExecutionReceipt.has_value() &&
        m_pendingRenderExecutionReceipt->executionSucceeded &&
        !m_pendingRenderExecutionReceipt->presented &&
        m_pendingRenderExecutionReceipt->frameIdentity == m_renderScene.GetViewFamily().identity &&
        m_pendingRenderExecutionReceipt->frameIdentity.frameSequence == presentedFrameSequence &&
        m_pendingRenderExecutionReceipt->viewIdentity ==
            presentedViewIdentity &&
        hybridRayTracingReceiptMatches;
    const bool temporalPresentationStateMatches =
        m_activeViewHistoryCandidate.has_value() &&
        m_pendingTemporalPresentationState.has_value() &&
        m_pendingTemporalPresentationState->historyIdentity ==
            *m_activeViewHistoryCandidate &&
        m_pendingTemporalPresentationState->historyIdentity.view ==
            presentedViewIdentity;
    const std::optional<PendingTemporalPresentationState>
        presentedTemporalCandidate = m_pendingTemporalPresentationState;

    const bool rayTracedReflectionHistoryRequired =
        m_hybridRayTracingFramePlan.has_value() &&
        m_hybridRayTracingFramePlan->GetReflectionRoute() ==
            HybridRayTracingReflectionRoute::RayTraced;
    const RenderHistoryParticipants required =
        m_defaultRenderComposition
            ? m_defaultRenderComposition->GetHistoryParticipants(
                  rayTracedReflectionHistoryRequired)
            : RenderHistoryParticipants{.rayTracedReflection =
                                            rayTracedReflectionHistoryRequired};
    // Apply-only consumers have neither an execution receipt nor graph-owned
    // histories. A supplied receipt must match even when no effect ran.
    const bool attemptedThisFrame =
        m_lastAttemptedRenderExecutionReceipt.frameIdentity.frameSequence == presentedFrameSequence &&
        presentedFrameSequence != 0;
    const bool applyOnly = !m_pendingRenderExecutionReceipt && !attemptedThisFrame &&
                           !required.Any() && !m_hybridRayTracingFramePlan;
    const bool coordinatorCanCommit =
        presentationAccepted && externalQualificationAccepted && temporalPresentationStateMatches &&
        m_viewHistoryCoordinator && m_activeViewHistoryCandidate.has_value() &&
        (applyOnly || receiptMatches) &&
        m_viewHistoryCoordinator->CanCommitPresented(*m_activeViewHistoryCandidate);
    const bool allParticipantsCanCommit = coordinatorCanCommit &&
        (applyOnly || required.MatchesIndirectWork(*m_pendingRenderExecutionReceipt)) &&
        (!required.Any() || (m_defaultRenderComposition &&
         m_defaultRenderComposition->CanCommitPresentedHistory(
             required, *m_activeViewHistoryCandidate)));

    // Validate the exact publishable receipt before any history owner can
    // advance. An execution-only receipt may be valid while the presentation
    // would be missing an exposure, TAA or Hybrid acknowledgement.
    std::optional<RenderExecutionReceipt> presentedReceipt;
    std::optional<HybridRayTracingExecutionReceipt> presentedHybrid;
    if (coordinatorCanCommit && allParticipantsCanCommit && receiptMatches)
    {
        auto& candidate = presentedReceipt.emplace(*m_pendingRenderExecutionReceipt);
        bool ready = m_defaultRenderComposition
            ? m_defaultRenderComposition->ProjectPresentedHistory(
                  required, *m_activeViewHistoryCandidate, candidate)
            : candidate.postProcess.IsEmpty() && candidate.ambientOcclusion.IsEmpty();
        if (m_hybridRayTracingFramePlan)
        {
            auto observation = m_pendingHybridRayTracingObservation;
            observation.presentationQualified = true;
            presentedHybrid = HybridRayTracingExecutionReceipt::FromPlan(
                *m_hybridRayTracingFramePlan, observation);
            ready = ready && presentedHybrid->IsPresentationQualifiedFor(*m_hybridRayTracingFramePlan);
            candidate.hybridRayTracing.presentationQualified = true;
            candidate.hybridRayTracing.succeeded = true;
        }
        candidate.presented = true;
        candidate.succeeded = true;
        candidate.diagnostic.clear();
        if (!ready || !candidate.IsStructurallyValid())
            presentedReceipt.reset();
    }

    RenderHistoryParticipants pending = required;
    bool historyCommitted = false;
    if (coordinatorCanCommit && allParticipantsCanCommit && (applyOnly || presentedReceipt))
    {
        historyCommitted = m_viewHistoryCoordinator->CommitPresented(
            *m_activeViewHistoryCandidate);
        if (historyCommitted && pending.Any())
        {
            m_defaultRenderComposition->CommitPresentedHistory(
                pending, *m_activeViewHistoryCandidate);
        }
    }

    if (!historyCommitted && m_viewHistoryCoordinator &&
        m_activeViewHistoryCandidate.has_value())
    {
        m_viewHistoryCoordinator->Abandon(*m_activeViewHistoryCandidate);
    }
    if (pending.Any() && m_defaultRenderComposition)
    {
        m_defaultRenderComposition->AbandonPresentedHistory(
            pending, m_activeViewHistoryCandidate
                ? &*m_activeViewHistoryCandidate : nullptr);
    }

    const bool presentationQualified = historyCommitted && !pending.Any() && presentedReceipt.has_value();
    const bool retainedShadowPresented = m_staticLocalShadows && presentationQualified &&
        m_staticLocalShadows->FinalizePresentation(presentedFrameSequence, true);
    if (m_staticLocalShadows && !presentationQualified)
        m_staticLocalShadows->Discard();
    if (const auto capture = std::move(m_localShadowCapture))
    {
        const auto& s = *capture;
        if (presentationQualified && s.submitted && s.frame == presentedFrameSequence &&
            (!s.atlas.retainedBytes || retainedShadowPresented) &&
            s.request == m_renderScene.GetCaptureRequest().requestId &&
            presentedReceipt->frameIdentity.frameSequence == s.frame)
        {
            const auto& local = s.atlas;
            const auto* device = m_renderContext ? m_renderContext->GetDevice() : nullptr;
            const bool supported = device && device->GetCapabilities().supportsMemoryBudgetQuery;
            const auto memory = supported ? device->GetMemoryStats() : RHIMemoryStats{};
            RVX_RENDER_INFO(
                "RVX_LOCAL_ATLAS frame={} request={} mode={} plan={} generation={} capacity={} pages={} "
                "planned={} layers={} recorded={} reused={} draws={} source={} instance={} bytes={} "
                "charged={} receivers={} submitted=1 presented=1 pool={} memorySupported={} memory={} budget={}",
                s.frame, s.request, s.mode, s.plan, s.atlasGeneration, s.capacity,
                local.expectedPageCount, local.plannedPhysicalLayers, local.realizedPhysicalLayers,
                local.recordedPageCount, local.reusedPageCount, local.casterDrawCount,
                local.reuseSourceFrame, local.atlasResourceInstanceId,
                local.estimatedAllocationBytes, local.retainedBytes, s.receivers ? 1 : 0,
                s.pooledBytes, supported ? 1 : 0, memory.currentUsageBytes, memory.budgetBytes);
        }
    }
    const bool sceneQualified = presentationQualified || (applyOnly && historyCommitted);
    if (presentationAccepted)
    {
        if (sceneQualified)
        {
            m_renderScene.MarkAcceptedFrameRendered();
            // Jitter and wind follow the same accepted view as object motion,
            // including a direct Apply/Present without any execution receipt.
            m_presentedTemporalPresentationState = presentedTemporalCandidate;
        }
        else
            m_renderScene.MarkPhysicalPresentationRejected();
    }
    if (presentationAccepted && (!historyCommitted || pending.Any()))
    {
        // Preserve correctness if a lifecycle caller violates the accepted /
        // presented pairing or either exact-candidate preflight fails. The
        // next accepted view starts fresh rather than reusing a partially
        // qualified temporal state.
        m_pendingTemporalHistoryReset = true;
        if (m_viewHistoryCoordinator)
        {
            m_viewHistoryCoordinator->RequestReset(
                RenderHistoryResetReason::ExplicitDiscontinuity);
        }
        RVX_RENDER_ERROR(
            "SceneRenderer: presented frame failed temporal history preflight or commit");
    }
    else if (m_viewHistoryCoordinator)
    {
        // A queued reset remains observable until the candidate carrying it
        // actually presents. Failed or abandoned candidates leave it pending.
        m_pendingTemporalHistoryReset =
            m_viewHistoryCoordinator->HasPendingReset();
    }
    if (m_hybridRayTracingFramePlan)
    {
        m_pendingHybridRayTracingObservation.presentationQualified = presentationQualified;
        m_hybridRayTracingExecutionReceipt = presentationQualified
            ? std::move(*presentedHybrid)
            : HybridRayTracingExecutionReceipt::FromPlan(
                  *m_hybridRayTracingFramePlan, m_pendingHybridRayTracingObservation);
    }

    m_activeViewHistoryCandidate.reset();
    m_activeViewHistoryAvailability.reset();
    m_pendingTemporalPresentationState.reset();

    if (presentationQualified &&
        m_environmentIBLStats.localIrradianceExecutedFrame == presentedFrameSequence)
    {
        m_environmentIBLStats.localIrradiancePresentedFrame = presentedFrameSequence;
    }
    const bool reflectionMatchesPresentation = presentationQualified &&
        m_pendingReflectionDiagnostics.has_value() &&
        m_pendingReflectionDiagnostics->graphExecutionFinalized &&
        m_pendingReflectionDiagnostics->frameSequence ==
            presentedFrameSequence &&
        m_pendingReflectionDiagnostics->reflectionPlanIdentity != 0 &&
        m_pendingReflectionDiagnostics->lightingPlanIdentity != 0;
    if (m_ambientOcclusionProbeSubmissionAccepted &&
        (presentationAccepted || !m_ambientOcclusionProbePresented) &&
        (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasAmbientOcclusion()))
    {
        const bool probeMatchesPresentation =
            presentationQualified && presentedTemporalCandidate.has_value() &&
            m_ambientOcclusionProbeHistoryIdentity.has_value() &&
            *m_ambientOcclusionProbeHistoryIdentity ==
                presentedTemporalCandidate->historyIdentity;
        if (probeMatchesPresentation)
        {
            m_ambientOcclusionProbePresented = true;
            m_ambientOcclusionProbeAbandoned = false;
        }
        else
        {
            m_defaultRenderComposition->AmbientOcclusionAbandonQualificationProbe();
            m_ambientOcclusionProbePresented = false;
            m_ambientOcclusionProbeAbandoned = true;
        }
    }
    if (m_exposureProbeCompletion &&
        !(m_exposureProbePresented &&
          m_exposureProbeSourceExecutionReceipt.has_value()))
    {
        const bool exposureProbeMatchesPresentation =
            presentationQualified && presentedTemporalCandidate.has_value() &&
            m_exposureProbeHistoryIdentity.has_value() &&
            *m_exposureProbeHistoryIdentity ==
                presentedTemporalCandidate->historyIdentity;
        if (exposureProbeMatchesPresentation)
        {
            m_exposureProbePresented = true;
        }
        else
        {
            if (GetPostProcessStack())
            {
                GetPostProcessStack()->GetExposureController()
                    .CancelQualificationProbe();
            }
            m_exposureProbeCompletion.reset();
            m_exposureProbeHistoryIdentity.reset();
            m_exposureProbeSourceExecutionReceipt.reset();
            m_exposureProbePresented = false;
        }
    }
    if (m_toonOutlineProbeSubmissionAccepted &&
        (presentationAccepted || !m_toonOutlineProbePresented) &&
        FindPostProcessEffect<ScreenSpaceOutlinePass>() != nullptr)
    {
        const auto pendingIdentity =
            FindPostProcessEffect<ScreenSpaceOutlinePass>()
                ->GetPendingQualificationProbeIdentity();
        const bool probeMatchesPresentation =
            presentationQualified &&
            presentedTemporalCandidate.has_value() &&
            pendingIdentity.has_value() &&
            pendingIdentity->historyIdentity ==
                presentedTemporalCandidate->historyIdentity &&
            pendingIdentity->frameIndex == presentedFrameSequence;
        if (probeMatchesPresentation &&
            FindPostProcessEffect<ScreenSpaceOutlinePass>()
                ->MarkQualificationProbePresented(*pendingIdentity))
        {
            m_toonOutlineProbePresented = true;
            m_toonOutlineProbeAbandoned = false;
        }
        else
        {
            FindPostProcessEffect<ScreenSpaceOutlinePass>()->AbandonQualificationProbe();
            m_toonOutlineProbePresented = false;
            m_toonOutlineProbeAbandoned = true;
        }
    }
    if (m_reflectionProbeSubmissionAccepted &&
        (presentationAccepted || !m_reflectionProbePresented) &&
        (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasReflection()))
    {
        const auto pendingIdentity =
            m_defaultRenderComposition->ReflectionGetPendingSSRQualificationProbeIdentity();
        const bool probeMatchesPresentation = presentationQualified &&
            pendingIdentity.has_value() && pendingIdentity->IsValid() &&
            m_hiZReflectionProbeBinding.IsBound() &&
            m_reflectionProbeSourceExecutionReceipt.has_value() &&
            m_reflectionProbeSourceDiagnostics.has_value() &&
            pendingIdentity->frameIdentity.frameSequence ==
                presentedFrameSequence &&
            pendingIdentity->viewIdentity == presentedViewIdentity &&
            pendingIdentity->frameIdentity ==
                m_hiZReflectionProbeBinding.frameIdentity &&
            pendingIdentity->viewIdentity ==
                m_hiZReflectionProbeBinding.viewIdentity &&
            pendingIdentity->reflectionPlanIdentity ==
                m_hiZReflectionProbeBinding.reflectionPlanIdentity &&
            pendingIdentity->lightingPlanIdentity ==
                m_hiZReflectionProbeBinding.lightingPlanIdentity &&
            pendingIdentity->configurationIdentity ==
                m_hiZReflectionProbeBinding.configurationIdentity &&
            pendingIdentity->pipelineIdentity ==
                m_hiZReflectionProbeBinding.pipelineIdentity &&
            pendingIdentity->depthPyramidIdentity ==
                m_hiZReflectionProbeBinding.depthPyramidIdentity &&
            pendingIdentity->reflectionSurfaceIdentity ==
                m_hiZReflectionProbeBinding.reflectionSurfaceIdentity &&
            pendingIdentity->exposureStateContentHash ==
                m_hiZReflectionProbeBinding.exposureStateContentHash &&
            m_reflectionProbeSourceExecutionReceipt->frameIdentity ==
                pendingIdentity->frameIdentity &&
            m_reflectionProbeSourceExecutionReceipt->viewIdentity ==
                pendingIdentity->viewIdentity &&
            m_reflectionProbeSourceDiagnostics->reflectionPlanIdentity ==
                pendingIdentity->reflectionPlanIdentity &&
            m_reflectionProbeSourceDiagnostics->lightingPlanIdentity ==
                pendingIdentity->lightingPlanIdentity &&
            m_reflectionProbeSourceDiagnostics->configurationIdentity ==
                pendingIdentity->configurationIdentity &&
            m_reflectionProbeSourceDiagnostics->pipelineIdentity ==
                pendingIdentity->pipelineIdentity &&
            m_reflectionProbeSourceDiagnostics->depthPyramidIdentity ==
                pendingIdentity->depthPyramidIdentity;
        if (probeMatchesPresentation &&
            m_defaultRenderComposition->ReflectionMarkSSRQualificationProbePresented(
                *pendingIdentity))
        {
            m_reflectionProbePresented = true;
            m_reflectionProbeAbandoned = false;
        }
        else
        {
            m_defaultRenderComposition->ReflectionAbandonSSRQualificationProbe();
            m_reflectionProbePresented = false;
            m_reflectionProbeAbandoned = true;
        }
    }
    if (m_defaultRenderComposition && m_defaultRenderComposition->GetDiffuseGI())
        m_defaultRenderComposition->GetDiffuseGI()->NotifySurfacePresented(
            presentedFrameSequence, presentedViewIdentity, presentationQualified);
    if (auto* transparent = FindCompositionPass<TransparentPass>())
        transparent->CommitTemporalHistoryAfterPresent(
            presentedFrameSequence, presentedViewIdentity, presentationQualified);
    if (presentationQualified)
    {
        auto& presented = *presentedReceipt;
        m_completedRenderExecutionReceipt = presented;
        if (reflectionMatchesPresentation)
        {
            m_completedReflectionDiagnostics = *m_pendingReflectionDiagnostics;
            m_completedReflectionDiagnostics.available = true;
        }
        else
        {
            m_completedReflectionDiagnostics = {};
        }
        m_frameDiagnostics.reflection = m_completedReflectionDiagnostics;
        m_toolDiagnosticsSnapshot.frame.reflection = m_completedReflectionDiagnostics;
        if (m_reflectionProbeSubmissionAccepted &&
            m_reflectionProbePresented &&
            m_reflectionProbeSourceDiagnostics.has_value() &&
            m_reflectionProbeSourceDiagnostics->frameSequence ==
                m_completedRenderExecutionReceipt.frameIdentity.frameSequence &&
            m_completedReflectionDiagnostics.frameSequence ==
                m_completedRenderExecutionReceipt.frameIdentity.frameSequence)
        {
            // Freeze the completed source pair before later frames can
            // replace the ordinary presentation diagnostics.
            m_reflectionProbeSourceExecutionReceipt =
                m_completedRenderExecutionReceipt;
            m_reflectionProbeSourceDiagnostics =
                m_completedReflectionDiagnostics;
        }
        else if (m_reflectionProbeSubmissionAccepted &&
                 (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasReflection()))
        {
            m_defaultRenderComposition->ReflectionAbandonSSRQualificationProbe();
            m_reflectionProbePresented = false;
            m_reflectionProbeAbandoned = true;
        }
        if (m_exposureProbeCompletion && m_exposureProbePresented &&
            m_exposureProbeHistoryIdentity.has_value() &&
            presentedTemporalCandidate.has_value() &&
            *m_exposureProbeHistoryIdentity ==
                presentedTemporalCandidate->historyIdentity)
        {
            m_exposureProbeSourceExecutionReceipt =
                m_completedRenderExecutionReceipt;
        }
        if (m_ambientOcclusionProbeSubmissionAccepted &&
            m_ambientOcclusionProbePresented &&
            m_ambientOcclusionProbeHistoryIdentity.has_value() &&
            presentedTemporalCandidate.has_value() &&
            *m_ambientOcclusionProbeHistoryIdentity ==
                presentedTemporalCandidate->historyIdentity)
        {
            m_ambientOcclusionProbeSourceExecutionReceipt =
                m_completedRenderExecutionReceipt;
        }
        if (m_toonOutlineProbeSubmissionAccepted &&
            m_toonOutlineProbePresented &&
            FindPostProcessEffect<ScreenSpaceOutlinePass>() != nullptr)
        {
            const auto pendingIdentity =
                FindPostProcessEffect<ScreenSpaceOutlinePass>()
                    ->GetPendingQualificationProbeIdentity();
            if (pendingIdentity.has_value() &&
                presentedTemporalCandidate.has_value() &&
                pendingIdentity->historyIdentity ==
                    presentedTemporalCandidate->historyIdentity &&
                m_completedRenderExecutionReceipt.toonOutline
                    .qualificationRequested)
            {
                m_toonOutlineProbeSourceExecutionReceipt =
                    m_completedRenderExecutionReceipt;
            }
            else
            {
                FindPostProcessEffect<ScreenSpaceOutlinePass>()
                    ->AbandonQualificationProbe();
                m_toonOutlineProbePresented = false;
                m_toonOutlineProbeAbandoned = true;
            }
        }
        m_lastAttemptedRenderExecutionReceipt = std::move(presented);
    }
    else if (m_pendingRenderExecutionReceipt || (presentationAccepted && attemptedThisFrame))
    {
        RenderExecutionReceipt rejected =
            m_pendingRenderExecutionReceipt.has_value()
                ? *m_pendingRenderExecutionReceipt
                : m_lastAttemptedRenderExecutionReceipt;
        // Preserve any abandon diagnostics without publishing this candidate.
        if (m_pendingRenderExecutionReceipt && m_defaultRenderComposition)
        {
            if (m_defaultRenderComposition->HasPostProcessPipeline())
                rejected.postProcess = m_defaultRenderComposition->PostProcessGetLastExecutionReceipt();
            if (m_defaultRenderComposition->HasAmbientOcclusion())
            {
                auto ao = m_defaultRenderComposition->AmbientOcclusionGetLastExecutionReceipt();
                ao.lightingConsumerExecuted = rejected.ambientOcclusion.lightingConsumerExecuted;
                ao.lightingAOFieldContentHash = rejected.ambientOcclusion.lightingAOFieldContentHash;
                rejected.ambientOcclusion = std::move(ao);
            }
        }
        rejected.presented = false;
        rejected.succeeded = false;
        if (rejected.hybridRayTracing.available)
        {
            rejected.hybridRayTracing.presentationQualified = false;
            rejected.hybridRayTracing.succeeded = false;
        }
        if (!presentationAccepted)
        {
            rejected.diagnostic = "Swap chain did not accept the submitted frame for presentation";
        }
        else
        {
            rejected.diagnostic = !receiptMatches
                ? "Presented frame did not qualify for a completed render execution receipt"
                : !historyCommitted
                    ? "Presented frame failed temporal history qualification"
                    : "Presented frame failed history participant qualification";
        }
        if (m_reflectionProbeSubmissionAccepted &&
            (presentationAccepted || !m_reflectionProbePresented) &&
            (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasReflection()))
        {
            m_defaultRenderComposition->ReflectionAbandonSSRQualificationProbe();
            m_reflectionProbePresented = false;
            m_reflectionProbeAbandoned = true;
        }
        m_lastAttemptedRenderExecutionReceipt = std::move(rejected);
    }
    const QualificationCaptureDiagnostics& captureDiagnostics =
        m_qualificationCaptureBridge.GetDiagnostics();
    if (captureDiagnostics.state == QualificationCaptureState::PendingCompletion &&
        captureDiagnostics.identity.frameIdentity.frameSequence == presentedFrameSequence)
    {
        if (!m_qualificationCaptureBridge.FinalizePresentedReceipt(
                m_lastAttemptedRenderExecutionReceipt))
        {
            // The copy resources remain completion-owned. RejectPending only
            // marks the pending owner; it releases no GPU-visible resource
            // until the exact graphics token reaches completion.
            m_qualificationCaptureBridge.RejectPending();
            RVX_RENDER_WARN(
                "SceneRenderer: RenderQuality qualification capture rejected final presentation receipt");
        }
    }
    m_pendingRenderExecutionReceipt.reset();
    m_pendingReflectionDiagnostics.reset();
    m_frameDiagnostics.attemptedExecutionReceipt =
        m_lastAttemptedRenderExecutionReceipt;
    m_frameDiagnostics.presentedExecutionReceipt =
        m_completedRenderExecutionReceipt;
    MatchDiffuseGIPresentation(m_frameDiagnostics, m_renderScene);
    m_toolDiagnosticsSnapshot.frame.attemptedExecutionReceipt =
        m_lastAttemptedRenderExecutionReceipt;
    m_toolDiagnosticsSnapshot.frame.presentedExecutionReceipt =
        m_completedRenderExecutionReceipt;
    MatchDiffuseGIPresentation(m_toolDiagnosticsSnapshot.frame, m_renderScene);

    if (presentationAccepted)
    {
        FreezeMutationEvidenceForPresentedFrame(sceneQualified);
    }
    if (m_qualityPerformanceSession.RequiresFrameTelemetry(
            m_lastAttemptedRenderExecutionReceipt.frameIdentity))
    {
        RenderQualityPerformanceFrameTelemetry telemetry;
        static_cast<void>(CollectRenderQualityPerformanceTelemetry(
            m_lastAttemptedRenderExecutionReceipt.frameIdentity, telemetry));
        if (!m_qualityPerformanceSession.MarkFramePresented(
                m_lastAttemptedRenderExecutionReceipt, telemetry))
        {
            RVX_RENDER_WARN(
                "SceneRenderer: GFX24 performance session rejected same-frame presentation telemetry");
        }
    }
    if (presentationAccepted)
    {
        FreezePresentedMaterialBindingsForPresentedFrame();
    }
}

void SceneRenderer::SetSurfaceCompatibilityKey(uint64 key) noexcept
{
    m_renderScene.SetSurfaceCompatibilityKey(key);
}

const GPUScenePublicationStats&
SceneRenderer::GetGPUScenePublicationStats() const noexcept
{
    static const GPUScenePublicationStats unavailableStats{};
    return m_gpuSceneUpdate ? m_gpuSceneUpdate->GetStats() : unavailableStats;
}

const GPUSceneUploadDiagnostics&
SceneRenderer::GetGPUSceneUploadDiagnostics() const noexcept
{
    static const GPUSceneUploadDiagnostics unavailableDiagnostics{};
    return m_gpuSceneUploader
        ? m_gpuSceneUploader->GetDiagnostics()
        : unavailableDiagnostics;
}

GPUSceneBudgetDiagnostics SceneRenderer::GetGPUSceneBudgetDiagnostics() const noexcept
{
    return m_gpuSceneUploader ? m_gpuSceneUploader->GetBudgetDiagnostics() : GPUSceneBudgetDiagnostics{};
}

bool SceneRenderer::HasPendingGPUSceneBudgetCompletion() const noexcept
{
    return m_gpuSceneUploader && m_gpuSceneUploader->HasPendingBudgetCompletion();
}

void SceneRenderer::PollGPUSceneBudgetCompletions() noexcept
{
    if (m_gpuSceneUploader)
        m_gpuSceneUploader->PollBudgetCompletions();
}

GPUSceneDiagnostics SceneRenderer::GetGPUSceneDiagnostics() const noexcept
{
    GPUSceneDiagnostics diagnostics;
    diagnostics.informationalOnly = true;
    if (m_gpuSceneUpdate)
    {
        diagnostics = m_gpuSceneUpdate->GetDiagnostics();
        const GPUScenePublicationStats& publication = m_gpuSceneUpdate->GetStats();
        diagnostics.available = true;
        diagnostics.publicationAttempted = publication.attempted;
        diagnostics.publicationCandidate =
            publication.candidateObjectCount != 0 ||
            (diagnostics.publicationAttempted &&
             publication.excludedObjectCount == 0 &&
             publication.excludedDrawCount == 0);
        diagnostics.publicationPublished = publication.attempted &&
            publication.complete &&
            publication.failureReason == GPUScenePublicationFailureReason::None &&
            publication.committedSourceSequence == publication.sourceSequence;
        diagnostics.publicationFailed =
            publication.failureReason != GPUScenePublicationFailureReason::None;
        diagnostics.publicationComplete = publication.complete;
        diagnostics.publicationFailureReason = publication.failureReason;
        diagnostics.attemptedObjectCount = publication.attemptedObjectCount;
        diagnostics.attemptedDrawCount = publication.attemptedDrawCount;
        diagnostics.attemptedMaterialBindingCount =
            publication.attemptedMaterialBindingCount;
        diagnostics.candidateObjectCount = publication.candidateObjectCount;
        diagnostics.candidateDrawCount = publication.candidateDrawCount;
        diagnostics.candidateMaterialBindingCount =
            publication.candidateMaterialBindingCount;
        diagnostics.publishedObjectCount = publication.publishedObjectCount;
        diagnostics.publishedDrawCount = publication.publishedDrawCount;
        diagnostics.publishedMaterialBindingCount =
            publication.publishedMaterialBindingCount;
        diagnostics.excludedMaterialBindingCount =
            publication.excludedMaterialBindingCount;
        diagnostics.renderClassificationParity =
            m_sceneDrawPreparation->IsClassificationValid(m_preparedSceneDraws->classification) &&
            publication.HasRenderClassificationParity(
                m_preparedSceneDraws->classification.stats.sceneObjectCount,
                m_preparedSceneDraws->classification.stats.classifiedPacketCount,
                m_preparedSceneDraws->classification.stats.materialBindingCount);
        diagnostics.addCount = publication.addCount;
        diagnostics.updateCount = publication.updateCount;
        diagnostics.removeCount = publication.removeCount;
        diagnostics.noOpCount = publication.noOpCount;
        diagnostics.committedVersion = publication.committedVersion;
    }

    if (m_gpuSceneUploader)
    {
        const GPUSceneUploadDiagnostics& upload =
            m_gpuSceneUploader->GetDiagnostics();
        diagnostics.available = true;
        diagnostics.residentVersion = upload.residentVersion;
        diagnostics.safeReclaimVersion = upload.safeReclaimVersion;
        diagnostics.gpuAllocationBytes = upload.gpuAllocationBytes;
        diagnostics.budget = m_gpuSceneUploader->GetBudgetDiagnostics();
        diagnostics.cumulativeUploadBytes = upload.cumulativeUploadBytes;
        diagnostics.peakFrameUploadBytes = upload.peakFrameUploadBytes;
        diagnostics.cumulativeUploadRangeCount = upload.cumulativeUploadRangeCount;
        diagnostics.currentBufferSetCount = upload.bufferSetCount;
        diagnostics.peakBufferSetCount = upload.peakBufferSetCount;
        diagnostics.pendingBufferSetCount = upload.pendingSetCount;
        diagnostics.inFlightBufferSetCount = upload.inFlightSetCount;
        diagnostics.unusableBufferSetCount = upload.unusableSetCount;
        diagnostics.uploadFailureReason = upload.failureReason;
        if (m_submissionQualifiedFrameDiagnostics)
        {
            diagnostics.frameUploadBytes = upload.frameUploadBytes;
            diagnostics.frameUploadRangeCount = upload.frameUploadRangeCount;
            diagnostics.fullUpload = upload.fullUpload;
            diagnostics.uploadWork = upload.uploadWork;
        }
        for (uint32 tableIndex = 0;
             tableIndex < GPU_SCENE_DIAGNOSTICS_TABLE_COUNT;
             ++tableIndex)
        {
            GPUSceneTableDiagnostics& target = diagnostics.tables[tableIndex];
            const GPUSceneTableDiagnostics& source = upload.tables[tableIndex];
            target.residentCapacity = source.residentCapacity;
            target.stride = source.stride != 0 ? source.stride : target.stride;
            target.residentBytes = source.residentBytes;
            target.cumulativeUploadBytes = source.cumulativeUploadBytes;
            target.peakFrameUploadBytes = source.peakFrameUploadBytes;
            target.cumulativeUploadRangeCount = source.cumulativeUploadRangeCount;
            target.resident = source.resident;
            if (m_submissionQualifiedFrameDiagnostics)
            {
                target.frameUploadBytes = source.frameUploadBytes;
                target.frameUploadRangeCount = source.frameUploadRangeCount;
                target.fullUpload = source.fullUpload;
                target.uploadWork = source.uploadWork;
            }
        }
    }

    // This is a projection of an already selected plan, never an input back
    // into the resolver.  It keeps evidence aligned with the frozen frame.
    if (m_renderPolicyDiagnostics.planAvailable)
    {
        diagnostics.requiredResidentVersion =
            m_renderPolicyDiagnostics.selectedPlan.viewPolicy.requiredResidentVersion;
    }
    diagnostics.leaseVersion = m_renderPolicyDiagnostics.gpuSceneLeaseVersion;
    diagnostics.timing.cpuPlanTimingAvailable =
        m_renderPolicyDiagnostics.measurement.planCpuTimingAvailable;
    diagnostics.timing.cpuSubmissionTimingAvailable =
        m_renderPolicyDiagnostics.measurement.submissionCpuTimingAvailable;
    diagnostics.timing.cpuPlanMilliseconds = static_cast<float64>(
        m_renderPolicyDiagnostics.measurement.planCpuNanoseconds) / 1000000.0;
    diagnostics.timing.cpuSubmissionMilliseconds = static_cast<float64>(
        m_renderPolicyDiagnostics.measurement.submissionCpuNanoseconds) / 1000000.0;
    diagnostics.timing.nonGating = true;
    diagnostics.timing.usedForAutoDecision = false;
    return diagnostics;
}

void SceneRenderer::SynchronizeGPUSceneUploader() noexcept
{
    if (!m_gpuSceneUploader || !m_gpuSceneUpdate)
    {
        return;
    }

    m_gpuSceneUploader->Observe(
        m_gpuSceneUpdate->GetCommittedMirrorForUpload(),
        m_gpuSceneUpdate->GetLastChangeSetForUpload());
}

void SceneRenderer::ReclaimGPUSceneRetiredRows() noexcept
{
    if (!m_gpuSceneUploader || !m_gpuSceneUpdate)
    {
        return;
    }

    const uint64 safeVersion = m_gpuSceneUploader->PollSafeReclaimVersion();
    if (safeVersion != 0)
    {
        if (m_gpuSceneUpdate->ReclaimRetiredThrough(safeVersion))
        {
            m_gpuSceneUploader->ConfirmReclaimedThrough(safeVersion);
        }
    }
}

void SceneRenderer::ClearGPUScene()
{
    if (m_gpuSceneUpdate)
    {
        m_gpuSceneUpdate->Clear();
        SynchronizeGPUSceneUploader();
        m_lastGPUSceneResourceContentRevision = 0;
        m_forceFullGPUScenePublication = false;
    }
}

void SceneRenderer::ResolveRenderTargetExtent(uint32& width, uint32& height) const
{
    width = 1280;
    height = 720;

    if (m_externalRenderTarget.IsValid())
    {
        width = m_externalRenderTarget.colorTarget->GetWidth();
        height = m_externalRenderTarget.colorTarget->GetHeight();
    }
    else if (m_renderContext && m_renderContext->GetSwapChain())
    {
        width = m_renderContext->GetSwapChain()->GetWidth();
        height = m_renderContext->GetSwapChain()->GetHeight();
    }
}

const std::vector<uint32_t>& SceneRenderer::GetVisibleObjectIndices() const
{
    return m_preparedSceneDraws->visibleObjectIndices;
}

const std::vector<RenderDrawItem>& SceneRenderer::GetOpaqueDrawItems() const
{
    return m_preparedSceneDraws->opaqueDrawItems;
}

const std::vector<RenderDrawItem>& SceneRenderer::GetMaskedDrawItems() const
{
    return m_preparedSceneDraws->maskedDrawItems;
}

const std::vector<RenderDrawItem>& SceneRenderer::GetTransparentDrawItems() const
{
    return m_preparedSceneDraws->transparentDrawItems;
}

const SceneMeshPassPreparation& SceneRenderer::GetMeshPassPreparation() const
{
    return m_preparedSceneDraws->GetMeshPassPreparation();
}

const RenderSceneDrawClassification& SceneRenderer::GetSceneDrawClassification() const
{
    return m_preparedSceneDraws->classification;
}

const RenderViewDrawPlan& SceneRenderer::GetRenderDrawPlan() const
{
    return m_preparedSceneDraws->drawPlan;
}

RenderDrawPlanBuildCode SceneRenderer::GetRenderDrawPlanBuildCode() const noexcept
{
    return m_preparedSceneDraws->drawPlanBuildCode;
}

void SceneRenderer::BuildMaterialDrawLists()
{
    const GPUCullingConfig config = GetGPUDrivenCullingConfig();
    SceneDrawPreparationInput input{m_renderScene};
    input.resources = m_renderResourceRegistry;
    input.materials = m_materialSystem.get();
    input.cameraPosition = m_viewData.cameraPosition;
    input.cameraForward = m_viewData.cameraForward;
    input.visibility.enableDistanceCulling = config.enableDistanceCulling;
    input.visibility.maxDrawDistance = config.maxDrawDistance;
    input.vegetationWindBoundsPadding = m_viewData.HasVegetationWind()
        ? RVX_NATURE_MAX_WIND_OFFSET_METERS : 0.0f;
    input.natureAttributeFlags = m_viewData.natureAttributeFlags;
    input.occlusionRequested =
        (m_gpuDrivenFrameOwner->m_depthGPUCulling && m_gpuDrivenFrameOwner->m_depthGPUCulling->WasOcclusionRequested()) ||
        (m_gpuDrivenFrameOwner->m_opaqueGPUCulling && m_gpuDrivenFrameOwner->m_opaqueGPUCulling->WasOcclusionRequested());
    m_preparedSceneDraws = m_sceneDrawPreparation->Prepare(input);
    m_viewData.renderVisibility = m_preparedSceneDraws->hasPreparedVisibility
        ? &m_preparedSceneDraws->visibility : nullptr;
    // Both construction and static reissue validate the complete plan before
    // publishing this immutable snapshot. Consume their result in this scope.
    m_viewData.renderDrawPlan = m_preparedSceneDraws->drawPlanBuildCode == RenderDrawPlanBuildCode::Built
        ? &m_preparedSceneDraws->drawPlan : nullptr;
    m_viewData.meshPassPreparation = nullptr;
}


void SceneRenderer::ClearPreparedDrawState() noexcept
{
    m_preparedSceneDraws = m_sceneDrawPreparation->BeginNextFrame();
    m_viewData.renderVisibility = nullptr;
    m_viewData.renderDrawPlan = nullptr;
    m_viewData.meshPassPreparation = nullptr;
}




void SceneRenderer::InvalidateRenderFramePlan()
{
    m_instanceBatchCache->m_priorDirect = {};
    m_renderPolicyDiagnostics = {};
    m_viewData.renderFrameExecutionPlan = nullptr;
    m_viewData.renderDrawPlan = nullptr;
    m_viewData.meshPassPreparation = nullptr;
    m_viewData.instanceBatchPlans = nullptr;
    m_viewData.renderFrameExecutionReport = nullptr;
    m_viewData.renderVisibility = nullptr;
    m_preparedSceneDraws.reset();
    m_preparedSceneDraws = m_sceneDrawPreparation->InvalidateDrawPlan();
    m_frameDiagnostics.policy = {};
    m_gpuDrivenCullingEnabled = false;
    m_gpuDrivenPolicyDecision = {};
    m_gpuDrivenPolicyDecision.requestedMode = m_gpuDrivenCullingMode;
}

void SceneRenderer::CompileRenderFramePlan()
{
    const ScopedRenderSetupMeasurement measure("Policy.CompileFrame");
    m_renderPolicyDiagnostics = {};
    m_gpuDrivenFrameOwner->AdoptPlannedTier(nullptr);
    m_viewData.renderFrameExecutionPlan = nullptr;
    m_viewData.renderDrawPlan = nullptr;
    m_viewData.meshPassPreparation = nullptr;
    m_viewData.instanceBatchPlans = nullptr;
    m_viewData.renderFrameExecutionReport = nullptr;

    FramePolicyInput input;
    input.request.frameSequence = m_renderScene.GetAcceptedHeader().sequence;
    input.request.gpuDrivenMode = m_gpuDrivenCullingMode;
    input.viewOrdinal = 0;
    input.instancingMode = m_renderScene.GetSettings().instancingMode;
    m_renderPolicyDiagnostics.requestAvailable = true;
    m_renderPolicyDiagnostics.request = input.request;

    const IRHIDevice* device = m_renderContext
        ? m_renderContext->GetDevice()
        : m_featureReportDeviceForTesting;
    if (device)
    {
        const RHICapabilities& capabilities = device->GetCapabilities();
        input.capabilities.backend = device->GetBackendType();
        input.capabilities.supportsComputeVisibility =
            capabilities.supportsComputePipeline;
        input.capabilities.indexedIndirectExecution =
            capabilities.indexedIndirectExecution;
        input.capabilities.supportsFixedCountIndirect =
            capabilities.indexedIndirectExecution.supportsFixedCount;
        input.capabilities.supportsIndirectDrawCount =
            capabilities.indexedIndirectExecution.supportsCountBuffer;
        input.capabilities.supportsDescriptorResourceBindings =
            capabilities.supportsDescriptorSets;
        input.capabilities.maxDescriptorSets = capabilities.maxDescriptorSets;
    }
    input.qualification = GetGPUDrivenBackendQualification(
        input.capabilities.backend);

    const GPUCullingExecutionDecision depthGPUExecution = m_gpuDrivenFrameOwner->m_depthGPUCulling
        ? m_gpuDrivenFrameOwner->m_depthGPUCulling->GetExecutionDecision()
        : GPUCullingExecutionDecision{};
    const GPUCullingExecutionDecision opaqueGPUExecution = m_gpuDrivenFrameOwner->m_opaqueGPUCulling
        ? m_gpuDrivenFrameOwner->m_opaqueGPUCulling->GetExecutionDecision()
        : GPUCullingExecutionDecision{};

    bool depthGPUPipelineReady = false;
    bool opaqueGPUPipelineReady = false;
    if (m_pipelineCache && m_pipelineCache->IsInitialized())
    {
        depthGPUPipelineReady =
            m_pipelineCache->GetGPUDrivenDepthOnlyPipeline() != nullptr;

        RHIFormat backBufferFormat = RHIFormat::Unknown;
        if (m_externalRenderTarget.IsValid())
        {
            backBufferFormat =
                m_externalRenderTarget.colorTarget->GetFormat();
        }
        else if (m_renderContext && m_renderContext->GetCurrentBackBuffer())
        {
            backBufferFormat =
                m_renderContext->GetCurrentBackBuffer()->GetFormat();
        }
        const bool deferredRecipeRequested = UsesDeferredOpaquePath(
            m_renderScene.GetSettings().pipelineRequest.recipe);
        PostProcessStackExecuteStats stackStats;
        if (GetPostProcessStack())
        {
            // Derive the presentation transfer from the immutable surface
            // before evaluating the chain. An sRGB target expects linear
            // shader output because the target performs the final encode.
            PostProcessSettings effectiveSettings = m_postProcessSettings;
            effectiveSettings.toneMappingOutputColorSpace =
                ResolveToneMappingOutputColorSpace(backBufferFormat);
            if (deferredRecipeRequested)
            {
                effectiveSettings.enableToneMapping = true;
            }
            GetPostProcessStack()->ApplySettings(effectiveSettings);
            stackStats = GetPostProcessStack()->EvaluateEffects(backBufferFormat);
        }
        const bool postProcessActive =
            stackStats.planValid &&
            stackStats.enabledEffectCount > 0 &&
            stackStats.toneMappingBoundaryValid;
        const bool transparentSnapshotMayExecute =
            !m_preparedSceneDraws->transparentDrawItems.empty() && FindCompositionPass<TransparentPass>() != nullptr &&
            FindCompositionPass<TransparentPass>()->GetStatus().requestedEnabled &&
            FindCompositionPass<TransparentPass>()->GetStatus().supported &&
            FindCompositionPass<TransparentPass>()->GetStatus().enabled;
        const bool particleSnapshotMayExecute =
            FindCompositionPass<ParticleFeaturePass>() != nullptr &&
            FindCompositionPass<ParticleFeaturePass>()->GetStatus().requestedEnabled &&
            FindCompositionPass<ParticleFeaturePass>()->GetStatus().supported &&
            FindCompositionPass<ParticleFeaturePass>()->GetStatus().enabled;
        const SceneColorFormatPolicy formatPolicy =
            ResolveSceneColorFormatPolicy(backBufferFormat,
                                          postProcessActive ||
                                              deferredRecipeRequested ||
                                              transparentSnapshotMayExecute ||
                                              particleSnapshotMayExecute);
        const ScopedRenderSetupMeasurement probe("Policy.ProbeOpaquePipelines");
        opaqueGPUPipelineReady = FramePolicyCompiler::ProbeOpaquePipelines(
            m_preparedSceneDraws->GetMeshPassPreparation().opaque.groups,
            formatPolicy.actualSceneColorFormat,
            [this](MaterialPipelineVariant variant, RHIFormat format, MaterialCullMode cull, bool reversed)
            {
                return m_pipelineCache->GetGPUDrivenPipelineForVariant(
                    variant, format, cull, reversed) != nullptr;
            });
    }
    const auto passStatus = [](const IRenderPass* pass) -> FramePolicyPass
    {
        return {pass && pass->IsRequestedEnabled(), pass && pass->IsSupported()};
    };
    const auto probeLane = [&passStatus](const IRenderPass* pass, const GPUCulling* owner,
                                        GPUCullingExecutionDecision execution, bool pipelineReady,
                                        const MeshPassPacketStream& stream)
    {
        FramePolicyLane lane{passStatus(pass), execution, owner != nullptr, pipelineReady};
        if (owner && lane.pass.requested && lane.pass.supported &&
            stream.stats.gpuCandidatePacketCount != 0 && execution.pipelineReady && pipelineReady)
        {
            lane.gpuSceneReady = owner->IsGPUSceneExecutionReady();
        }
        return lane;
    };
    input.depth = probeLane(FindCompositionPass<DepthPrepass>(),
        m_gpuDrivenFrameOwner->m_depthGPUCulling.get(), depthGPUExecution,
        depthGPUPipelineReady, m_preparedSceneDraws->GetMeshPassPreparation().depth);
    input.opaque = probeLane(FindCompositionPass<OpaquePass>(),
        m_gpuDrivenFrameOwner->m_opaqueGPUCulling.get(), opaqueGPUExecution,
        opaqueGPUPipelineReady, m_preparedSceneDraws->GetMeshPassPreparation().opaque);
    input.shadow = passStatus(FindCompositionPass<ShadowPass>());
    input.transparent = passStatus(FindCompositionPass<TransparentPass>());
    input.distanceCulling = GetGPUDrivenCullingConfig().enableDistanceCulling;
    input.gpuSceneAvailable = m_gpuSceneUpdate && m_gpuSceneUploader &&
        m_pipelineCache && m_pipelineCache->IsInitialized();
    input.gpuSceneRasterReady =
        input.gpuSceneAvailable && m_pipelineCache->IsGPUSceneRasterReady();
    uint64 requiredResidentVersion = 0;
    if (m_gpuSceneUpdate)
    {
        const GPUScenePublicationStats& publication =
            m_gpuSceneUpdate->GetStats();
        const GPUSceneCommittedMirror& mirror =
            m_gpuSceneUpdate->GetCommittedMirrorForUpload();
        if (m_sceneDrawPreparation->IsClassificationValid(m_preparedSceneDraws->classification) &&
            publication.HasRenderClassificationParity(
                m_preparedSceneDraws->classification.stats.sceneObjectCount,
                m_preparedSceneDraws->classification.stats.classifiedPacketCount,
                m_preparedSceneDraws->classification.stats.materialBindingCount) &&
            publication.failureReason == GPUScenePublicationFailureReason::None &&
            publication.committedVersion != 0 &&
            publication.committedSourceSequence ==
                m_renderScene.GetAcceptedHeader().sequence &&
            mirror.version == publication.committedVersion)
        {
            requiredResidentVersion = publication.committedVersion;
        }
    }
    GPUSceneResidentReadiness residentReadiness;
    if (m_gpuSceneUploader && requiredResidentVersion != 0)
    {
        residentReadiness =
            m_gpuSceneUploader->QueryExactVersionReadiness(requiredResidentVersion);
    }
    input.requiredResidentVersion = requiredResidentVersion;
    switch (residentReadiness.status)
    {
        case GPUSceneResidentReadinessStatus::Ready:
            input.residentReadiness = residentReadiness.IsReady()
                ? RenderPolicyReadiness::Ready
                : RenderPolicyReadiness::Unavailable;
            break;
        case GPUSceneResidentReadinessStatus::Pending:
            input.residentReadiness =
                RenderPolicyReadiness::Pending;
            break;
        case GPUSceneResidentReadinessStatus::Unavailable:
        default:
            input.residentReadiness =
                RenderPolicyReadiness::Unavailable;
            break;
    }

    m_renderPolicyDiagnostics = FramePolicyCompiler::Compile(input,
        *m_preparedSceneDraws, *m_instanceBatchCache);
    if (m_renderPolicyDiagnostics.planAvailable)
    {
        m_viewData.renderFrameExecutionPlan = &m_renderPolicyDiagnostics.selectedPlan;
        m_viewData.renderDrawPlan = &m_preparedSceneDraws->drawPlan;
        m_viewData.meshPassPreparation = &m_preparedSceneDraws->GetMeshPassPreparation();
        // Each graph freezes a value copy before this renderer reuses its storage.
        m_viewData.instanceBatchPlans = &m_instanceBatchCache->GetPlans();
        m_viewData.renderFrameExecutionReport = &m_renderPolicyDiagnostics.executionReport;
        m_gpuDrivenFrameOwner->AdoptPlannedTier(&m_renderPolicyDiagnostics.selectedPlan);
    }
    ApplyRenderFramePlanProjection();
}

void SceneRenderer::ApplyRenderFramePlanProjection()
{
    m_gpuDrivenPolicyDecision = FramePolicyCompiler::Project(m_renderPolicyDiagnostics);
    m_gpuDrivenCullingEnabled = m_gpuDrivenPolicyDecision.enabled;
}

void SceneRenderer::BuildGPUDrivenVisibilityInputs()
{
    const ScopedRenderSetupMeasurement measure("Policy.PrepareVisibilityInputs");
    m_gpuDrivenFrameOwner->BeginVisibilityPreparation(
        m_renderContext, *m_preparedSceneDraws, m_viewData.renderFrameExecutionPlan,
        m_gpuDrivenPolicyDecision, m_gpuDrivenCullingEnabled);
    m_instancingDiagnostics = {};
    const bool visibilityBound = m_viewData.renderVisibility != nullptr;
    const bool drawPlanBound = m_viewData.renderDrawPlan != nullptr;
    const bool preparationBound = m_viewData.meshPassPreparation != nullptr;
    m_preparedSceneDraws.reset();
    m_preparedSceneDraws = m_sceneDrawPreparation->SetDeferredVisibilityCandidateCount(
        m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.gpuDeferredVisibilityCandidateCount);
    // COW may have replaced storage retained by a previous recording. Rebind
    // every view pointer before graph construction; never mix old/new spans.
    m_viewData.renderVisibility = visibilityBound ? &m_preparedSceneDraws->visibility : nullptr;
    m_viewData.renderDrawPlan = drawPlanBound ? &m_preparedSceneDraws->drawPlan : nullptr;
    m_viewData.meshPassPreparation = preparationBound
        ? &m_preparedSceneDraws->GetMeshPassPreparation() : nullptr;
    m_gpuDrivenFrameOwner->CompleteVisibilityMeasurement(
        *m_preparedSceneDraws, m_viewData.renderFrameExecutionPlan);

    if (m_gpuDrivenCullingEnabled &&
        (m_gpuDrivenFrameOwner->m_depthGPUCulling || m_gpuDrivenFrameOwner->m_opaqueGPUCulling) &&
        m_renderResourceRegistry != nullptr)
    {
        PrepareGPUDrivenGraphCullInputs();
    }
    ConfirmGPUDrivenActualTier();
}

void SceneRenderer::PrepareGPUDrivenGraphCullInputs()
{
    m_gpuDrivenFrameOwner->PrepareGPUDrivenGraphCullInputs(
        *m_preparedSceneDraws, m_renderScene, m_renderContext, m_renderResourceRegistry,
        m_gpuSceneUpdate.get(), m_viewData, m_gpuDrivenCullingEnabled,
        m_renderPolicyDiagnostics);
}

const char* SceneRenderer::GetGPUDrivenFrameFailureStageName(
    GPUDrivenFrameFailureStage stage) noexcept
{
    switch (stage)
    {
    case GPUDrivenFrameFailureStage::None:
        return "none";
    case GPUDrivenFrameFailureStage::Tier1FrameSlot:
        return "tier1-frame-slot";
    case GPUDrivenFrameFailureStage::Tier1PacketRange:
        return "tier1-packet-range";
    case GPUDrivenFrameFailureStage::Tier1DrawGroup:
        return "tier1-draw-group";
    case GPUDrivenFrameFailureStage::Tier1Instance:
        return "tier1-instance";
    case GPUDrivenFrameFailureStage::Tier1FinalCount:
        return "tier1-final-count";
    case GPUDrivenFrameFailureStage::Tier1Seal:
        return "tier1-seal";
    case GPUDrivenFrameFailureStage::TierConfirmationMissingTier1:
        return "tier-confirmation-missing-tier1";
    case GPUDrivenFrameFailureStage::TierConfirmationNoFallback:
        return "tier-confirmation-no-fallback";
    case GPUDrivenFrameFailureStage::TierConfirmationResidentNotReady:
        return "tier-confirmation-resident-not-ready";
    case GPUDrivenFrameFailureStage::GPUSceneLeaseAcquire:
        return "gpu-scene-lease-acquire";
    case GPUDrivenFrameFailureStage::GPUSceneLeaseSeal:
        return "gpu-scene-lease-seal";
    case GPUDrivenFrameFailureStage::GPUSceneRasterBinding:
        return "gpu-scene-raster-binding";
    case GPUDrivenFrameFailureStage::PassRegistration:
        return "pass-registration";
    case GPUDrivenFrameFailureStage::CullCommandRecording:
        return "cull-command-recording";
    case GPUDrivenFrameFailureStage::RasterCommandRecording:
        return "raster-command-recording";
    case GPUDrivenFrameFailureStage::AccessSnapshotCommit:
        return "access-snapshot-commit";
    case GPUDrivenFrameFailureStage::GraphExecution:
        return "graph-execution";
    case GPUDrivenFrameFailureStage::GraphAdoption:
        return "graph-adoption";
    }
    return "unknown";
}

void SceneRenderer::MarkGPUDrivenFrameFailure(
    GPUDrivenFrameFailureStage stage) noexcept
{
    m_gpuDrivenFrameOwner->MarkGPUDrivenFrameFailure(m_renderPolicyDiagnostics, stage);
}
void SceneRenderer::ConfirmGPUDrivenActualTier()
{
    m_gpuDrivenFrameOwner->ConfirmGPUDrivenActualTier(
        m_viewData.renderFrameExecutionPlan, m_gpuSceneUploader.get(),
        m_renderPolicyDiagnostics);
}
const RayTracingSceneManagerStats& SceneRenderer::GetRayTracingSceneStats() const
{
    return m_rayTracingFrameOwner->GetStats();
}

const CameraVelocityPassStats& SceneRenderer::GetCameraVelocityStats() const
{
    static const CameraVelocityPassStats emptyStats;
    if (m_activeRenderPassResults &&
        m_activeRenderPassResults->identity == m_activeRenderPassIdentity)
    {
        return m_activeRenderPassResults->cameraVelocityStats;
    }
    return FindCompositionPass<CameraVelocityPass>() ? FindCompositionPass<CameraVelocityPass>()->GetStats()
                                : emptyStats;
}

const ObjectVelocityPassStats& SceneRenderer::GetObjectVelocityStats() const
{
    static const ObjectVelocityPassStats emptyStats;
    if (m_activeRenderPassResults &&
        m_activeRenderPassResults->identity == m_activeRenderPassIdentity)
    {
        return m_activeRenderPassResults->objectVelocityStats;
    }
    return FindCompositionPass<ObjectVelocityPass>() ? FindCompositionPass<ObjectVelocityPass>()->GetStats() : emptyStats;
}

  const ParticleFeaturePassStats& SceneRenderer::GetParticleFeaturePassStats() const
{
    static const ParticleFeaturePassStats emptyStats;
    return FindCompositionPass<ParticleFeaturePass>() ? FindCompositionPass<ParticleFeaturePass>()->GetStats() : emptyStats;
  }

  const WaterFeaturePassStats& SceneRenderer::GetWaterFeaturePassStats() const
  {
      static const WaterFeaturePassStats emptyStats;
      return FindCompositionPass<WaterFeaturePass>() ? FindCompositionPass<WaterFeaturePass>()->GetStats() : emptyStats;
  }

RHIAccelerationStructure* SceneRenderer::GetRayTracingTopLevelAS() const
{
    return m_rayTracingFrameOwner->GetManager() ? m_rayTracingFrameOwner->GetManager()->GetTopLevelAS() : nullptr;
}

const RayTracedShadowPassStats& SceneRenderer::GetRayTracedShadowStats() const
{
    static const RayTracedShadowPassStats emptyStats;
    // This accessor feeds the next frame's GPU budget policy.  It must return
    // the completion-published sample rather than a current graph-owned
    // snapshot, which may be unsubmitted, rejected, or awaiting timestamp
    // readback.
    return FindCompositionPass<RayTracedShadowPass>() ? FindCompositionPass<RayTracedShadowPass>()->GetStats() : emptyStats;
}

const RayTracedReflectionPassStats& SceneRenderer::GetRayTracedReflectionStats() const
{
    static const RayTracedReflectionPassStats emptyStats;
    return FindCompositionPass<RayTracedReflectionPass>() ? FindCompositionPass<RayTracedReflectionPass>()->GetStats() : emptyStats;
}

const RayTracedReflectionDenoisePassStats& SceneRenderer::GetRayTracedReflectionDenoiseStats() const
{
    static const RayTracedReflectionDenoisePassStats emptyStats;
    return FindCompositionPass<RayTracedReflectionDenoisePass>() ? FindCompositionPass<RayTracedReflectionDenoisePass>()->GetStats() : emptyStats;
}

const RayTracedReflectionCompositePassStats& SceneRenderer::GetRayTracedReflectionCompositeStats() const
{
    static const RayTracedReflectionCompositePassStats emptyStats;
    return FindCompositionPass<RayTracedReflectionCompositePass>() ? FindCompositionPass<RayTracedReflectionCompositePass>()->GetStats() : emptyStats;
}

SceneRayTracingFrameStats SceneRenderer::GetRayTracingFrameStats() const
{
    // Frame diagnostics intentionally report the active graph snapshot after
    // execution.  Budget consumers use GetRayTracedShadowStats(), above, and
    // therefore observe only submitted/completed timing data.
    const RayTracedShadowPassStats& shadowStats =
        m_activeRenderPassResults &&
        m_activeRenderPassResults->identity == m_activeRenderPassIdentity
            ? m_activeRenderPassResults->rayTracedShadowStats
            : GetRayTracedShadowStats();
    const bool hasExactGraphResults = m_activeRenderPassResults &&
        m_activeRenderPassResults->identity == m_activeRenderPassIdentity;
    const RayTracedReflectionPassStats& reflectionStats =
        hasExactGraphResults
            ? m_activeRenderPassResults->rayTracedReflectionStats
            : GetRayTracedReflectionStats();
    const RayTracedReflectionDenoisePassStats& denoiseStats =
        hasExactGraphResults
            ? m_activeRenderPassResults->rayTracedReflectionDenoiseStats
            : GetRayTracedReflectionDenoiseStats();
    const RayTracedReflectionCompositePassStats& compositeStats =
        hasExactGraphResults
            ? m_activeRenderPassResults->rayTracedReflectionCompositeStats
            : GetRayTracedReflectionCompositeStats();

    SceneRayTracingFrameStats stats = m_rayTracingFrameOwner->GetBudgetStats();
    stats.sceneSupported = m_rayTracingFrameOwner->GetStats().supported;
    stats.scenePrepared = m_rayTracingFrameOwner->GetStats().prepared;
    stats.tlasAvailable = m_rayTracingFrameOwner->GetStats().hasTopLevelAS || GetRayTracingTopLevelAS() != nullptr;
    stats.shadowRequested = shadowStats.requested;
    stats.shadowSupported = shadowStats.supported;
    stats.shadowRecorded = shadowStats.dispatchRecorded;
    stats.reflectionRequested = reflectionStats.requested;
    stats.reflectionSupported = reflectionStats.supported;
    stats.reflectionRecorded = reflectionStats.dispatchRecorded;
    stats.reflectionDenoiseRequested = denoiseStats.requested;
    stats.reflectionDenoiseSupported = denoiseStats.supported;
    stats.reflectionDenoiseRecorded = denoiseStats.denoiseRecorded;
    stats.reflectionCompositeRequested = compositeStats.requested;
    stats.reflectionCompositeSupported = compositeStats.supported;
    stats.reflectionCompositeRecorded = compositeStats.compositeRecorded;
    stats.denoiseFallbackToRaw = compositeStats.denoiseFallbackToRaw;
    stats.reflectionMaterialTextureTableAvailable = reflectionStats.materialTextureTableAvailable;
    stats.reflectionGeometryMetadataAvailable = reflectionStats.geometryMetadataAvailable;
    stats.reflectionGeometryTableAvailable = reflectionStats.geometryTableAvailable;
    stats.reflectionExposureStateAvailable =
        reflectionStats.exposureStateAvailable;
    stats.reflectionExposureStateReadDeclared =
        reflectionStats.exposureStateReadDeclared;
    stats.reflectionExposureStateDescriptorBound =
        reflectionStats.exposureStateDescriptorBound;
    stats.reflectionExposureStateContentHash =
        reflectionStats.exposureStateContentHash;
    stats.shadowMaterialTextureTableAvailable = shadowStats.materialTextureTableAvailable;
    stats.shadowAlphaMetadataAvailable = shadowStats.alphaMetadataAvailable;
    stats.shadowAlphaTextureTableAvailable = shadowStats.alphaTextureTableAvailable;
    stats.shadowAlphaGeometryTableAvailable = shadowStats.alphaGeometryTableAvailable;
    stats.shadowHistoryAvailable = shadowStats.historyAvailable;
    stats.shadowDepthHistoryAvailable = shadowStats.depthHistoryAvailable;
    stats.shadowNormalHistoryAvailable = shadowStats.normalHistoryAvailable;
    stats.shadowHistoryReset = shadowStats.historyReset;
    stats.shadowHistoryRecreated = shadowStats.historyRecreated;
    stats.shadowHistoryResolutionChanged = shadowStats.historyResolutionChanged;
    stats.shadowHistoryConfigChanged = shadowStats.historyConfigChanged;
    stats.shadowTemporalAccumulated = shadowStats.temporalAccumulated;
    stats.reflectionHistoryAvailable = reflectionStats.historyAvailable;
    stats.reflectionDepthHistoryAvailable = reflectionStats.depthHistoryAvailable;
    stats.reflectionNormalHistoryAvailable = reflectionStats.normalHistoryAvailable;
    stats.reflectionHistoryReset = reflectionStats.historyReset;
    stats.reflectionHistoryRecreated = reflectionStats.historyRecreated;
    stats.reflectionHistoryResolutionChanged = reflectionStats.historyResolutionChanged;
    stats.reflectionHistoryConfigChanged = reflectionStats.historyConfigChanged;
    stats.reflectionTemporalAccumulated = reflectionStats.temporalAccumulated;
    stats.shadowGpuTimingSupported = shadowStats.gpuTimingSupported;
    stats.shadowGpuTimingQueriesRecorded = shadowStats.gpuTimingQueriesRecorded;
    stats.shadowGpuTimingResolveRecorded = shadowStats.gpuTimingResolveRecorded;
    stats.shadowGpuTimingReadbackBufferAvailable = shadowStats.gpuTimingReadbackBufferAvailable;
    stats.shadowGpuTimingResultAvailable = shadowStats.gpuTimingResultAvailable;
    stats.reflectionGpuTimingSupported = reflectionStats.gpuTimingSupported;
    stats.reflectionGpuTimingQueriesRecorded = reflectionStats.gpuTimingQueriesRecorded;
    stats.reflectionGpuTimingResolveRecorded = reflectionStats.gpuTimingResolveRecorded;
    stats.reflectionGpuTimingReadbackBufferAvailable = reflectionStats.gpuTimingReadbackBufferAvailable;
    stats.reflectionGpuTimingResultAvailable = reflectionStats.gpuTimingResultAvailable;
    stats.shadowGpuTimestampFrequency = shadowStats.gpuTimestampFrequency;
    stats.reflectionGpuTimestampFrequency = reflectionStats.gpuTimestampFrequency;
    stats.shadowGpuTimingReadbackBytes = shadowStats.gpuTimingReadbackBytes;
    stats.reflectionGpuTimingReadbackBytes = reflectionStats.gpuTimingReadbackBytes;
    stats.shadowGpuTimingStartTimestamp = shadowStats.gpuTimingStartTimestamp;
    stats.shadowGpuTimingEndTimestamp = shadowStats.gpuTimingEndTimestamp;
    stats.shadowGpuTimingElapsedTicks = shadowStats.gpuTimingElapsedTicks;
    stats.reflectionGpuTimingStartTimestamp = reflectionStats.gpuTimingStartTimestamp;
    stats.reflectionGpuTimingEndTimestamp = reflectionStats.gpuTimingEndTimestamp;
    stats.reflectionGpuTimingElapsedTicks = reflectionStats.gpuTimingElapsedTicks;
    stats.shadowGpuTimingElapsedMs = shadowStats.gpuTimingElapsedMs;
    stats.reflectionGpuTimingElapsedMs = reflectionStats.gpuTimingElapsedMs;
    stats.totalMeasuredRayTracingGpuMs =
        (stats.shadowGpuTimingResultAvailable ? stats.shadowGpuTimingElapsedMs : 0.0f) +
        (stats.reflectionGpuTimingResultAvailable ? stats.reflectionGpuTimingElapsedMs : 0.0f);
    stats.shadowGpuTimingReadbackBufferCount = shadowStats.gpuTimingReadbackBufferCount;
    stats.reflectionGpuTimingReadbackBufferCount = reflectionStats.gpuTimingReadbackBufferCount;
    stats.shadowGpuTimingReadbackFrameIndex = shadowStats.gpuTimingReadbackFrameIndex;
    stats.reflectionGpuTimingReadbackFrameIndex = reflectionStats.gpuTimingReadbackFrameIndex;
    stats.shadowGpuTimingStartQueryIndex = shadowStats.gpuTimingStartQueryIndex;
    stats.shadowGpuTimingEndQueryIndex = shadowStats.gpuTimingEndQueryIndex;
    stats.reflectionGpuTimingStartQueryIndex = reflectionStats.gpuTimingStartQueryIndex;
    stats.reflectionGpuTimingEndQueryIndex = reflectionStats.gpuTimingEndQueryIndex;
    stats.estimatedShadowRayCount = shadowStats.estimatedRayCount;
    stats.estimatedReflectionRayCount = reflectionStats.estimatedRayCount;
    stats.estimatedTotalRayCount = stats.estimatedShadowRayCount + stats.estimatedReflectionRayCount;
    stats.estimatedReflectionDenoiseTapCount = denoiseStats.estimatedTapCount;
    stats.trackedResourceBudget = m_rayTracingFrameOwner->GetBudgetSettings().maxTrackedResourceBytes;
    stats.blasCacheEvictionFrameThreshold = m_rayTracingFrameOwner->GetBudgetSettings().blasCacheEvictionFrameThreshold;
    stats.cachedBLASCount = m_rayTracingFrameOwner->GetStats().cachedBLASCount;
    stats.evictedBLASCount = m_rayTracingFrameOwner->GetStats().evictedBLASCount;
    stats.resourceBudgetEvictedBLASCount = m_rayTracingFrameOwner->GetStats().resourceBudgetEvictedBLASCount;
    stats.releasedBLASScratchCount = m_rayTracingFrameOwner->GetStats().releasedBLASScratchCount;
    stats.pendingBLASScratchReleaseCount = m_rayTracingFrameOwner->GetStats().pendingBLASScratchReleaseCount;
    stats.cachedBLASAccelerationStructureBytes = m_rayTracingFrameOwner->GetStats().cachedBLASAccelerationStructureBytes;
    stats.cachedBLASScratchBytes = m_rayTracingFrameOwner->GetStats().cachedBLASScratchBytes;
    stats.releasedBLASScratchBytes = m_rayTracingFrameOwner->GetStats().releasedBLASScratchBytes;
    stats.topLevelAccelerationStructureBytes = m_rayTracingFrameOwner->GetStats().topLevelAccelerationStructureBytes;
    stats.topLevelScratchBytes = m_rayTracingFrameOwner->GetStats().topLevelScratchBytes;
    stats.instanceBufferBytes = m_rayTracingFrameOwner->GetStats().instanceBufferBytes;
    stats.materialMetadataBufferBytes = m_rayTracingFrameOwner->GetStats().materialMetadataBufferBytes;
    stats.alphaMetadataBufferBytes = m_rayTracingFrameOwner->GetStats().alphaMetadataBufferBytes;
    stats.totalTrackedResourceBytes = m_rayTracingFrameOwner->GetStats().totalTrackedResourceBytes;
    stats.resourceByteAccountingOverflowed = m_rayTracingFrameOwner->GetStats().resourceByteAccountingOverflowed;
    stats.resourceBudgetExceeded =
        m_rayTracingFrameOwner->GetBudgetSettings().enabled &&
        m_rayTracingFrameOwner->GetBudgetSettings().maxTrackedResourceBytes > 0 &&
        m_rayTracingFrameOwner->GetStats().resourceBudgetExceeded;
    stats.resourceBudgetEvictionAttempted = m_rayTracingFrameOwner->GetStats().resourceBudgetEvictionAttempted;
    stats.shadowMaterialTextureCount = shadowStats.materialTextureCount;
    stats.shadowMaterialTexturesBound = shadowStats.materialTexturesBound;
    stats.shadowAlphaTextureCount = shadowStats.alphaTextureCount;
    stats.shadowAlphaTexturesBound = shadowStats.alphaTexturesBound;
    stats.shadowAlphaIndexBufferCount = shadowStats.alphaIndexBufferCount;
    stats.shadowAlphaUVBufferCount = shadowStats.alphaUVBufferCount;
    stats.reflectionMaterialTextureCount = reflectionStats.materialTextureCount;
    stats.reflectionMaterialTexturesBound = reflectionStats.materialTexturesBound;
    stats.reflectionGeometryIndexBufferCount = reflectionStats.geometryIndexBufferCount;
    stats.reflectionGeometryUVBufferCount = reflectionStats.geometryUVBufferCount;
    stats.reflectionGeometryNormalBufferCount = reflectionStats.geometryNormalBufferCount;
    stats.reflectionGeometryTangentBufferCount = reflectionStats.geometryTangentBufferCount;
    stats.shadowSamplesPerPixel = shadowStats.requested ? shadowStats.samplesPerPixel : stats.shadowSamplesPerPixel;
    stats.reflectionResolutionScale = reflectionStats.requested
                                          ? reflectionStats.resolutionScale
                                          : stats.reflectionResolutionScale;
    stats.reflectionSamplesPerPixel = reflectionStats.requested
                                          ? reflectionStats.samplesPerPixel
                                          : stats.reflectionSamplesPerPixel;
    stats.reflectionDenoiseRadius = denoiseStats.requested ? denoiseStats.radius : stats.reflectionDenoiseRadius;
    stats.reflectionDenoiseKernelTapCount = denoiseStats.requested
                                                ? denoiseStats.kernelTapCount
                                                : stats.reflectionDenoiseKernelTapCount;
    stats.shadowWidth = shadowStats.width;
    stats.shadowHeight = shadowStats.height;
    stats.reflectionWidth = reflectionStats.width;
    stats.reflectionHeight = reflectionStats.height;
    return stats;
}

void SceneRenderer::ApplyPostProcessSettings(const PostProcessSettings& settings)
{
    m_postProcessSettings = settings;
    if (GetPostProcessStack())
    {
        GetPostProcessStack()->ApplySettings(m_postProcessSettings);
    }
}

void SceneRenderer::PollDiffuseGICompletion()
{
    m_frameDiagnostics.diffuseGI.sceneGI.reset();
    m_toolDiagnosticsSnapshot.frame.diffuseGI.sceneGI.reset();
    if(!m_defaultRenderComposition) return;
    auto* transport=m_defaultRenderComposition->GetDiffuseGI();
    auto* historyOwner=m_defaultRenderComposition->GetDiffuseGIHistory();
    if(!transport || !historyOwner) return;
    transport->Poll();
    auto completed=transport->GetCompletedStats();
    if (completed.invalidSamples || completed.failureMask)
    {
        completed.sceneGI.reset();
        m_frameDiagnostics.diffuseGI = completed;
        if (m_toolDiagnosticsSnapshot.frameDiagnosticsAvailable)
            m_toolDiagnosticsSnapshot.frame.diffuseGI = completed;
        return;
    }
    const auto& history=historyOwner->GetStats();
    if(!completed.completed || !history.historyCommitted ||
        history.historyIdentity.previousFrame.frameSequence!=completed.frameSequence ||
        !m_completedRenderExecutionReceipt.presented ||
        m_completedRenderExecutionReceipt.frameIdentity.frameSequence!=completed.frameSequence) return;
    const auto& settings = m_renderScene.GetSettings();
    ReadDiffuseGIHistory(completed, *historyOwner, m_completedRenderExecutionReceipt,
                         settings.rayTracing.enableSplitPointLightGIHistory);
    m_frameDiagnostics.diffuseGI = completed;
    MatchDiffuseGIPresentation(m_frameDiagnostics, m_renderScene);
    if(m_toolDiagnosticsSnapshot.frameDiagnosticsAvailable &&
        m_toolDiagnosticsSnapshot.frame.presentedExecutionReceipt.frameIdentity.frameSequence==completed.frameSequence)
        m_toolDiagnosticsSnapshot.frame.diffuseGI = m_frameDiagnostics.diffuseGI;
}

const SceneRayTracingBudgetSettings& SceneRenderer::GetRayTracingBudgetSettings() const
{
    return m_rayTracingFrameOwner->GetBudgetSettings();
}

void SceneRenderer::ApplyRayTracingBudgetSettings(const SceneRayTracingBudgetSettings& settings)
{
    m_rayTracingFrameOwner->ApplyBudgetSettings(settings);
}

void SceneRenderer::ApplyShadowPassConfig(const ShadowPassConfig& config)
{
    m_shadowPassConfig = config;
    if (FindCompositionPass<ShadowPass>())
    {
        FindCompositionPass<ShadowPass>()->SetConfig(m_shadowPassConfig);
    }
    if (FindCompositionPass<RayTracedShadowPass>())
    {
        FindCompositionPass<RayTracedShadowPass>()->SetConfig(m_shadowPassConfig);
    }
}

void SceneRenderer::FinalizeRenderExecutionReportStatus(bool graphExecuted) noexcept
{
    if (!m_renderPolicyDiagnostics.planAvailable ||
        (!graphExecuted && !m_gpuDrivenFrameOwner->m_gpuDrivenFrameFailure))
    {
        return;
    }

    m_renderPolicyDiagnostics.reportAvailable = true;
    bool anyFailed = false;
    bool anyCompleted = false;
    for (const RenderPassExecutionReport& report :
         m_renderPolicyDiagnostics.executionReport.passes)
    {
        anyFailed |= report.status == RenderExecutionStatus::Failed;
        anyCompleted |= report.status == RenderExecutionStatus::Completed;
    }

    // A planned pass can correctly remain NotAttempted (for example, a disabled
    // optional depth pass). Preserve that per-pass fact while reporting a
    // successful frame when the graph ran and at least one planned pass recorded.
    m_renderPolicyDiagnostics.executionReport.status = anyFailed
        ? RenderExecutionStatus::Failed
        : (graphExecuted && anyCompleted ? RenderExecutionStatus::Completed
                                         : RenderExecutionStatus::NotAttempted);
}

bool SceneRenderer::HasSubmissionFailure() const noexcept
{
    if (!m_frameDiagnostics.rendered ||
        !m_frameDiagnostics.graphCompileValid)
    {
        return true;
    }

    // A compiled graph is not sufficient evidence for a required renderer
    // feature. CollectExecutionReceipt() validates the exact graph recording,
    // its semantic consumers, and every required feature receipt. If that
    // validation rejected the current frame, do not submit or present it.
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasFeatureRegistry() &&
        (!m_pendingRenderExecutionReceipt.has_value() ||
         !m_pendingRenderExecutionReceipt->executionSucceeded ||
         !m_pendingRenderExecutionReceipt->IsStructurallyValid()))
    {
        return true;
    }

    // Passes may have recorded work before a later lane fails.  Submission is
    // atomic at the accepted-frame boundary: never present a partial hybrid
    // frame just because the graph itself compiled and executed.
    return m_renderPolicyDiagnostics.executionReport.status ==
        RenderExecutionStatus::Failed;
}

void SceneRenderer::Render()
{
    if (!m_initialized || !m_renderContext)
    {
        RefreshFrameDiagnostics(true,
                                false,
                                false,
                                false,
                                "SceneRenderer is not initialized or is missing a render context");
        return;
    }

    const auto& sceneSettings = m_renderScene.GetSettings();
    if (sceneSettings.rayTracing.enableSceneGI || sceneSettings.rayTracing.sceneGISampling.Flags())
    {
        const auto* device = m_renderContext->GetDevice();
        const char* failure = nullptr;
        if (!sceneSettings.rayTracing.enableSceneGI || !m_diffuseGIEnabled || !IsValidRenderFrameSettings(sceneSettings))
            failure = "Scene GI requires DeferredQuality diffuse GI, velocity, TAA and compatible ray settings";
        else if (!device || (device->GetBackendType() != RHIBackendType::DX12 &&
                             device->GetBackendType() != RHIBackendType::Vulkan) ||
                 !SupportsSceneGI(device->GetCapabilities()))
            failure = "Scene GI requires a DX12 or Vulkan ray pipeline with complete scene descriptor tables";
        else if (sceneSettings.rayTracing.sceneGISampling.adaptiveMode != RenderSceneGIAdaptiveMode::Disabled &&
                 !SupportsAdaptiveSceneGI(device->GetCapabilities()))
            failure = "Adaptive GI requires the extended compute probe plan";
        else if (sceneSettings.rayTracing.sceneGISampling.radianceMode != RenderSceneGIRadianceMode::Disabled &&
                 !SupportsRadianceSceneGI(device->GetCapabilities()))
            failure = "Radiance GI requires the extended scene layout and compute support";
        else if (sceneSettings.rayTracing.sceneGISampling.surfaceMode != RenderSceneGISurfaceMode::Disabled &&
                 !SupportsSurfaceSceneGI(device->GetCapabilities()))
            failure = "Surface reuse requires the extended scene layout and compute support";
        else if (sceneSettings.rayTracing.sceneGISampling.gatherProbes &&
                 !SupportsSceneGIProbe8(device->GetCapabilities()))
            failure = "Probe gather requires scene GI with compute support";
        else if (sceneSettings.rayTracing.sceneGISampling.screenTrace &&
                 !SupportsScreenSceneGI(device->GetCapabilities()))
            failure = "Screen GI requires the extended scene descriptor layout";
        else if (!m_preparedSceneDraws->HasSceneGIReceivers() && m_defaultRenderComposition &&
                 m_defaultRenderComposition->GetDiffuseGI())
        {
            // Permit empty scene revisions to retire old table generations.
            // No transport record or evidence is created for such a frame.
            m_defaultRenderComposition->GetDiffuseGI()->ReleaseSceneTables();
        }
        if (failure)
        {
            RefreshFrameDiagnostics(true, false, false, false, failure);
            return;
        }
    }

    RenderSetupRecorder::ObserveWorker(RenderSetupWorkerPoint::Prepare);
    const auto renderPrepareStart = std::chrono::steady_clock::now();

    // Begin new frame for transient resource pool and view cache
    if (m_transientResourcePool)
    {
        m_transientResourcePool->BeginFrame();
    }

    if (m_resourceViewCache)
    {
        m_resourceViewCache->BeginFrame();
    }

    if (m_pipelineCache && m_pipelineCache->IsInitialized())
    {
        m_pipelineCache->BeginFrame();
    }

    if (m_materialSystem && m_materialSystem->IsInitialized())
    {
        m_materialSystem->BeginFrame();
    }

    PreparePassesForFrame();
    // The ViewData directional values are a projection of this frame's
    // value-owned primary-light record. Upload only after that projection.
    if (m_pipelineCache && m_pipelineCache->IsInitialized())
    {
        m_pipelineCache->UpdateViewConstants(m_viewData);
    }
    RunPreGraphPrepareCallbacks();
    PrepareRayTracingScene();
    if (sceneSettings.rayTracing.enableSceneGI && m_preparedSceneDraws->HasSceneGIReceivers())
    {
        const auto& scene = m_rayTracingFrameOwner->GetStats();
        if (!scene.prepared || !scene.instanceCount || scene.skippedCount != 0)
        {
            RefreshFrameDiagnostics(true, false, false, false, !scene.fallbackReason || !*scene.fallbackReason
                ? "Scene GI requires a complete nonempty ray tracing scene without skipped instances"
                : scene.fallbackReason);
            return;
        }
    }
    m_currentCpuFrameTiming.renderPrepare =
        static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - renderPrepareStart)
                                 .count());

    RenderSetupRecorder::ObserveWorker(RenderSetupWorkerPoint::Policy);
    const auto policyStart = std::chrono::steady_clock::now();

    const bool rayTracedReflectionsRequested =
        m_postProcessSettings.enableRayTracedReflections && FindCompositionPass<RayTracedReflectionPass>() != nullptr;
    const bool rayTracedReflectionDenoiseRequested =
        rayTracedReflectionsRequested && m_postProcessSettings.enableRayTracedReflectionDenoise;
    const bool rayTracedShadowsRequested =
        FindCompositionPass<RayTracedShadowPass>() && FindCompositionPass<RayTracedShadowPass>()->IsRequestedEnabled();
    // Motion vectors are a resolved feature dependency. TAA and temporally
    // filtered GTAO request the same canonical Camera + Object field even
    // when a caller did not explicitly ask to expose velocity diagnostics.
    const bool cameraVelocityRequested =
        m_postProcessSettings.enableVelocityOutput;
    if (FindCompositionPass<CameraVelocityPass>())
    {
        FindCompositionPass<CameraVelocityPass>()->SetEnabled(cameraVelocityRequested);
    }
    if (FindCompositionPass<ObjectVelocityPass>())
    {
        const bool objectVelocityRequested = FindCompositionPass<CameraVelocityPass>() && FindCompositionPass<CameraVelocityPass>()->IsEnabled();
        FindCompositionPass<ObjectVelocityPass>()->SetEnabled(objectVelocityRequested);
    }

    ShadowPassConfig effectiveShadowConfig = m_shadowPassConfig;
    RayTracedReflectionPassConfig reflectionConfig;
    RayTracedReflectionDenoisePassConfig denoiseConfig;
    if (rayTracedReflectionsRequested)
    {
        reflectionConfig.intensity = std::max(0.0f, m_postProcessSettings.rayTracedReflectionIntensity);
        reflectionConfig.resolutionScale =
            std::clamp(m_postProcessSettings.rayTracedReflectionResolutionScale, 0.25f, 1.0f);
        reflectionConfig.maxRoughness =
            std::clamp(m_postProcessSettings.rayTracedReflectionMaxRoughness, 0.0f, 1.0f);
        reflectionConfig.maxTraceDistance =
            std::max(0.0f, m_postProcessSettings.rayTracedReflectionMaxDistance);
        reflectionConfig.distanceFadeStart =
            std::clamp(m_postProcessSettings.rayTracedReflectionDistanceFadeStart, 0.0f, 1.0f);
        reflectionConfig.instanceMask =
            std::min<uint32>(m_postProcessSettings.rayTracedReflectionInstanceMask, 0xFFu);
        reflectionConfig.samplesPerPixel =
            std::clamp(m_postProcessSettings.rayTracedReflectionSamplesPerPixel, 1u, 4u);
        reflectionConfig.roughnessConeSpread =
            std::clamp(m_postProcessSettings.rayTracedReflectionRoughnessConeSpread, 0.0f, 1.0f);
        reflectionConfig.normalBias =
            std::max(0.0f, m_postProcessSettings.rayTracedReflectionNormalBias);
        reflectionConfig.rayMinT =
            std::max(0.0f, m_postProcessSettings.rayTracedReflectionRayMinT);
        reflectionConfig.fireflyClamp =
            std::max(0.0f, m_postProcessSettings.rayTracedReflectionFireflyClamp);
        reflectionConfig.temporalAccumulation =
            rayTracedReflectionDenoiseRequested;
        reflectionConfig.temporalBlendFactor =
            std::clamp(m_postProcessSettings.rayTracedReflectionTemporalBlendFactor, 0.0f, 1.0f);
        reflectionConfig.historyDepthThreshold =
            std::max(0.0f, m_postProcessSettings.rayTracedReflectionHistoryDepthThreshold);
        reflectionConfig.historyNormalThreshold =
            std::clamp(m_postProcessSettings.rayTracedReflectionHistoryNormalThreshold, 0.0f, 1.0f);
        reflectionConfig.historyLuminanceTolerance =
            std::max(0.0f, m_postProcessSettings.rayTracedReflectionHistoryLuminanceTolerance);
        reflectionConfig.historyConfidenceThreshold =
            std::clamp(m_postProcessSettings.rayTracedReflectionHistoryConfidenceThreshold, 0.0f, 1.0f);
        reflectionConfig.historyVelocityRejectionScale =
            std::max(0.0f, m_postProcessSettings.rayTracedReflectionHistoryVelocityRejectionScale);
        reflectionConfig.fixedHalfResolution =
            m_renderScene.GetSettings().pipelineRequest.recipe ==
            RenderPipelineRecipe::HybridRayTracing;

        denoiseConfig.radius = std::min<uint32>(
            std::max<uint32>(m_postProcessSettings.rayTracedReflectionDenoiseRadius, 0u),
            3u);
        denoiseConfig.depthSigma =
            std::max(m_postProcessSettings.rayTracedReflectionDenoiseDepthSigma, 1.0e-5f);
        denoiseConfig.normalThreshold =
            std::clamp(m_postProcessSettings.rayTracedReflectionDenoiseNormalThreshold, 0.0f, 1.0f);
        denoiseConfig.confidencePower =
            std::max(m_postProcessSettings.rayTracedReflectionDenoiseConfidencePower, 0.01f);
        denoiseConfig.centerWeight =
            std::max(m_postProcessSettings.rayTracedReflectionDenoiseCenterWeight, 0.0f);
        denoiseConfig.lowConfidenceDepthScale =
            std::max(m_postProcessSettings.rayTracedReflectionDenoiseLowConfidenceDepthScale, 1.0f);
    }

    ApplyRayTracingBudget(effectiveShadowConfig,
                          reflectionConfig,
                          denoiseConfig,
                          rayTracedShadowsRequested,
                          rayTracedReflectionsRequested,
                          rayTracedReflectionDenoiseRequested);
    if (FindCompositionPass<RayTracedShadowPass>())
    {
        FindCompositionPass<RayTracedShadowPass>()->SetConfig(effectiveShadowConfig);
    }

    if (FindCompositionPass<RayTracedReflectionPass>() && rayTracedReflectionsRequested)
    {
        FindCompositionPass<RayTracedReflectionPass>()->SetRayTracingScene(m_rayTracingFrameOwner->GetManager());
        FindCompositionPass<RayTracedReflectionPass>()->SetConfig(reflectionConfig);
        FindCompositionPass<RayTracedReflectionPass>()->SetEnabled(true);
        if (FindCompositionPass<RayTracedReflectionDenoisePass>())
        {
            FindCompositionPass<RayTracedReflectionDenoisePass>()->SetReflectionSource(FindCompositionPass<RayTracedReflectionPass>());
            FindCompositionPass<RayTracedReflectionDenoisePass>()->SetConfig(denoiseConfig);
            FindCompositionPass<RayTracedReflectionDenoisePass>()->SetEnabled(rayTracedReflectionDenoiseRequested);
        }
        if (FindCompositionPass<RayTracedReflectionCompositePass>())
        {
            FindCompositionPass<RayTracedReflectionCompositePass>()->SetReflectionSource(FindCompositionPass<RayTracedReflectionPass>());
            FindCompositionPass<RayTracedReflectionCompositePass>()->SetDenoisedReflectionSource(FindCompositionPass<RayTracedReflectionDenoisePass>());
            FindCompositionPass<RayTracedReflectionCompositePass>()->SetEnabled(true);
        }
    }
    else
    {
        if (FindCompositionPass<RayTracedReflectionPass>())
        {
            FindCompositionPass<RayTracedReflectionPass>()->SetEnabled(false);
        }
        if (FindCompositionPass<RayTracedReflectionDenoisePass>())
        {
            FindCompositionPass<RayTracedReflectionDenoisePass>()->SetEnabled(false);
        }
        if (FindCompositionPass<RayTracedReflectionCompositePass>())
        {
            FindCompositionPass<RayTracedReflectionCompositePass>()->SetEnabled(false);
        }
    }

    // Freeze the per-view policy after pass configuration is stable and before
    // any RenderGraph construction or command-recording decisions occur.
    CompileRenderFramePlan();
    BuildGPUDrivenVisibilityInputs();
    m_currentCpuFrameTiming.policy =
        static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - policyStart)
                                 .count());
    if (m_gpuDrivenFrameOwner->m_gpuDrivenFrameFailure)
    {
        m_renderPolicyDiagnostics.reportAvailable =
            m_renderPolicyDiagnostics.planAvailable;
        RefreshFrameDiagnostics(true,
                                false,
                                true,
                                true,
                                "GPU-driven pre-graph confirmation failed");
        return;
    }

    // A frame owns one definition/plan/execution lineage. Reusing a mutable
    // graph across frames would make stale handles and partial realization
    // observable, so start with a fresh recording object.
    m_renderGraph = std::make_unique<RenderGraph>();

    // Build the render graph (creates depth buffer if needed, imports resources)
    RenderSetupRecorder::ObserveWorker(RenderSetupWorkerPoint::Build);
    const auto graphBuildStart = std::chrono::steady_clock::now();
    {
        const ScopedRenderSetupMeasurement measure("BuildRenderGraph");
        BuildRenderGraph();
    }
    m_currentCpuFrameTiming.graphBuild =
        static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - graphBuildStart)
                                 .count());
    if (!m_featureCompositionFailureReason.empty())
    {
        RVX_RENDER_ERROR(
            "SceneRenderer: render feature composition failed for frame {}: {}",
            m_renderScene.GetAcceptedHeader().sequence,
            m_featureCompositionFailureReason);
        RefreshFrameDiagnostics(true,
                                false,
                                true,
                                false,
                                m_featureCompositionFailureReason.c_str());
        return;
    }
    if (m_gpuDrivenFrameOwner->m_gpuDrivenFrameFailure)
    {
        m_renderPolicyDiagnostics.reportAvailable =
            m_renderPolicyDiagnostics.planAvailable;
        RefreshFrameDiagnostics(true,
                                false,
                                true,
                                true,
                                "GPU-driven RenderGraph construction failed");
        return;
    }

    // Finalize one immutable queue policy and allocation-free plan. Physical
    // resources are deliberately unavailable during this stage.
    const bool performanceTimingRequested =
        m_qualityPerformanceSession.RequiresExactGraphicsFrame();
    RenderGraphCompileOptions compileOptions;
    // Performance timing requires one Graphics-only timestamp span. A visual
    // attachment bundle instead follows the renderer's normal queue policy:
    // the terminal Graphics join still owns its exact copy completion, while
    // optional per-pass timestamps remain unavailable for MultiQueue plans.
    compileOptions.queuePolicy = m_recordedGraphQueuePolicy;
    compileOptions.canonicalizeTransientPoolAccess =
        m_transientResourcePool != nullptr &&
        m_transientResourcePool->IsInitialized();
    if (IRHIDevice* device = m_renderContext->GetDevice())
    {
        compileOptions.capabilities = device->GetCapabilities();
        compileOptions.hasCapabilitySnapshot = true;
    }
    RenderGraphCompiler graphCompiler;
    const auto graphCompileStart = std::chrono::steady_clock::now();
    CompiledRenderGraphPlan compiledPlan =
        graphCompiler.Compile(*m_renderGraph, compileOptions);
    m_currentCpuFrameTiming.graphCompile =
        static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - graphCompileStart)
                                 .count());
    bool graphCompileValid = static_cast<bool>(compiledPlan);

    if (RenderSubmissionTracker* tracker =
            RenderContextInternalAccess::GetSubmissionTracker(*m_renderContext))
    {
        RetireOwnerSnapshots(tracker->CaptureLastSubmittedToken());
    }

    // Prepare contexts, realize physical resources exactly once, record the
    // final plan, and transfer every lease/view into one completion owner.
    RenderSetupRecorder::ObserveWorker(RenderSetupWorkerPoint::Record);
    const auto graphRealizeRecordStart = std::chrono::steady_clock::now();
    RHICommandContext* ctx = m_renderContext->GetGraphicsContext();
    bool graphExecuted = false;
    bool performanceFramePrepared = false;
    const char* executionSkippedReason = nullptr;
    std::string deferredToneMappingSemanticDiagnostic;
    if (ctx && graphCompileValid)
    {
        RenderGraphExecutionEnvironment executionEnvironment;
        executionEnvironment.device = m_renderContext->GetDevice();
        executionEnvironment.transientResourcePool =
            m_transientResourcePool.get();
        executionEnvironment.graphicsContext = ctx;
        const RenderGraph::CompileStats& timingStats =
            m_renderGraph->GetCompileStats();
        const uint32 activePassCount = timingStats.totalPasses >=
                timingStats.culledPasses
            ? timingStats.totalPasses - timingStats.culledPasses
            : 0;
        if (!performanceTimingRequested &&
            m_qualificationCaptureBridge.GetDiagnostics().state ==
                QualificationCaptureState::Recorded)
        {
            const RenderGraphPassTimingState priorTimingState =
                m_qualificationPassTiming->GetDiagnostics().state;
            const bool canReplaceTimingSample =
                priorTimingState == RenderGraphPassTimingState::Unavailable ||
                priorTimingState == RenderGraphPassTimingState::Idle ||
                priorTimingState == RenderGraphPassTimingState::Completed ||
                priorTimingState == RenderGraphPassTimingState::Rejected;
            if (!canReplaceTimingSample)
            {
                // Never destroy a nonterminal completion-owned sample merely
                // because a later visual bundle was requested.
                RVX_RENDER_WARN(
                    "SceneRenderer: RenderQuality pass timing is still completion-owned; this visual bundle has no performance sample");
            }
            else if (m_renderGraph->GetQueueExecutionMode() ==
                     RenderGraph::QueueExecutionMode::MultiQueue)
            {
                m_qualificationPassTiming->Shutdown(false);
                RVX_RENDER_DEBUG(
                    "SceneRenderer: visual qualification uses the normal MultiQueue plan; optional per-pass timing is unavailable");
            }
            else if (!m_qualificationPassTiming->Initialize(
                         executionEnvironment.device, activePassCount))
            {
                // Visual attachment capture remains independently valid, but
                // performance qualification receives an explicit unavailable
                // native-timestamp status. It must not substitute CPU timing.
                RVX_RENDER_WARN(
                    "SceneRenderer: RenderQuality pass timing is unavailable; performance evidence will fail closed");
            }
            else
            {
                executionEnvironment.passTimestampRecorder =
                    m_qualificationPassTiming.get();
            }
        }
        if (performanceTimingRequested)
        {
            IRenderGraphPassTimestampRecorder* recorder =
                m_qualityPerformanceSession.PrepareFrame(
                    executionEnvironment.device,
                    activePassCount,
                    m_renderScene.GetViewFamily().identity,
                    m_renderScene.GetView().identity);
            if (recorder != nullptr)
            {
                executionEnvironment.passTimestampRecorder = recorder;
                performanceFramePrepared = true;
            }
        }
        RenderGraphExecutor graphExecutor;
        RenderGraphExecution execution =
            graphExecutor.Prepare(compiledPlan, executionEnvironment);
        if (!execution)
        {
            graphCompileValid = false;
            executionSkippedReason =
                "RenderGraph execution preparation failed";
            MarkGPUDrivenFrameFailure(
                GPUDrivenFrameFailureStage::GraphExecution);
        }
        else if (!m_renderContext->AdoptRenderGraphExecution(
                     std::move(execution)))
        {
            graphCompileValid = false;
            executionSkippedReason =
                "RenderContext rejected the completion-owned graph execution";
            MarkGPUDrivenFrameFailure(
                GPUDrivenFrameFailureStage::GraphAdoption);
        }
        graphExecuted = !m_gpuDrivenFrameOwner->m_gpuSceneCullingCommandRecordingFailed &&
            graphCompileValid &&
            (!m_gpuDrivenFrameOwner->m_gpuSceneRasterCommandRecordingFailed ||
             !m_gpuDrivenFrameOwner->m_gpuSceneRasterCommandRecordingFailed->load());
        if (!graphExecuted)
        {
            if (m_gpuDrivenFrameOwner->m_gpuSceneCullingCommandRecordingFailed)
            {
                executionSkippedReason =
                    "GPU-scene culling command recording failed";
                MarkGPUDrivenFrameFailure(
                    GPUDrivenFrameFailureStage::CullCommandRecording);
            }
            else if (m_gpuDrivenFrameOwner->m_gpuSceneRasterCommandRecordingFailed &&
                     m_gpuDrivenFrameOwner->m_gpuSceneRasterCommandRecordingFailed->load())
            {
                executionSkippedReason =
                    "GPU-scene raster command recording failed";
                MarkGPUDrivenFrameFailure(
                    GPUDrivenFrameFailureStage::RasterCommandRecording);
            }
            else
            {
                MarkGPUDrivenFrameFailure(
                    GPUDrivenFrameFailureStage::GraphExecution);
            }
        }
        if (graphExecuted)
        {
            if (m_gpuSceneUploader)
            {
                m_gpuSceneUploader->CommitRealizedAccess(*m_renderGraph);
            }
            CommitGPUDrivenAccessSnapshots();
            if (m_activeRenderPassResults &&
                m_activeRenderPassResults->identity == m_activeRenderPassIdentity)
            {
                m_renderPolicyDiagnostics.executionReport =
                    m_activeRenderPassResults->executionReport;
                m_renderPolicyDiagnostics.executionReport.executedTier =
                    m_gpuDrivenFrameOwner->m_confirmedGPUDrivenTier;
                m_renderPolicyDiagnostics.executionReport.tierFallbackReason =
                    (m_viewData.renderFrameExecutionPlan &&
                     m_gpuDrivenFrameOwner->m_confirmedGPUDrivenTier !=
                         m_viewData.renderFrameExecutionPlan
                             ->viewPolicy.selectedTier)
                        ? RenderPolicyReason::PlannedFallback
                        : RenderPolicyReason::None;
                PopulateSubmissionMeasurement(m_renderPolicyDiagnostics);
                if (FindCompositionPass<ShadowPass>())
                {
                    FindCompositionPass<ShadowPass>()->PublishRecordResults(
                        m_activeRenderPassResults,
                        m_activeRenderPassIdentity);
                }
                if (FindCompositionPass<DepthPrepass>())
                {
                    FindCompositionPass<DepthPrepass>()->PublishRecordResults(
                        m_activeRenderPassResults,
                        m_activeRenderPassIdentity);
                }
                if (FindCompositionPass<OpaquePass>())
                {
                    FindCompositionPass<OpaquePass>()->PublishRecordResults(
                        m_activeRenderPassResults,
                        m_activeRenderPassIdentity);
                }
                if (FindCompositionPass<TransparentPass>())
                {
                    FindCompositionPass<TransparentPass>()->PublishRecordResults(
                        m_activeRenderPassResults,
                        m_activeRenderPassIdentity);
                }
                if (FindCompositionPass<ObjectVelocityPass>())
                {
                    FindCompositionPass<ObjectVelocityPass>()->PublishRecordResults(
                        m_activeRenderPassResults,
                        m_activeRenderPassIdentity);
                }
                if (FindCompositionPass<CameraVelocityPass>())
                {
                    FindCompositionPass<CameraVelocityPass>()->PublishRecordResults(
                        m_activeRenderPassResults,
                        m_activeRenderPassIdentity);
                }
            }
            RHITextureAccessSnapshot realizedDepthAccess;
            const RHITextureAccessSnapshot* realizedDepthAccessPtr = nullptr;
            if (m_depthTexture && m_depthGraphHandle.IsValid())
            {
                realizedDepthAccess = m_renderGraph->GetRealizedAccess(
                    m_depthGraphHandle);
                realizedDepthAccessPtr = &realizedDepthAccess;
            }
            RHITextureAccessSnapshot realizedBackBufferAccess;
            const RHITextureAccessSnapshot* realizedBackBufferAccessPtr = nullptr;
            if (m_backBufferGraphHandle.IsValid() &&
                m_activeBackBufferIndex < m_backBufferAccessSnapshots.size())
            {
                realizedBackBufferAccess = m_renderGraph->GetRealizedAccess(
                    m_backBufferGraphHandle);
                realizedBackBufferAccessPtr = &realizedBackBufferAccess;
            }
            PublishProvisionalFrameAccessSnapshots(realizedDepthAccessPtr,
                                                   realizedBackBufferAccessPtr);
            if (FindCompositionPass<OpaquePass>())
            {
                const OpaquePassDrawStats& opaqueStats = FindCompositionPass<OpaquePass>()->GetDrawStats();
                m_instancingDiagnostics.requestedMode =
                    opaqueStats.instancingMode;
                m_instancingDiagnostics.opaquePlanAvailable =
                    opaqueStats.instancingPlanAvailable;
                m_instancingDiagnostics.opaquePreflightSucceeded =
                    opaqueStats.instancingPreflightSucceeded;
                m_instancingDiagnostics.opaquePlannedPacketCount =
                    opaqueStats.plannedInstancingPacketCount;
                m_instancingDiagnostics.opaquePlannedDrawCount =
                    opaqueStats.plannedInstancingDrawCount;
                m_instancingDiagnostics.opaquePlannedInstanceCount =
                    opaqueStats.plannedInstancingInstanceCount;
                m_instancingDiagnostics.opaquePlannedBatchCount =
                    opaqueStats.plannedInstancingBatchCount;
                m_instancingDiagnostics.opaqueExecutedPacketCount =
                    opaqueStats.executedPacketCount;
                m_instancingDiagnostics.opaqueSubmittedDrawCount =
                    opaqueStats.submittedDrawCount;
                m_instancingDiagnostics.opaqueSubmittedInstanceCount =
                    opaqueStats.submittedInstanceCount;
                m_instancingDiagnostics.opaqueInstancedBatchCount =
                    opaqueStats.instancedBatchCount;
                m_instancingDiagnostics.opaqueFallbackBatchCount =
                    opaqueStats.instancingFallbackBatchCount;
                m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.opaqueIndirectRequested = opaqueStats.gpuDrivenRequested;
                m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.opaqueCullingReady = opaqueStats.gpuDrivenCullingReady;
                m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.opaquePipelineReady = opaqueStats.gpuDrivenPipelineReady;
                m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.opaqueIndirectEligible = opaqueStats.gpuDrivenEligible;
                m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.opaqueIndirectSubmitted = opaqueStats.gpuDrivenSubmitted;
                m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.opaqueDirectDrawCount = opaqueStats.directDrawCount;
                m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.opaqueGpuDrivenIndirectBatchCount =
                    opaqueStats.gpuDrivenIndirectBatchCount;
                m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats
                    .opaqueGpuDrivenSubmittedSourcePacketCount =
                    opaqueStats.gpuDrivenSubmittedSourcePacketCount;
                m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats
                    .opaqueGpuDrivenIndirectSubmittedDrawUpperBound =
                    opaqueStats.gpuDrivenIndirectSubmittedDrawUpperBound;
                m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats
                    .opaqueGpuDrivenExecutedDrawCountAvailable =
                    opaqueStats.gpuDrivenIndirectExecutedDrawCountAvailable;
                m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.opaqueGpuDrivenIndirectDrawCount =
                    opaqueStats.gpuDrivenIndirectDrawCount;
                m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.opaqueFallbackReason =
                    opaqueStats.gpuDrivenFallbackReason;
            }
            if (m_gpuDrivenFrameOwner->m_opaqueGPUCulling && m_gpuDrivenFrameOwner->m_opaqueGPUCullingFramePrepared)
            {
                m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.gpuVisibilityCountsAvailable =
                    m_gpuDrivenFrameOwner->m_opaqueGPUCulling->WasCpuFallbackUsedLastCull();
                if (m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.gpuVisibilityCountsAvailable)
                {
                    const GPUCulling::Statistics cullingStats =
                        m_gpuDrivenFrameOwner->m_opaqueGPUCulling->GetStatistics();
                    m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.visibleCullableDrawItemCount =
                        cullingStats.visibleInstances;
                    m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.frustumCulledDrawItemCount =
                        cullingStats.frustumCulled;
                    m_gpuDrivenFrameOwner->m_gpuDrivenCullingStats.distanceCulledDrawItemCount =
                        cullingStats.distanceCulled;
                }
            }
        }
    }
    else
    {
        executionSkippedReason = graphCompileValid
                                     ? "Graphics command context is unavailable"
                                     : "RenderGraph compile reported validation errors";
    }

    if (graphExecuted && graphCompileValid &&
        UsesDeferredOpaquePath(
            m_renderScene.GetSettings().pipelineRequest.recipe) &&
        !ValidateDeferredToneMappingSemanticEvidence(
            *m_renderGraph,
            m_postProcessStats.stackStats,
            m_postProcessStats.backBufferFormat,
            deferredToneMappingSemanticDiagnostic))
    {
        graphExecuted = false;
        executionSkippedReason = deferredToneMappingSemanticDiagnostic.empty()
            ? "DeferredQuality ToneMapping semantic execution did not complete"
            : deferredToneMappingSemanticDiagnostic.c_str();
    }

    m_currentCpuFrameTiming.graphRealizeRecord =
        static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - graphRealizeRecordStart)
                                 .count());

    if (auto* localShadow = m_defaultRenderComposition ? m_defaultRenderComposition->GetLocalShadowRecording() : nullptr)
    {
        localShadow->FinalizeGraphExecution(
            graphExecuted && graphCompileValid);
        const LocalShadowPassExecutionEvidence localShadowEvidence =
            localShadow->GetLastExecutionEvidence();
        const bool localShadowWorkRequested =
            m_lightingFrameOwner->GetLocalShadowAtlasPlan() != nullptr &&
            !m_lightingFrameOwner->GetLocalShadowAtlasPlan()->GetPages().empty();
        const bool localShadowEvidenceMatchesPlan =
            localShadowWorkRequested &&
            localShadowEvidence.atlasPlanIdentity ==
                m_lightingFrameOwner->GetLocalShadowAtlasPlan()->GetIdentityHash() &&
            localShadowEvidence.atlasGeneration ==
                m_lightingFrameOwner->GetLocalShadowAtlasPlan()->GetAtlasGeneration();
        m_localLightingStats.localShadowCasterDrawCount =
            localShadowEvidenceMatchesPlan
                ? localShadowEvidence.casterDrawCount
                : 0;
        const bool exactLocalShadowRedraw =
            localShadowEvidenceMatchesPlan && localShadowEvidence.HasExactGpuExecution() &&
            localShadowEvidence.realizedPageCount != 0;
        const bool exactLocalShadowReuse =
            localShadowEvidenceMatchesPlan && m_staticLocalShadows &&
            m_renderScene.GetSettings().shadows.localStudy == RenderLocalShadowStudy::ReuseStatic &&
            localShadowEvidence.HasExactGpuReuse() &&
            localShadowEvidence.reuseSourceFrame < m_activeRenderPassIdentity.frameSequence &&
            localShadowEvidence.reusedPageCount == m_lightingFrameOwner->GetLocalShadowAtlasPlan()->GetPages().size();
        bool hasLocalShadowReceiverExecution = false;
        bool hasPrimaryLocalShadowReceiverExecution = false;
        bool allLocalShadowReceiversExact = true;
        if (localShadowWorkRequested && m_activeRenderPassResults != nullptr &&
            m_activeRenderPassResults->identity == m_activeRenderPassIdentity)
        {
            for (const RenderLightingSurfaceExecutionEvidence& evidence :
                 m_activeRenderPassResults->lightingSurfaceEvidence)
            {
                if (!evidence.executed)
                    continue;
                if (!m_activeRenderPassResults->HasLightingSurfaceExecution(evidence))
                {
                    allLocalShadowReceiversExact = false;
                    continue;
                }
                hasLocalShadowReceiverExecution = true;
                hasPrimaryLocalShadowReceiverExecution =
                    hasPrimaryLocalShadowReceiverExecution ||
                    evidence.route ==
                        RenderLightingSurfaceRoute::ForwardOpaque ||
                    evidence.route ==
                        RenderLightingSurfaceRoute::DeferredOpaque;
                allLocalShadowReceiversExact =
                    allLocalShadowReceiversExact &&
                    evidence.MatchesLocalShadowAtlas(localShadowEvidence.atlasResourceInstanceId) &&
                    evidence.lightingPlanIdentity ==
                        m_lightingFrameOwner->GetLocalShadowAtlasPlan()->GetLightingPlanIdentity() &&
                    evidence.localShadowPlanIdentity ==
                        m_lightingFrameOwner->GetLocalShadowAtlasPlan()->GetLocalShadowPlanIdentity() &&
                    evidence.localShadowAtlasPlanIdentity ==
                        m_lightingFrameOwner->GetLocalShadowAtlasPlan()->GetIdentityHash() &&
                    evidence.localShadowAtlasGeneration ==
                        m_lightingFrameOwner->GetLocalShadowAtlasPlan()->GetAtlasGeneration() &&
                    evidence.localShadowPageCount ==
                        m_lightingFrameOwner->GetLocalShadowAtlasPlan()->GetPages().size();
            }
        }
        const bool exactLocalShadowReceiverExecution =
            hasLocalShadowReceiverExecution &&
            hasPrimaryLocalShadowReceiverExecution &&
            allLocalShadowReceiversExact;
        bool exactLocalShadowExecution =
            (exactLocalShadowRedraw || exactLocalShadowReuse) && exactLocalShadowReceiverExecution;
        const bool currentGraph = graphExecuted && graphCompileValid && m_renderGraph &&
            m_activeRenderPassResults && m_activeRenderPassResults->identity == m_activeRenderPassIdentity &&
            m_activeRenderPassIdentity.frameSequence == m_renderScene.GetAcceptedHeader().sequence &&
            m_activeRenderPassIdentity.graphIdentity == m_renderGraph->GetGraphIdentity() &&
            m_activeRenderPassIdentity.graphRecordingGeneration == m_renderGraph->GetRecordingGeneration();
        if (localShadowWorkRequested && localShadowEvidence.retainedBytes)
        {
            const bool recorded = currentGraph && exactLocalShadowExecution;
            exactLocalShadowExecution = m_staticLocalShadows && m_renderGraph &&
                m_staticLocalShadows->FinalizeGraph(*m_renderGraph, recorded);
        }
        else if (m_staticLocalShadows)
            m_staticLocalShadows->Discard();
        const auto& capture = m_renderScene.GetCaptureRequest();
        const auto study = m_renderScene.GetSettings().shadows.localStudy;
        if (study != RenderLocalShadowStudy::Disabled && currentGraph &&
            capture.kind == RenderFrameCaptureKind::Color && capture.requestId &&
            (!localShadowWorkRequested || exactLocalShadowExecution))
        {
            auto observation = std::make_unique<LocalShadowCapture>();
            observation->frame = m_activeRenderPassIdentity.frameSequence;
            observation->request = capture.requestId;
            observation->graphIdentity = m_activeRenderPassIdentity.graphIdentity;
            observation->generation = m_activeRenderPassIdentity.graphRecordingGeneration;
            observation->mode = static_cast<uint32>(study);
            if (const auto plan = m_lightingFrameOwner->GetLocalShadowAtlasPlan())
            {
                observation->plan = plan->GetIdentityHash();
                observation->atlasGeneration = plan->GetAtlasGeneration();
                observation->capacity = plan->GetExecutionEvidence().pageCapacity;
            }
            if (localShadowWorkRequested)
            {
                observation->atlas = localShadowEvidence;
                observation->receivers = exactLocalShadowReceiverExecution;
            }
            if (m_transientResourcePool)
                observation->pooledBytes = m_transientResourcePool->GetStats().totalPooledMemory;
            m_localShadowCapture = std::move(observation);
        }
        m_localLightingStats.localShadowAtlasReady =
            exactLocalShadowExecution;
        if (m_localLightingStats.localShadowRequestCount != 0)
        {
            m_localLightingStats.pointShadowSupported =
                m_localLightingStats.pointShadowRequestCount == 0 ||
                exactLocalShadowExecution;
            m_localLightingStats.spotShadowSupported =
                m_localLightingStats.spotShadowRequestCount == 0 ||
                exactLocalShadowExecution;
            if (!exactLocalShadowExecution)
            {
                const std::string executionFailure =
                    (exactLocalShadowRedraw || exactLocalShadowReuse) &&
                            !exactLocalShadowReceiverExecution
                        ? "no exact lighting receiver consumed the prepared local-shadow atlas"
                        : (localShadowEvidence.diagnostic.empty()
                               ? "local-shadow graph execution was not accepted"
                               : localShadowEvidence.diagnostic);
                m_localLightingStats.localShadowFallbackReason =
                    executionFailure;
                if (m_localLightingStats.pointShadowRequestCount != 0)
                {
                    m_localLightingStats.pointShadowUnsupportedReason =
                        executionFailure;
                }
                if (m_localLightingStats.spotShadowRequestCount != 0)
                {
                    m_localLightingStats.spotShadowUnsupportedReason =
                        executionFailure;
                }
            }
            else
            {
                m_localLightingStats.localShadowFallbackReason.clear();
                m_localLightingStats.pointShadowUnsupportedReason.clear();
                m_localLightingStats.spotShadowUnsupportedReason.clear();
            }
        }
    }

    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasFeatureRegistry() && graphExecuted && graphCompileValid)
    {
        const RenderFeatureRegistryCode evidenceCode =
            m_defaultRenderComposition->FinalizeGraphExecution(*m_renderGraph);
        if (evidenceCode != RenderFeatureRegistryCode::Success &&
            executionSkippedReason == nullptr)
        {
            executionSkippedReason =
                "Render feature graph execution evidence could not be finalized";
        }
    }

    // The adapter only exposes this snapshot after it received exact graph
    // completion evidence. Keep it pending until the matching render receipt
    // passes the separate presentation transaction below.
    m_pendingReflectionDiagnostics.reset();
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasReflection() &&
        m_reflectionFrameOwner->GetPlan() != nullptr &&
        m_defaultRenderComposition->ReflectionHasFinalizedSSRComputeStats())
    {
        const SSRComputeStats& stats =
            m_defaultRenderComposition->ReflectionGetFinalizedSSRComputeStats();
        const ReflectionSSRIdentity& ssrIdentity =
            m_reflectionFrameOwner->GetPlan()->GetSSRIdentity();
        const bool screenSpaceIntentMatches =
            stats.screenSpaceRequested == ssrIdentity.requested;
        const bool configurationMatches = !stats.screenSpaceRequested ||
            (stats.configurationIdentity != 0 &&
             stats.configurationIdentity ==
                 ssrIdentity.configurationIdentityHash);
        const bool traceReadinessMatches = !stats.screenSpaceRequested ||
            stats.screenSpaceTraceInputsReady == ssrIdentity.inputsReady;
        const bool pipelineMatches = !stats.screenSpaceRequested ||
            (stats.screenSpaceTraceInputsReady
                ? stats.pipelineIdentity != 0 &&
                    stats.pipelineIdentity == ssrIdentity.pipelineIdentityHash
                : stats.pipelineIdentity == 0 &&
                    ssrIdentity.pipelineIdentityHash == 0);
        const bool depthPyramidMatches =
            stats.screenSpaceTraceScheduled
                ? stats.depthPyramidIdentity != 0 &&
                    stats.depthPyramidIdentity ==
                        ssrIdentity.depthPyramidIdentityHash
                : stats.depthPyramidIdentity == 0;
        const bool identitiesMatch = m_lightingFrameOwner->GetLightingPlan() != nullptr &&
            stats.reflectionPlanIdentity ==
                m_reflectionFrameOwner->GetPlan()->GetIdentityHash() &&
            stats.lightingPlanIdentity ==
                m_lightingFrameOwner->GetLightingPlan()->GetIdentityHash() &&
            stats.reflectionSurfaceIdentity != 0 &&
            stats.exposureStateContentHash != 0 &&
            screenSpaceIntentMatches && configurationMatches &&
            traceReadinessMatches && pipelineMatches &&
            depthPyramidMatches;
        if (identitiesMatch)
        {
            RenderReflectionDiagnostics reflection;
            reflection.graphExecutionFinalized = true;
            reflection.requested = stats.requested;
            reflection.supported = stats.supported;
            reflection.scheduled = stats.scheduled;
            reflection.executed = stats.executed;
            reflection.hiZBuilt = stats.hiZBuilt;
            reflection.globalIBLReady = stats.globalIBLReady;
            reflection.fallbackChainResolved = stats.fallbackChainResolved;
            reflection.screenSpaceRequested = stats.screenSpaceRequested;
            reflection.screenSpaceTraceInputsReady =
                stats.screenSpaceTraceInputsReady;
            reflection.screenSpaceTraceScheduled =
                stats.screenSpaceTraceScheduled;
            reflection.halfResolutionTrace = stats.halfResolutionTrace;
            reflection.guidedUpscaleScheduled = stats.guidedUpscaleScheduled;
            reflection.guidedUpscaleExecuted = stats.guidedUpscaleExecuted;
            // Route-mask pixels become trustworthy only when the separately
            // armed post-present readback maps. Graph finalization is not
            // permitted to claim either route was visually applied.
            reflection.screenSpaceApplied = false;
            reflection.probesApplied = false;
            reflection.reflectionRouteEvidenceReady = false;
            reflection.routeMaskRadianceSchemaVersion = 0;
            reflection.localProbeRadianceQualified = false;
            reflection.globalIBLRadianceQualified = false;
            reflection.readyProbeCount = stats.readyProbeCount;
            reflection.hiZMipCount = stats.hiZMipCount;
            reflection.hiZGraphPassCount = stats.hiZGraphPassCount;
            reflection.traceGraphPassCount = stats.traceGraphPassCount;
            reflection.resolveGraphPassCount = stats.resolveGraphPassCount;
            reflection.traceExtent = stats.traceExtent;
            reflection.resolvedExtent = stats.resolvedExtent;
            reflection.frameSequence =
                m_reflectionFrameOwner->GetPlan()->GetFrameIdentity().frameSequence;
            reflection.reflectionPlanIdentity = stats.reflectionPlanIdentity;
            reflection.lightingPlanIdentity = stats.lightingPlanIdentity;
            reflection.configurationIdentity = stats.screenSpaceRequested
                ? stats.configurationIdentity : 0;
            reflection.pipelineIdentity = stats.screenSpaceRequested
                ? stats.pipelineIdentity : 0;
            reflection.depthPyramidIdentity = stats.depthPyramidIdentity;
            reflection.reflectionSurfaceIdentity =
                stats.reflectionSurfaceIdentity;
            reflection.exposureStateContentHash =
                stats.exposureStateContentHash;
            reflection.screenSpaceHitPixelCount = 0;
            reflection.localProbePixelCount = 0;
            reflection.globalIBLPixelCount = 0;
            reflection.reflectionReadbackSampleCount = 0;
            reflection.reflectionRouteSampleCount = 0;
            reflection.backgroundPixelCount = 0;
            reflection.nonReflectivePixelCount = 0;
            reflection.fallbackReason = stats.fallbackReason;
            m_pendingReflectionDiagnostics = std::move(reflection);
        }
    }

    FinalizeRenderExecutionReportStatus(graphExecuted);

    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasFeatureRegistry())
    {
        RenderExecutionReceipt receipt =
            m_defaultRenderComposition->CollectExecutionReceipt(
                m_executionBuildIdentity);
        receipt.schemaVersion = RVX_RENDER_EXECUTION_RECEIPT_SCHEMA_VERSION;
        if (m_activeRenderPassResults != nullptr &&
            m_activeRenderPassResults->identity == m_activeRenderPassIdentity &&
            m_activeRenderPassIdentity.frameSequence ==
                receipt.frameIdentity.frameSequence)
        {
            const OpaqueSurfaceRouteExecutionEvidence& deferredRoute =
                m_activeRenderPassResults->deferredOpaqueRoute;
            receipt.deferredOpaque.available = deferredRoute.available;
            receipt.deferredOpaque.status =
                ToDeferredOpaqueExecutionStatus(deferredRoute.status);
            receipt.deferredOpaque.plannedPacketCount =
                deferredRoute.drawStats.plannedPacketCount;
            receipt.deferredOpaque.executedPacketCount =
                deferredRoute.drawStats.executedPacketCount;
        }
        const bool lightingPlanMatchesReceipt = m_lightingFrameOwner->GetLightingPlan() != nullptr &&
            m_lightingFrameOwner->GetLightingPlan()->IsValid() &&
            m_lightingFrameOwner->GetLightingPlan()->GetFrameIdentity() == receipt.frameIdentity &&
            m_lightingFrameOwner->GetLightingPlan()->GetViewIdentity() == receipt.viewIdentity &&
            m_lightManager != nullptr &&
            m_lightManager->IsLightingPlanBound() &&
            m_lightManager->GetLightingPlanIdentity() ==
                m_lightingFrameOwner->GetLightingPlan()->GetIdentityHash();
        const bool exactGraphExecutionSucceeded =
            receipt.executionSucceeded && graphExecuted && graphCompileValid;
        const bool activeRenderPassResultsMatchReceipt =
            m_activeRenderPassResults != nullptr &&
            m_activeRenderPassResults->identity == m_activeRenderPassIdentity &&
            m_activeRenderPassIdentity.frameSequence ==
                receipt.frameIdentity.frameSequence;
        if (activeRenderPassResultsMatchReceipt)
        {
            const OpaquePassDrawStats& toonStats =
                UsesDeferredOpaquePath(receipt.resolvedRecipe)
                    ? m_activeRenderPassResults->deferredOpaqueRoute.drawStats
                    : m_activeRenderPassResults->opaqueStats;
            const bool observedToonWork =
                toonStats.toonMaterialCount != 0 ||
                toonStats.toonDrawCount != 0 ||
                toonStats.toonFallbackDrawCount != 0;
            if (observedToonWork)
            {
                RenderToonLightingExecutionReceipt toon;
                toon.requested = true;
                toon.pipelineReady =
                    toonStats.planValidated &&
                    toonStats.toonProgramFamilyHash != 0;
                toon.inputsReady =
                    toonStats.toonMaterialCount != 0 &&
                    toonStats.materialTableSchemaVersion != 0 &&
                    toonStats.materialTableContentHash != 0;
                toon.executed =
                    exactGraphExecutionSucceeded &&
                    toonStats.toonDrawCount != 0;
                toon.programFamilyHash = toonStats.toonProgramFamilyHash;
                toon.materialCount = toonStats.toonMaterialCount;
                toon.drawCount = toonStats.toonDrawCount;
                toon.forwardShadedDrawCount =
                    receipt.resolvedRecipe ==
                            RenderPipelineRecipe::ForwardStandard
                        ? toonStats.toonDrawCount
                        : 0;
                toon.deferredShadedDrawCount =
                    UsesDeferredOpaquePath(receipt.resolvedRecipe)
                        ? toonStats.toonDrawCount
                        : 0;
                // The shared Toon program has no StandardLit compatibility
                // branch. A resource fallback remains explicit and invalid.
                toon.standardLitFallbackCount = 0;
                toon.materialFallbackCount =
                    toonStats.toonFallbackDrawCount;
                toon.bandsApplied = toon.executed;
                toon.specularThresholdApplied = toon.executed;
                toon.rimApplied = toon.executed;
                toon.shadowTintApplied = toon.executed;
                toon.materialTableSchemaVersion =
                    toonStats.materialTableSchemaVersion;
                toon.materialTableContentHash =
                    toonStats.materialTableContentHash;
                receipt.toonLighting = std::move(toon);
            }
        }
        const RenderDeformationFrameIdentity activeDeformationIdentity =
            MakeRenderDeformationFrameIdentity(m_activeRenderPassIdentity);
        const bool deformationResourcesMatchReceipt =
            activeRenderPassResultsMatchReceipt && m_renderGraph != nullptr &&
            m_activeRenderDeformationResources != nullptr &&
            m_activeRenderDeformationResources->MatchesIdentity(
                activeDeformationIdentity) &&
            m_activeRenderDeformationResources->MatchesGraphProvenance(
                *m_renderGraph);
        bool deformationExecutionEvidenceValid = false;
        if (deformationResourcesMatchReceipt)
        {
            const RenderDeformationFrameResources& resources =
                *m_activeRenderDeformationResources;
            RenderDeformationExecutionReceipt deformation;
            deformation.deformationContentHash = resources.GetContentHash();
            deformation.skinnedObjectCount = static_cast<uint32>(
                resources.GetSlices().size());
            deformation.paletteMatrixCount = resources.GetMatrixCount();
            deformation.previousPaletteObjectCount = static_cast<uint32>(
                std::count_if(
                    resources.GetSlices().begin(),
                    resources.GetSlices().end(),
                    [](const RenderDeformationPaletteSlice& slice)
                    {
                        return slice.previousValid;
                    }));
            deformation.currentPaletteBufferReady =
                resources.GetMatrixCount() != 0 &&
                resources.GetCurrentPaletteBuffer() != nullptr &&
                resources.GetCurrentPaletteHandle().IsValid();
            deformation.previousPaletteBufferReady =
                resources.GetMatrixCount() != 0 &&
                resources.GetPreviousPaletteBuffer() != nullptr &&
                resources.GetPreviousPaletteHandle().IsValid();

            const OpaquePassDrawStats& opaqueDeformationStats =
                UsesDeferredOpaquePath(receipt.resolvedRecipe)
                    ? m_activeRenderPassResults->deferredOpaqueRoute.drawStats
                    : m_activeRenderPassResults->opaqueStats;
            const ShadowPassStats& shadowDeformationStats =
                m_activeRenderPassResults->shadowStats;
            const ObjectVelocityPassStats& velocityDeformationStats =
                m_activeRenderPassResults->objectVelocityStats;
            deformation.opaqueSkinnedDrawCount =
                opaqueDeformationStats.skinnedDrawCount;
            deformation.shadowSkinnedDrawCount =
                shadowDeformationStats.skinnedDrawCount;
            deformation.velocitySkinnedDrawCount =
                velocityDeformationStats.skinnedDrawCount;
            deformation.velocityPreviousPaletteDrawCount =
                velocityDeformationStats.previousPaletteBoundDrawCount;

            const auto validatesCurrentPaletteDraws =
                [&resources](uint32 skinnedDrawCount,
                             uint32 currentPaletteBoundDrawCount,
                             uint64 contentHash) noexcept
            {
                return skinnedDrawCount == 0 ||
                    (contentHash == resources.GetContentHash() &&
                     currentPaletteBoundDrawCount == skinnedDrawCount);
            };
            deformationExecutionEvidenceValid =
                deformation.IsStructurallyValid() &&
                validatesCurrentPaletteDraws(
                    opaqueDeformationStats.skinnedDrawCount,
                    opaqueDeformationStats.currentPaletteBoundDrawCount,
                    opaqueDeformationStats.deformationContentHash) &&
                validatesCurrentPaletteDraws(
                    shadowDeformationStats.skinnedDrawCount,
                    shadowDeformationStats.currentPaletteBoundDrawCount,
                    shadowDeformationStats.deformationContentHash) &&
                validatesCurrentPaletteDraws(
                    velocityDeformationStats.skinnedDrawCount,
                    velocityDeformationStats.currentPaletteBoundDrawCount,
                    velocityDeformationStats.deformationContentHash) &&
                (velocityDeformationStats.skinnedDrawCount == 0 ||
                 velocityDeformationStats.previousPaletteBoundDrawCount ==
                     velocityDeformationStats.skinnedDrawCount);
            receipt.deformation = deformation;
        }
        if (lightingPlanMatchesReceipt)
        {
            const LightingFramePlanCapacityEvidence& capacity =
                m_lightingFrameOwner->GetLightingPlan()->GetCapacityEvidence();
            RenderLightingExecutionReceipt lighting;
            const auto hasLightingConsumer =
                [this, activeRenderPassResultsMatchReceipt](
                    uint64 lightingPlanIdentity,
                    bool requireDirectionalShadow,
                    bool requireTextureIBL) noexcept
            {
                if (!activeRenderPassResultsMatchReceipt)
                {
                    return false;
                }
                return std::any_of(
                    m_activeRenderPassResults->lightingSurfaceEvidence.begin(),
                    m_activeRenderPassResults->lightingSurfaceEvidence.end(),
                    [this, lightingPlanIdentity,
                     requireDirectionalShadow,
                     requireTextureIBL](
                        const RenderLightingSurfaceExecutionEvidence& evidence)
                    {
                        return m_activeRenderPassResults->HasLightingSurfaceExecution(evidence) &&
                            evidence.lightingPlanIdentity ==
                                lightingPlanIdentity &&
                            (!requireDirectionalShadow ||
                             evidence.directionalShadowBound) &&
                            (!requireTextureIBL ||
                             (evidence.textureIBLBound &&
                              evidence.exactIBLViews));
                    });
            };
            lighting.lightingPlanIdentity =
                m_lightingFrameOwner->GetLightingPlan()->GetIdentityHash();
            lighting.sceneLightStateHash =
                m_lightingFrameOwner->GetLightingPlan()->GetSceneLightStateHash();
            if (const LightingLightCandidate* primary =
                    m_lightingFrameOwner->GetLightingPlan()->GetPrimaryDirectionalLight();
                primary != nullptr)
            {
                lighting.primaryDirectionalLightId = primary->lightId;
            }
            lighting.pointLightRequestedCount =
                capacity.requestedPointLightCount;
            lighting.pointLightAdmittedCount =
                capacity.selectedPointLightCount;
            lighting.pointLightCapacity = capacity.pointLightCapacity;
            lighting.pointLightOverflowCount =
                capacity.overflowPointLightCount;
            lighting.spotLightRequestedCount =
                capacity.requestedSpotLightCount;
            lighting.spotLightAdmittedCount =
                capacity.selectedSpotLightCount;
            lighting.spotLightCapacity = capacity.spotLightCapacity;
            lighting.spotLightOverflowCount =
                capacity.overflowSpotLightCount;
            lighting.csmRequested =
                m_lightingFrameOwner->GetLightingPlan()->GetCSMRequest().requested;
            lighting.csmInputsReady =
                m_lightingFrameOwner->GetLightingPlan()->GetCSMRequest().inputsReady;
            const uint32 plannedCascadeCount =
                m_lightingFrameOwner->GetLightingPlan()->GetCSMRequest().cascadeCount;
            lighting.csmExecutionReady = exactGraphExecutionSucceeded &&
                lighting.csmInputsReady &&
                activeRenderPassResultsMatchReceipt &&
                m_activeRenderPassResults->directionalShadowOutput.enabled &&
                m_activeRenderPassResults->directionalShadowOutput.shadowMap.IsValid() &&
                m_activeRenderPassResults->shadowStats.configuredCascadeCount ==
                    plannedCascadeCount &&
                m_activeRenderPassResults->shadowStats.declaredCascadeResourceCount ==
                    plannedCascadeCount &&
                m_activeRenderPassResults->shadowStats.resolvedCascadeViewCount ==
                    plannedCascadeCount &&
                m_activeRenderPassResults->directionalShadowOutput.IsCompatibleWith(
                    m_activeRenderPassIdentity,
                    lighting.lightingPlanIdentity) &&
                hasLightingConsumer(
                    lighting.lightingPlanIdentity, true, false);
            lighting.iblRequested =
                m_lightingFrameOwner->GetLightingPlan()->GetIBLRequest().requested;
            lighting.iblInputsReady =
                m_lightingFrameOwner->GetLightingPlan()->GetIBLRequest().inputsReady;
            lighting.iblExecutionReady = exactGraphExecutionSucceeded &&
                lighting.iblInputsReady &&
                hasLightingConsumer(
                    lighting.lightingPlanIdentity, false, true);
            receipt.lighting = lighting;
        }
        const bool ambientOcclusionFeatureExecuted = std::any_of(
            receipt.features.begin(),
            receipt.features.end(),
            [](const RenderFeatureExecutionReceipt& feature)
            {
                return feature.featureId ==
                           BuiltinRenderFeatureIds::AmbientOcclusion &&
                       feature.readiness.executed &&
                       feature.graphPassCount != 0 &&
                       feature.executedGraphPassCount ==
                           feature.graphPassCount;
            });
        if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasAmbientOcclusion())
        {
            receipt.ambientOcclusion =
                m_defaultRenderComposition->AmbientOcclusionGetLastExecutionReceipt();
        }
        if (receipt.ambientOcclusion.requested &&
            activeRenderPassResultsMatchReceipt)
        {
            const RenderLightingSurfaceRoute route =
                UsesDeferredOpaquePath(receipt.resolvedRecipe)
                    ? RenderLightingSurfaceRoute::DeferredOpaque
                    : RenderLightingSurfaceRoute::ForwardOpaque;
            const RenderLightingSurfaceExecutionEvidence& evidence =
                m_activeRenderPassResults->lightingSurfaceEvidence[
                    static_cast<size_t>(route)];
            if (m_activeRenderPassResults->HasLightingSurfaceExecution(evidence) && evidence.route == route)
            {
                receipt.ambientOcclusion.lightingConsumerExecuted = true;
                receipt.ambientOcclusion.lightingAOFieldContentHash =
                    evidence.ambientOcclusionFieldContentHash;
            }
        }
        const bool ambientOcclusionExecutionEvidenceValid =
            receipt.ambientOcclusion.IsEmpty() ||
            (exactGraphExecutionSucceeded &&
             ambientOcclusionFeatureExecuted &&
             receipt.ambientOcclusion.IsStructurallyValid());
        const bool postProcessFeatureExecuted = std::any_of(
            receipt.features.begin(),
            receipt.features.end(),
            [](const RenderFeatureExecutionReceipt& feature)
            {
                return feature.featureId ==
                           BuiltinRenderFeatureIds::PostProcessPipeline &&
                       feature.readiness.executed &&
                       feature.graphPassCount != 0 &&
                       feature.executedGraphPassCount ==
                           feature.graphPassCount;
            });
        if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasPostProcessPipeline())
        {
            receipt.postProcess =
                m_defaultRenderComposition->PostProcessGetLastExecutionReceipt();
            receipt.toonOutline =
                m_defaultRenderComposition->PostProcessGetLastToonOutlineExecutionReceipt();
        }
        bool hybridRayTracingExecutionEvidenceValid = true;
        if (m_hybridRayTracingFramePlan.has_value())
        {
            const HybridRayTracingFramePlan& plan =
                *m_hybridRayTracingFramePlan;
            const bool hybridResultsMatchReceipt =
                activeRenderPassResultsMatchReceipt &&
                plan.GetFrameIdentity() == receipt.frameIdentity &&
                plan.GetViewIdentity() == receipt.viewIdentity;
            RayTracedShadowPassStats shadowStats{};
            RayTracedReflectionPassStats reflectionStats{};
            RayTracedReflectionDenoisePassStats denoiseStats{};
            RayTracedReflectionCompositePassStats compositeStats{};
            if (hybridResultsMatchReceipt)
            {
                shadowStats =
                    m_activeRenderPassResults->rayTracedShadowStats;
                reflectionStats =
                    m_activeRenderPassResults->rayTracedReflectionStats;
                denoiseStats =
                    m_activeRenderPassResults
                        ->rayTracedReflectionDenoiseStats;
                compositeStats =
                    m_activeRenderPassResults
                        ->rayTracedReflectionCompositeStats;
            }
            RenderHybridRayTracingExecutionReceipt& hybrid =
                receipt.hybridRayTracing;
            hybrid.available = true;
            hybrid.planIdentityHash = plan.GetIdentityHash();
            hybrid.scenePreparationGeneration =
                plan.GetRayTracingScenePreparationGeneration();
            hybrid.sceneStructuralHash =
                plan.GetRayTracingSceneStructuralHash();
            hybrid.frameIdentity = plan.GetFrameIdentity();
            hybrid.viewIdentity = plan.GetViewIdentity();
            hybrid.fullResolution = plan.GetReflectionExtent().fullResolution;
            hybrid.halfResolution = plan.GetReflectionExtent().halfResolution;
            hybrid.historyResetReasons = plan.GetReflectionHistoryReset();
            hybrid.recipe = plan.GetRecipe();
            hybrid.quality = plan.GetQuality();
            hybrid.profileHash = plan.GetProfileHash();
            hybrid.shadowRoute =
                ToPublicHybridShadowRoute(plan.GetShadowRoute());
            hybrid.reflectionRoute =
                ToPublicHybridReflectionRoute(plan.GetReflectionRoute());
            hybrid.graphExecutionSucceeded =
                exactGraphExecutionSucceeded && hybridResultsMatchReceipt;
            hybrid.shadowDispatchRecorded = shadowStats.dispatchRecorded;
            hybrid.reflectionDispatchRecorded =
                reflectionStats.dispatchRecorded;
            hybrid.spatialDenoiseRecorded = denoiseStats.denoiseRecorded;
            hybrid.temporalResolveRecorded =
                reflectionStats.temporalResolveRecorded;
            hybrid.compositeRecorded = compositeStats.compositeRecorded;
            hybrid.compositeUsedDenoisedSource =
                compositeStats.source ==
                    RayTracedReflectionCompositeSource::DenoisedReflection &&
                compositeStats.denoisedSourceUsed;
            hybridRayTracingExecutionEvidenceValid =
                hybrid.IsStructurallyValid() &&
                hybrid.graphExecutionSucceeded &&
                hybrid.shadowDispatchRecorded &&
                hybrid.reflectionDispatchRecorded &&
                hybrid.spatialDenoiseRecorded &&
                hybrid.temporalResolveRecorded &&
                hybrid.compositeRecorded &&
                hybrid.compositeUsedDenoisedSource;
        }
        else if (receipt.resolvedRecipe ==
                 RenderPipelineRecipe::HybridRayTracing)
        {
            hybridRayTracingExecutionEvidenceValid = false;
        }
        const bool postProcessExecutionEvidenceValid =
            exactGraphExecutionSucceeded && postProcessFeatureExecuted &&
            receipt.postProcess.IsStructurallyValid();
        const bool toonLightingExecutionEvidenceValid =
            receipt.toonLighting.IsEmpty() ||
            (exactGraphExecutionSucceeded &&
             receipt.toonLighting.IsStructurallyValid());
        const bool toonOutlineExecutionEvidenceValid =
            receipt.toonOutline.IsEmpty() ||
            (exactGraphExecutionSucceeded && postProcessFeatureExecuted &&
             receipt.toonOutline.IsStructurallyValid() &&
             (!receipt.toonOutline.IsExecutionReady() ||
              (receipt.toonLighting.IsExecutionReady() &&
               receipt.toonOutline.materialTableContentHash ==
                   receipt.toonLighting.materialTableContentHash)));
        bool localIrradianceEvidenceValid = !m_environmentIBLStats.localIrradianceRequested;
        if (m_environmentIBLStats.localIrradianceRequested &&
            m_environmentIBLStats.localIrradianceReady && exactGraphExecutionSucceeded &&
            activeRenderPassResultsMatchReceipt && receipt.lighting.iblExecutionReady &&
            UsesDeferredOpaquePath(receipt.resolvedRecipe))
        {
            if (const auto* pass = FindCompositionPass<DeferredLightingPass>())
            {
                const auto stats = pass->GetStats();
                localIrradianceEvidenceValid = stats.localIrradianceBound &&
                    stats.graphIdentity == m_activeRenderPassIdentity.graphIdentity &&
                    stats.graphRecordingGeneration == m_activeRenderPassIdentity.graphRecordingGeneration;
                if (localIrradianceEvidenceValid)
                {
                    m_environmentIBLStats.localIrradianceExecutedFrame = receipt.frameIdentity.frameSequence;
                }
            }
        }
        receipt.executionSucceeded = receipt.executionSucceeded &&
            graphExecuted && graphCompileValid && localIrradianceEvidenceValid &&
            deformationExecutionEvidenceValid &&
            ambientOcclusionExecutionEvidenceValid &&
            postProcessExecutionEvidenceValid &&
            toonLightingExecutionEvidenceValid &&
            toonOutlineExecutionEvidenceValid &&
            hybridRayTracingExecutionEvidenceValid;
        receipt.presented = false;
        receipt.succeeded = false;
        if (!receipt.executionSucceeded && receipt.diagnostic.empty())
        {
            receipt.diagnostic = !localIrradianceEvidenceValid
                ? "Local diffuse irradiance did not execute for the requested frame and graph"
                : !deformationExecutionEvidenceValid
                ? "Render deformation execution evidence did not match the active graph recording"
                : !ambientOcclusionExecutionEvidenceValid
                    ? "Ambient-occlusion execution evidence did not match its opaque lighting consumer"
                : !postProcessExecutionEvidenceValid
                    ? "Post-process execution evidence did not match the active graph recording"
                : !toonLightingExecutionEvidenceValid
                    ? "Toon lighting execution evidence did not match the active opaque recording"
                : !toonOutlineExecutionEvidenceValid
                    ? "Toon outline execution evidence did not match its material table or post-process recording"
                : !hybridRayTracingExecutionEvidenceValid
                    ? "Hybrid ray-tracing execution evidence did not match its frozen plan"
                : executionSkippedReason != nullptr
                    ? executionSkippedReason
                    : "Render feature execution did not complete";
        }
        m_lastAttemptedRenderExecutionReceipt = receipt;
        if (m_qualificationCaptureBridge.GetDiagnostics().state ==
            QualificationCaptureState::Recorded)
        {
            // Receipt identity does not exist while RenderGraph records. Bind
            // it only after executor/feature evidence has accepted this exact
            // graph; a failed optional capture never rewrites normal frame
            // execution truth.
            if (!m_qualificationCaptureBridge.FinalizeExecutionReceipt(receipt))
            {
                RVX_RENDER_WARN(
                    "SceneRenderer: RenderQuality qualification capture rejected final execution receipt");
            }
        }
        if (performanceFramePrepared &&
            !m_qualityPerformanceSession.BindExecutionReceipt(receipt))
        {
            RVX_RENDER_WARN(
                "SceneRenderer: GFX24 performance session rejected the exact execution receipt");
        }
        if (receipt.executionSucceeded && receipt.IsStructurallyValid())
        {
            if (m_pendingReflectionDiagnostics.has_value() &&
                m_pendingReflectionDiagnostics->frameSequence !=
                    receipt.frameIdentity.frameSequence)
            {
                // A finalization result from another accepted frame is never
                // allowed to cross the receipt/presentation boundary.
                m_pendingReflectionDiagnostics.reset();
            }
            m_pendingRenderExecutionReceipt = receipt;
        }
        else
        {
            m_qualificationCaptureBridge.RejectPending();
            m_pendingRenderExecutionReceipt.reset();
            m_pendingReflectionDiagnostics.reset();
        }
    }

    {
        const ScopedRenderSetupMeasurement measure("Diagnostics.Recording");
        RefreshFrameDiagnostics(true,
                                graphExecuted && graphCompileValid,
                                true,
                                true,
                                executionSkippedReason);
    }

    if (m_gpuDrivenFrameOwner->m_gpuDrivenFrameFailure)
    {
        return;
    }

    if (!m_loggedInitialRenderGraphStats && m_renderGraph)
    {
        m_loggedInitialRenderGraphStats = true;
        const auto& stats = m_renderGraph->GetCompileStats();
        RVX_CORE_INFO("RenderGraph stats: {} passes ({} culled), {} barriers, memory savings: {:.1f}%",
                      stats.totalPasses, stats.culledPasses, stats.barrierCount,
                      stats.GetMemorySavingsPercent());
    }

    if (m_transientResourcePool)
    {
        m_transientResourcePool->EndFrame();
    }
}

void SceneRenderer::ApplyRayTracingBudget(ShadowPassConfig& shadowConfig,
                                          RayTracedReflectionPassConfig& reflectionConfig,
                                          RayTracedReflectionDenoisePassConfig& denoiseConfig,
                                          bool shadowRequested,
                                          bool reflectionRequested,
                                          bool denoiseRequested)
{
    if (auto* shadow = FindCompositionPass<RayTracedShadowPass>())
    {
        shadow->RefreshCompletionDiagnostics();
    }
    m_rayTracingFrameOwner->ApplyBudget(
        m_viewData.viewportWidth, m_viewData.viewportHeight,
        GetRayTracedShadowStats(), GetRayTracedReflectionStats(),
        shadowConfig, reflectionConfig, denoiseConfig,
        shadowRequested, reflectionRequested, denoiseRequested);
}

bool SceneRenderer::PrepareLightingFramePlan(std::string& outDiagnostic)
{
    LightingFrameInput input{m_renderScene, m_viewData, m_shadowPassConfig};
    input.resources = m_renderResourceRegistry;
    input.particles = FindCompositionPass<ParticleFeaturePass>();
    input.environmentIBLRequested = m_environmentIBLRequested;
    return m_lightingFrameOwner->PrepareLighting(input, outDiagnostic);
}


bool SceneRenderer::PrepareLocalShadowPlans(std::string& outDiagnostic)
{
    return m_lightingFrameOwner->PrepareLocalShadows(outDiagnostic,
        m_renderScene.GetSettings().shadows.localStudy == RenderLocalShadowStudy::FullCapacity);
}


bool SceneRenderer::PrepareReflectionFramePlan(std::string& outDiagnostic)
{
    ReflectionFrameInput input{m_renderScene, m_viewData,
        m_lightingFrameOwner->GetLightingPlan(), m_pipelineCache.get()};
    return m_reflectionFrameOwner->Prepare(input, outDiagnostic);
}


void SceneRenderer::PreparePassesForFrame()
{
    if (m_defaultRenderComposition) m_defaultRenderComposition->ResetLocalShadowRecording();
    m_lightingFramePlanFailureReason.clear();
    if (!PrepareLightingFramePlan(m_lightingFramePlanFailureReason))
    {
        RVX_CORE_ERROR(
            "SceneRenderer: LightingFramePlan preparation failed: {}",
            m_lightingFramePlanFailureReason);
        m_lightingFrameOwner->ClearLightingPlan();
    }

    m_localShadowPlanFailureReason.clear();
    if (!PrepareLocalShadowPlans(m_localShadowPlanFailureReason))
    {
        RVX_CORE_ERROR(
            "SceneRenderer: local-shadow planning failed: {}",
            m_localShadowPlanFailureReason);
        m_lightingFrameOwner->ClearLocalShadowPlan();
        m_lightingFrameOwner->ClearLocalShadowAtlasPlan();
    }

    m_reflectionFramePlanFailureReason.clear();
    if (!PrepareReflectionFramePlan(m_reflectionFramePlanFailureReason))
    {
        RVX_CORE_ERROR(
            "SceneRenderer: ReflectionFramePlan preparation failed: {}",
            m_reflectionFramePlanFailureReason);
        m_reflectionFrameOwner->ClearPlan();
    }

    m_primaryDirectionalLight = {};
    m_primaryDirectionalLight.intensity = 0.0f;
    m_primaryDirectionalLight.color = Vec3(0.0f);
    if (m_lightingFrameOwner->GetLightingPlan())
    {
        if (const LightingLightCandidate* primary =
                m_lightingFrameOwner->GetLightingPlan()->GetPrimaryDirectionalLight();
            primary != nullptr)
        {
            m_primaryDirectionalLight.selected = true;
            m_primaryDirectionalLight.castsShadow = primary->castsShadows;
            m_primaryDirectionalLight.direction = primary->direction;
            m_primaryDirectionalLight.color = primary->color;
            m_primaryDirectionalLight.intensity =
                primary->normalizedIntensity;
        }
    }
    m_viewData.directionalLightDirection = m_primaryDirectionalLight.direction;
    m_viewData.directionalLightIntensity = m_primaryDirectionalLight.intensity;
    m_viewData.directionalLightColor = m_primaryDirectionalLight.color;
    m_viewData.directionalShadowEnabled = 0;
    m_viewData.directionalShadowCascadeCount = 0;
    m_viewData.directionalShadowCascadeSplits = Vec4(0.0f, 0.0f, 0.0f, 0.0f);
    m_viewData.directionalShadowCascadeFadeDistances = Vec4(0.0f, 0.0f, 0.0f, 0.0f);
    m_viewData.directionalShadowViewProjection = Mat4Identity();
    m_viewData.directionalShadowInvMapSize = 0.0f;
    m_viewData.directionalShadowFilterRadiusTexels = 1.0f;
    m_viewData.directionalShadowNormalBias = 0.0f;
    m_viewData.rayTracedShadowEnabled = 0;
    m_viewData.rayTracedShadowFilterRadiusPixels = 1.0f;
    m_viewData.rayTracedShadowMode = RayTracedShadowMode::ComplementRaster;

    if (FindCompositionPass<RayTracedShadowPass>())
    {
        FindCompositionPass<RayTracedShadowPass>()->SetRayTracingScene(m_rayTracingFrameOwner->GetManager());
    }
    if (FindCompositionPass<CameraVelocityPass>())
    {
        FindCompositionPass<CameraVelocityPass>()->SetEnabled(false);
    }
    if (FindCompositionPass<ObjectVelocityPass>())
    {
        FindCompositionPass<ObjectVelocityPass>()->SetEnabled(false);
    }
    if (FindCompositionPass<RayTracedReflectionPass>())
    {
        FindCompositionPass<RayTracedReflectionPass>()->SetEnabled(false);
        FindCompositionPass<RayTracedReflectionPass>()->SetRayTracingScene(m_rayTracingFrameOwner->GetManager());
    }
    if (FindCompositionPass<RayTracedReflectionDenoisePass>())
    {
        FindCompositionPass<RayTracedReflectionDenoisePass>()->SetEnabled(false);
        FindCompositionPass<RayTracedReflectionDenoisePass>()->SetReflectionSource(FindCompositionPass<RayTracedReflectionPass>());
    }
    if (FindCompositionPass<RayTracedReflectionCompositePass>())
    {
        FindCompositionPass<RayTracedReflectionCompositePass>()->SetEnabled(false);
        FindCompositionPass<RayTracedReflectionCompositePass>()->SetReflectionSource(FindCompositionPass<RayTracedReflectionPass>());
        FindCompositionPass<RayTracedReflectionCompositePass>()->SetDenoisedReflectionSource(FindCompositionPass<RayTracedReflectionDenoisePass>());
    }

    if (m_lightingFramePlanFailureReason.empty() && !m_localShadowPlanFailureReason.empty())
    {
        m_lightingFramePlanFailureReason = m_localShadowPlanFailureReason;
    }
    m_lightingFrameOwner->UploadLighting(
        {m_lightManager.get(), m_clusteredLighting.get(), m_pipelineCache.get()},
        m_viewData, m_localLightingStats, m_clusteredLightingStats,
        m_lightingFramePlanFailureReason);
}

void SceneRenderer::EnsureDepthBuffer(uint32_t width, uint32_t height)
{
    if (width == 0 || height == 0)
        return;

    // Check if we need to create or resize the depth buffer
    if (!m_depthTexture || m_depthWidth != width || m_depthHeight != height)
    {
        IRHIDevice* device = m_renderContext ? m_renderContext->GetDevice() : nullptr;
        if (!device)
            return;

        RVX_CORE_DEBUG("SceneRenderer: Creating depth buffer {}x{}", width, height);

        // Create depth texture
        RHITextureDesc depthDesc;
        depthDesc.width = width;
        depthDesc.height = height;
        depthDesc.depth = 1;
        depthDesc.mipLevels = 1;
        depthDesc.arraySize = 1;
        depthDesc.format = PipelineCache::GetDefaultDepthStencilFormat();
        depthDesc.dimension = RHITextureDimension::Texture2D;
        depthDesc.usage = RHITextureUsage::DepthStencil |
            RHITextureUsage::ShaderResource | RHITextureUsage::CopySrc;
        depthDesc.SetOptimizedClearDepthStencil({
            m_pipelineCache ? m_pipelineCache->GetDepthClearValue()
                            : PipelineCache::GetDepthClearValue(false),
            0});
        depthDesc.debugName = "SceneDepthBuffer";

        m_depthTexture = device->CreateTexture(depthDesc);
        if (!m_depthTexture)
        {
            RVX_CORE_ERROR("SceneRenderer: Failed to create depth buffer");
            return;
        }

        // Create depth texture view
        RHITextureViewDesc viewDesc;
        viewDesc.format = PipelineCache::GetDefaultDepthStencilFormat();
        viewDesc.dimension = RHITextureDimension::Texture2D;
        viewDesc.subresourceRange = RHISubresourceRange::All();
        viewDesc.subresourceRange.aspect = RHITextureAspect::Depth;
        viewDesc.type = RHITextureViewType::DepthStencil;
        viewDesc.debugName = "SceneDepthBufferView";

        m_depthTextureView = device->CreateTextureView(m_depthTexture.Get(), viewDesc);
        if (!m_depthTextureView)
        {
            RVX_CORE_ERROR("SceneRenderer: Failed to create depth buffer view");
            m_depthTexture.Reset();
            return;
        }

        m_depthWidth = width;
        m_depthHeight = height;
        m_depthAccessSnapshot = MakeRHITextureAccessSnapshot(
            RHIResourceState::Undefined,
            RHIShaderStage::None,
            GPUQueueDomain::Graphics,
            RHIContentValidity::Invalid);

        RVX_CORE_INFO("SceneRenderer: Created depth buffer {}x{}", width, height);
    }
}

void SceneRenderer::PrepareRayTracingScene()
{
    const auto* shadowPass = FindCompositionPass<RayTracedShadowPass>();
    const bool transport = m_diffuseGIEnabled &&
        (!m_renderScene.GetSettings().rayTracing.enableSceneGI || m_preparedSceneDraws->HasSceneGIReceivers());
    const bool requested = ShouldPrepareRayTracingScene(
        m_renderScene.GetSettings().pipelineRequest.recipe,
        transport,
        shadowPass != nullptr && shadowPass->IsRequestedEnabled(),
        m_postProcessSettings.enableRayTracedReflections &&
            FindCompositionPass<RayTracedReflectionPass>() != nullptr);
    m_rayTracingFrameOwner->Prepare(
        m_renderScene, m_renderResourceRegistry,
        m_renderContext ? RenderContextInternalAccess::GetSubmissionTracker(
                              *m_renderContext) : nullptr,
        m_preparedSceneDraws->coarseCandidateObjectIndices,
        requested, transport);
}

RayTracingSceneRecordInput SceneRenderer::AddRayTracingSceneBuildPass()
{
    const bool required = (m_renderScene.GetSettings().rayTracing.enableSceneGI &&
                           m_preparedSceneDraws->HasSceneGIReceivers()) ||
        (m_diffuseGIEnabled && !m_preparedSceneDraws->opaqueDrawItems.empty()) ||
        (m_hybridRayTracingFramePlan &&
         (m_hybridRayTracingFramePlan->GetShadowRoute() ==
              HybridRayTracingShadowRoute::RayTraced ||
          m_hybridRayTracingFramePlan->GetReflectionRoute() ==
              HybridRayTracingReflectionRoute::RayTraced));
    return m_rayTracingFrameOwner->AddBuildPass(m_renderGraph.get(), required);
}

void SceneRenderer::AddGPUDrivenCullingPass(
    const RenderPassRecordIdentity& recordIdentity)
{
    m_gpuDrivenFrameOwner->AddGPUDrivenCullingPass(
        recordIdentity, m_renderGraph.get(), m_gpuSceneUploader.get(), m_pipelineCache.get(),
        m_submissionBatch.get(), m_renderContext, m_viewData, m_gpuDrivenCullingEnabled,
        m_renderPolicyDiagnostics);
}

void SceneRenderer::CommitGPUDrivenAccessSnapshots()
{
    m_gpuDrivenFrameOwner->CommitGPUDrivenAccessSnapshots(
        m_renderGraph.get(), m_renderPolicyDiagnostics);
}

namespace
{
    /**
     * @brief Creates a deterministic first writer for a transient color target.
     *
     * Transient scene inputs must never rely on allocation contents. Scene
     * color needs a stable value when Opaque fails closed, while the temporal
     * reactive mask uses zero as the identity until a later feature writes
     * unstable pixels.
     */
    void AddColorInitializationPass(RenderGraph& graph,
                                    RGTextureHandle colorTarget,
                                    RHIClearColor clearColor,
                                    const char* passName,
                                    const char* viewName)
    {
        struct ColorInitializationPassData
        {
            RGTextureHandle colorTarget{};
            RGTextureViewHandle colorTargetView{};
        };

        graph.AddPass<ColorInitializationPassData>(
            passName,
            RenderGraphPassType::Graphics,
            [colorTarget, viewName](RenderGraphBuilder& builder,
                                    ColorInitializationPassData& data)
            {
                if (!colorTarget.IsValid())
                {
                    return;
                }

                const RHITextureDesc* const colorDesc =
                    builder.GetTextureDesc(colorTarget);
                if (colorDesc == nullptr)
                {
                    return;
                }

                RHITextureViewDesc colorViewDesc;
                colorViewDesc.format = colorDesc->format;
                colorViewDesc.dimension = colorDesc->dimension;
                colorViewDesc.subresourceRange = RHISubresourceRange::All();
                colorViewDesc.type = RHITextureViewType::RenderTarget;
                colorViewDesc.debugName = viewName;

                data.colorTarget = colorTarget;
                data.colorTargetView = builder.CreateTextureView(
                    colorTarget, colorViewDesc);
                data.colorTargetView = builder.Write(
                    data.colorTargetView,
                    MakeRGAccessDesc(
                        RHIResourceState::RenderTarget,
                        RHIShaderStage::None));
                if (!data.colorTargetView.IsValid())
                {
                    data.colorTarget = {};
                }
            },
            [clearColor](const ColorInitializationPassData& data,
                         RenderGraphPassContext& context)
            {
                if (!data.colorTarget.IsValid() ||
                    !data.colorTargetView.IsValid())
                {
                    context.MarkExecutionFailed(
                        "Color initialization pass has invalid graph resources");
                    return;
                }

                RHITexture* const colorTexture =
                    context.GetTexture(data.colorTarget);
                RHITextureView* const colorView =
                    context.GetTextureView(data.colorTargetView);
                if (colorTexture == nullptr || colorView == nullptr)
                {
                    context.MarkExecutionFailed(
                        "Color initialization pass could not resolve graph resources");
                    return;
                }

                RHIRenderPassDesc renderPassDesc;
                renderPassDesc.AddColorAttachment(
                    colorView,
                    RHILoadOp::Clear,
                    RHIStoreOp::Store,
                    clearColor);
                renderPassDesc.SetRenderArea(
                    0, 0, colorTexture->GetWidth(), colorTexture->GetHeight());
                RHICommandContext& commands = context.Commands();
                commands.BeginRenderPass(renderPassDesc);
                commands.EndRenderPass();
            });
    }

    void AddSceneColorInitializationPass(RenderGraph& graph,
                                         RGTextureHandle sceneColorTarget,
                                         RHIClearColor clearColor)
    {
        AddColorInitializationPass(
            graph,
            sceneColorTarget,
            clearColor,
            "SceneColorInitializePass",
            "SceneColorInitializeRTV");
    }

    void AddReactiveMaskInitializationPass(
        RenderGraph& graph,
        RGTextureHandle reactiveMaskTarget)
    {
        AddColorInitializationPass(
            graph,
            reactiveMaskTarget,
            RHIClearColor{0.0f, 0.0f, 0.0f, 0.0f},
            "ReactiveMaskInitializePass",
            "ReactiveMaskInitializeRTV");
    }
} // namespace

void SceneRenderer::UpdateEnvironmentIBLBindingDiagnostics(
    bool requested,
    bool textureIBLEnabled,
    std::string fallbackReason)
{
    m_environmentIBLStats.requested = requested;
    m_environmentIBLStats.textureIBLEnabled =
        requested && textureIBLEnabled;
    if (!requested || m_environmentIBLStats.textureIBLEnabled)
    {
        m_environmentIBLStats.fallbackReason.clear();
        return;
    }

    m_environmentIBLStats.fallbackReason = fallbackReason.empty()
        ? "PacketEnvironmentResourcesUnavailable"
        : std::move(fallbackReason);
}

void SceneRenderer::BuildRenderGraph()
{
    std::optional<ScopedRenderSetupMeasurement> section;
    section.emplace("Setup.Environment");
    // Freeze first-use queue ownership and compilation policy together.
    const IRHIDevice* const renderDevice =
        m_renderContext ? m_renderContext->GetDevice() : nullptr;
    const RayTracingSceneManager* const rayTracingScene =
        m_rayTracingFrameOwner->GetManager();
    // A multi-queue plan records all contexts before queue submission. A
    // fresh Vulkan TLAS must be built in the trace's recording context until
    // its exact storage has a prior accepted submission.
    const bool freshVulkanTLAS =
        renderDevice != nullptr &&
        renderDevice->GetBackendType() == RHIBackendType::Vulkan &&
        rayTracingScene != nullptr && rayTracingScene->GetStats().prepared &&
        !rayTracingScene->HasSubmittedCurrentTopLevelAS();
    // Begin single-queue diagnostics before even the first resource upload.
    // Changing queues at the capture tick would strand previous frame inputs
    // on Compute without a matching ownership release.
    m_recordedGraphQueuePolicy = (m_graphicsOnlyForPassDiagnostics ||
                                  m_qualityPerformanceSession.RequiresExactGraphicsFrame() ||
                                  freshVulkanTLAS)
        ? RGQueuePolicy::GraphicsOnly : RGQueuePolicy::PreferMultiQueue;
    m_featureCompositionFailureReason.clear();
    if (!m_lightingFrameOwner->GetLightingPlan() || !m_lightingFrameOwner->GetLightingPlan()->IsValid())
    {
        m_featureCompositionFailureReason =
            m_lightingFramePlanFailureReason.empty()
                ? "Renderer has no valid LightingFramePlan for this frame/view"
                : m_lightingFramePlanFailureReason;
        return;
    }
    // Policy and draw data are finalized before entering the graph. While
    // the owner realizes the view targets and lighting, copy only CPU values.
    // The task joins before the graph can execute, even on an early return.
    std::future<FrameRasterCopyCache::Staged> rasterCopies;
    const auto* const execution = m_viewData.renderFrameExecutionPlan;
    const auto* const batches = m_viewData.instanceBatchPlans;
    const auto* const prepared = m_preparedSceneDraws.get();
    if (!m_gpuDrivenCullingEnabled && prepared && execution &&
        execution == &m_renderPolicyDiagnostics.selectedPlan &&
        CanOverlapDirectPreparation(*prepared, *execution) &&
        execution->packetReferences.size() >= 4096 && batches &&
        m_viewData.renderDrawPlan == &prepared->drawPlan &&
        m_viewData.renderVisibility == &prepared->visibility)
    {
        try
        {
            if (!m_rasterCopyCache)
                m_rasterCopyCache = std::make_shared<FrameRasterCopyCache>();
            rasterCopies = std::async(std::launch::async | std::launch::deferred,
                [execution, batches, draws = m_preparedSceneDraws, cache = m_rasterCopyCache]
                {
                    return cache->Prepare(*execution, *batches, *draws);
                });
        }
        catch (const std::system_error&)
        {
            // Fall back to the synchronous snapshot factory.
        }
    }
    // RenderContext's logical frame slot may advance independently from the
    // physical RHI device slot used by the Direct resident streams. Freeze the
    // latter before graph recording and retain it through submission closure.
    IRHIDevice* const directReadbackDevice = m_renderContext
        ? m_renderContext->GetDevice() : nullptr;
    m_directOpaqueRasterReadbackSourceFrameSlot = directReadbackDevice
        ? directReadbackDevice->GetCurrentFrameIndex() : RVX_INVALID_INDEX;

    // Store RenderGraph and ViewCache pointers in ViewData so passes can access resources
    m_viewData.velocityTarget = {};
    m_viewData.reactiveMaskTarget = {};
    m_viewData.environmentSkyTexture = {};
    m_viewData.environmentIrradianceTexture = {};
    m_viewData.environmentPrefilteredTexture = {};
    m_viewData.environmentBRDFLUTTexture = {};
    m_viewData.localIrradianceTexture = {};
    m_viewData.exposureState = {};
    m_viewData.exposureStateSchemaVersion = 0;
    m_viewData.exposureStateStride = 0;
    m_viewData.exposureStateMode = RenderExposureMode::ManualEV100;
    m_viewData.exposureStateConfigurationHash = 0;
    m_viewData.exposureStateContentHash = 0;
    m_depthGraphHandle = {};
    m_backBufferGraphHandle = {};
    m_activeBackBufferIndex = RVX_INVALID_INDEX;
    m_frameExternalTextureAccesses.clear();
    const uint64 postProcessFrameCount = m_postProcessStats.frameCount + 1;
    m_postProcessStats = {};
    m_postProcessStats.frameCount = postProcessFrameCount;
    m_externalRenderTargetStats = {};
    m_externalRenderTargetStats.requested =
        m_externalRenderTarget.colorTarget != nullptr || m_externalRenderTarget.depthTarget != nullptr;

    EnvironmentIBLFrameResources environmentFrameResources;
    RHITextureViewRef irradianceView;
    RHITextureViewRef prefilteredView;
    RHITextureViewRef brdfLUTView;
    if (m_renderResourceRegistry && m_resourceViewCache && m_pipelineCache)
    {
        const RenderSkySnapshot& sky = m_renderScene.GetSky();
        const RenderTextureResourceData* skyTexture =
            m_renderResourceRegistry->ResolveTexture(sky.skyTexture);
        if (sky.mode == RenderSkyMode::Cubemap && skyTexture &&
            skyTexture->texture &&
            skyTexture->texture->GetDimension() == RHITextureDimension::TextureCube &&
            RetainRenderSubmissionResource(
                m_submissionBatch.get(), Ref<RefCounted>(skyTexture->texture)))
        {
            m_viewData.environmentSkyTexture = m_renderGraph->ImportTexture(
                skyTexture->texture, skyTexture->accessSnapshot);
            if (m_viewData.environmentSkyTexture.IsValid())
            {
                m_frameExternalTextureAccesses.push_back(
                    {sky.skyTexture, m_viewData.environmentSkyTexture});
            }
            m_renderGraph->SetExportState(
                m_viewData.environmentSkyTexture,
                RHIResourceState::ShaderResource);
        }

        const RenderEnvironmentSnapshot& environment =
            m_renderScene.GetEnvironment();
        const RenderTextureResourceData* irradiance =
            m_renderResourceRegistry->ResolveTexture(
                environment.irradianceTexture);
        const RenderTextureResourceData* prefiltered =
            m_renderResourceRegistry->ResolveTexture(
                environment.prefilteredTexture);
        const RenderTextureResourceData* brdfLUT =
            m_renderResourceRegistry->ResolveTexture(
                environment.brdfLutTexture);
        if (irradiance && irradiance->texture &&
            prefiltered && prefiltered->texture &&
            brdfLUT && brdfLUT->texture)
        {
            irradianceView = RHITextureViewRef(
                m_resourceViewCache->GetDefaultSRV(
                    irradiance->texture.Get()));
            prefilteredView = RHITextureViewRef(
                m_resourceViewCache->GetDefaultSRV(
                    prefiltered->texture.Get()));
            brdfLUTView = RHITextureViewRef(
                m_resourceViewCache->GetDefaultSRV(
                    brdfLUT->texture.Get()));

            const bool retained =
                RetainRenderSubmissionResource(
                    m_submissionBatch.get(),
                    Ref<RefCounted>(irradianceView)) &&
                RetainRenderSubmissionResource(
                    m_submissionBatch.get(),
                    Ref<RefCounted>(irradiance->texture)) &&
                RetainRenderSubmissionResource(
                    m_submissionBatch.get(),
                    Ref<RefCounted>(prefilteredView)) &&
                RetainRenderSubmissionResource(
                    m_submissionBatch.get(),
                    Ref<RefCounted>(prefiltered->texture)) &&
                RetainRenderSubmissionResource(
                    m_submissionBatch.get(),
                    Ref<RefCounted>(brdfLUTView)) &&
                RetainRenderSubmissionResource(
                    m_submissionBatch.get(),
                    Ref<RefCounted>(brdfLUT->texture));
            if (irradianceView && prefilteredView && brdfLUTView && retained)
            {
                m_viewData.environmentIrradianceTexture =
                    m_renderGraph->ImportTexture(
                        irradiance->texture, irradiance->accessSnapshot);
                m_viewData.environmentPrefilteredTexture =
                    m_renderGraph->ImportTexture(
                        prefiltered->texture, prefiltered->accessSnapshot);
                m_viewData.environmentBRDFLUTTexture =
                    m_renderGraph->ImportTexture(
                        brdfLUT->texture, brdfLUT->accessSnapshot);
                m_frameExternalTextureAccesses.push_back(
                    {environment.irradianceTexture,
                     m_viewData.environmentIrradianceTexture});
                m_frameExternalTextureAccesses.push_back(
                    {environment.prefilteredTexture,
                     m_viewData.environmentPrefilteredTexture});
                m_frameExternalTextureAccesses.push_back(
                    {environment.brdfLutTexture,
                     m_viewData.environmentBRDFLUTTexture});
                m_renderGraph->SetExportState(
                    m_viewData.environmentIrradianceTexture,
                    RHIResourceState::ShaderResource);
                m_renderGraph->SetExportState(
                    m_viewData.environmentPrefilteredTexture,
                    RHIResourceState::ShaderResource);
                m_renderGraph->SetExportState(
                    m_viewData.environmentBRDFLUTTexture,
                    RHIResourceState::ShaderResource);
                environmentFrameResources.enabled = true;
                environmentFrameResources.irradianceView =
                    irradianceView.Get();
                environmentFrameResources.prefilteredEnvironmentView =
                    prefilteredView.Get();
                environmentFrameResources.brdfLUTView = brdfLUTView.Get();
            }
        }
    }

    EnvironmentIBLFrameBindingResult environmentBinding;
    if (m_pipelineCache)
    {
        const ScopedRenderSetupMeasurement measure("UpdateEnvironmentIBLFrameResources");
        environmentBinding =
            m_pipelineCache->UpdateEnvironmentIBLFrameResources(
                environmentFrameResources);
    }
    m_viewData.textureIBLEnabled =
        environmentBinding.textureIBLSamplingEnabled ? 1 : 0;
    m_viewData.ambientFloorIntensity =
        environmentBinding.textureIBLSamplingEnabled ? 0.0f : 0.08f;
    std::string environmentFallbackReason =
        PipelineCache::GetEnvironmentIBLFallbackReasonName(
            environmentBinding.fallbackReason);
    // PipelineCache correctly uses Disabled when no frame binding was supplied,
    // but a scene can have requested IBL while view construction or retention
    // left that binding incomplete. Keep that state distinct and actionable.
    if (environmentBinding.fallbackReason ==
        EnvironmentIBLFallbackReason::Disabled)
    {
        environmentFallbackReason = "PacketEnvironmentResourcesUnavailable";
    }
    UpdateEnvironmentIBLBindingDiagnostics(
        m_environmentIBLRequested,
        environmentBinding.textureIBLSamplingEnabled,
        std::move(environmentFallbackReason));

    if (m_environmentIBLStats.localIrradianceRequested)
    {
        const auto handle = m_renderScene.GetEnvironment().localIrradianceTexture;
        const auto* resource = m_renderResourceRegistry && handle.IsValid()
            ? m_renderResourceRegistry->ResolveTexture(handle) : nullptr;
        if (!m_viewData.textureIBLEnabled || !resource || !resource->texture ||
            !m_renderResourceRegistry->IsGPUReadyExact(handle))
        {
            m_featureCompositionFailureReason = !m_viewData.textureIBLEnabled
                ? "Local irradiance has no active environment binding"
                : "Local irradiance texture is unavailable for this resource generation";
            return;
        }
        if (!RetainRenderSubmissionResource(m_submissionBatch.get(), Ref<RefCounted>(resource->texture)))
        {
            m_featureCompositionFailureReason = "Local irradiance texture could not be retained through submission";
            return;
        }
        const auto probe = m_renderGraph->ImportTexture(resource->texture, resource->accessSnapshot);
        if (!probe.IsValid())
        {
            m_featureCompositionFailureReason = "Local irradiance atlas import failed";
            return;
        }
        m_frameExternalTextureAccesses.push_back({handle, probe});
        m_renderGraph->SetExportState(probe, RHIResourceState::ShaderResource);
        m_viewData.localIrradianceTexture = probe;
        m_environmentIBLStats.localIrradianceReady = true;
    }

    section.emplace("Setup.SceneUploads");
    // Record pending GPUScene row uploads before execution passes import the
    // exact resident version. Publication itself does not select a render tier.
    if (m_gpuSceneUploader)
    {
        m_gpuSceneUploader->BuildRenderGraph(
            *m_renderGraph, m_submissionBatch.get(), m_recordedGraphQueuePolicy);
    }

    section.emplace("Setup.FrameTargets");
    RGTextureHandle backBufferTarget;
    RGTextureHandle sceneColorTarget;

    if (m_externalRenderTarget.IsValid())
    {
        RHITexture* colorTarget = m_externalRenderTarget.colorTarget.Get();
        backBufferTarget = m_renderGraph->ImportTexture(
            m_externalRenderTarget.colorTarget,
            m_externalRenderTarget.colorInitialState);
        m_viewData.colorTarget = backBufferTarget;
        m_renderGraph->SetExportState(backBufferTarget, m_externalRenderTarget.colorFinalState);

        m_externalRenderTargetStats.active = true;
        m_externalRenderTargetStats.importedColor = true;
        m_externalRenderTargetStats.width = colorTarget->GetWidth();
        m_externalRenderTargetStats.height = colorTarget->GetHeight();
        m_externalRenderTargetStats.colorFormat = colorTarget->GetFormat();
        m_externalRenderTargetStats.colorInitialState = m_externalRenderTarget.colorInitialState;
        m_externalRenderTargetStats.colorFinalState = m_externalRenderTarget.colorFinalState;

        if (m_viewData.viewportWidth == 0 || m_viewData.viewportHeight == 0)
        {
            m_viewData.viewportWidth = colorTarget->GetWidth();
            m_viewData.viewportHeight = colorTarget->GetHeight();
        }
    }
    else
    {
        if (m_externalRenderTargetStats.requested)
        {
            m_externalRenderTargetStats.fallbackReason = "External color target is missing or has zero extent";
        }

        // Import back buffer from swap chain
        RHISwapChain* swapChain = m_renderContext ? m_renderContext->GetSwapChain() : nullptr;
        if (swapChain)
        {
            // Track swapchain state - reset if resized or recreated
            uint32_t currentWidth = swapChain->GetWidth();
            uint32_t currentHeight = swapChain->GetHeight();
            uint32_t bufferCount = swapChain->GetBufferCount();

            if (m_backBufferAccessSnapshots.size() != bufferCount ||
                m_lastSwapChainWidth != currentWidth ||
                m_lastSwapChainHeight != currentHeight)
            {
                // Swap chain was recreated, reset all buffer states to Undefined
                m_backBufferAccessSnapshots.assign(
                    bufferCount,
                    MakeRHITextureAccessSnapshot(
                        RHIResourceState::Undefined,
                        RHIShaderStage::None,
                        GPUQueueDomain::Graphics,
                        RHIContentValidity::Invalid));
                m_lastSwapChainWidth = currentWidth;
                m_lastSwapChainHeight = currentHeight;
            }

            RHITexture* backBuffer = m_renderContext->GetCurrentBackBuffer();
            if (backBuffer)
            {
                // Get the current state for this back buffer
                // First use: Undefined, subsequent uses: Present (after presentation)
                uint32_t backBufferIndex = swapChain->GetCurrentBackBufferIndex();
                // Import with the actual lifetime snapshot (invalid on first use,
                // Present after a realized presentation export).
                backBufferTarget = m_renderGraph->ImportTexture(
                    RHITextureRef(backBuffer),
                    m_backBufferAccessSnapshots[backBufferIndex]);
                m_viewData.colorTarget = backBufferTarget;
                // Export back to Present state for display
                GPUQueueDomain graphicsDomain = GPUQueueDomain::Graphics;
                TryGetGPUQueueDomain(
                    m_renderContext->GetDevice()->GetCapabilities().queueTopology,
                    RHICommandQueueType::Graphics,
                    graphicsDomain);
                m_renderGraph->SetExportAccess(
                    backBufferTarget,
                    MakeRHIAccessSnapshot(RHIResourceState::Present,
                                          RHIShaderStage::None,
                                          graphicsDomain));
                m_backBufferGraphHandle = backBufferTarget;
                m_activeBackBufferIndex = backBufferIndex;
            }
        }
    }

    bool importedExternalDepth = false;
    if (m_externalRenderTargetStats.active && m_externalRenderTarget.depthTarget)
    {
        RHITexture* depthTarget = m_externalRenderTarget.depthTarget.Get();
        const bool matchingExtent =
            depthTarget->GetWidth() == m_externalRenderTargetStats.width &&
            depthTarget->GetHeight() == m_externalRenderTargetStats.height &&
            depthTarget->GetWidth() > 0 &&
            depthTarget->GetHeight() > 0;
        if (matchingExtent)
        {
            m_viewData.depthTarget = m_renderGraph->ImportTexture(
                m_externalRenderTarget.depthTarget,
                m_externalRenderTarget.depthInitialState);
            m_renderGraph->SetExportState(m_viewData.depthTarget, m_externalRenderTarget.depthFinalState);
            m_externalRenderTargetStats.importedDepth = true;
            m_externalRenderTargetStats.depthFormat = depthTarget->GetFormat();
            m_externalRenderTargetStats.depthInitialState = m_externalRenderTarget.depthInitialState;
            m_externalRenderTargetStats.depthFinalState = m_externalRenderTarget.depthFinalState;
            importedExternalDepth = true;
        }
        else
        {
            m_externalRenderTargetStats.fallbackReason =
                "External depth target dimensions do not match the color target";
        }
    }

    // Ensure we have a depth buffer and import it into the RenderGraph
    if (!importedExternalDepth)
    {
        EnsureDepthBuffer(m_viewData.viewportWidth, m_viewData.viewportHeight);
        if (m_depthTexture)
        {
            // Import the existing depth buffer so RenderGraph can manage its barriers
            m_viewData.depthTarget = m_renderGraph->ImportTexture(
                m_depthTexture,
                m_depthAccessSnapshot);
            GPUQueueDomain graphicsDomain = GPUQueueDomain::Graphics;
            TryGetGPUQueueDomain(
                m_renderContext->GetDevice()->GetCapabilities().queueTopology,
                RHICommandQueueType::Graphics,
                graphicsDomain);
            m_renderGraph->SetExportAccess(
                m_viewData.depthTarget,
                MakeRHIAccessSnapshot(RHIResourceState::DepthWrite,
                                      RHIShaderStage::None,
                                      graphicsDomain));
            m_depthGraphHandle = m_viewData.depthTarget;
        }
    }

    section.emplace("Setup.VelocityTarget");
    const bool velocityTargetRequested =
        (FindCompositionPass<CameraVelocityPass>() && FindCompositionPass<CameraVelocityPass>()->IsEnabled()) ||
        (FindCompositionPass<ObjectVelocityPass>() && FindCompositionPass<ObjectVelocityPass>()->IsEnabled());
    if (velocityTargetRequested &&
        m_viewData.depthTarget.IsValid() &&
        m_viewData.viewportWidth > 0 &&
        m_viewData.viewportHeight > 0)
    {
        RHITextureDesc velocityDesc = RHITextureDesc::Texture2D(
            m_viewData.viewportWidth,
            m_viewData.viewportHeight,
            RHIFormat::RG16_FLOAT,
            RHITextureUsage::RenderTarget | RHITextureUsage::ShaderResource);
        if (m_renderScene.GetSettings().captureGeometrySurfaces &&
            m_renderScene.GetCaptureRequest().kind == RenderFrameCaptureKind::Color)
        {
            velocityDesc.usage = velocityDesc.usage | RHITextureUsage::CopySrc;
        }
        velocityDesc.debugName = "SceneCameraVelocity";
        m_viewData.velocityTarget = m_renderGraph->CreateTexture(velocityDesc);
        // Keep the transient velocity chain live through graph export. Typed
        // consumers also read this exact handle, while export preserves
        // standalone velocity diagnostics and deformation evidence.
        GPUQueueDomain velocityDomain = GPUQueueDomain::Graphics;
        TryGetGPUQueueDomain(
            m_renderContext->GetDevice()->GetCapabilities().queueTopology,
            RHICommandQueueType::Graphics,
            velocityDomain);
        m_renderGraph->SetExportAccess(
            m_viewData.velocityTarget,
            MakeRHIAccessSnapshot(RHIResourceState::ShaderResource,
                                  RHIShaderStage::All,
                                  velocityDomain));
    }
    const RHITextureDesc* backBufferDesc = backBufferTarget.IsValid()
                                               ? m_renderGraph->GetTextureDesc(backBufferTarget)
                                               : nullptr;
    const RHIFormat backBufferFormat = backBufferDesc ? backBufferDesc->format : RHIFormat::Unknown;
    const bool deferredRecipeRequested = UsesDeferredOpaquePath(
        m_renderScene.GetSettings().pipelineRequest.recipe);

    // Deferred lighting always writes linear RGBA16F. Tone mapping is the
    // required presentation transform for that color domain, not an optional
    // visual effect. The typed PostProcessPipeline feature owns the single
    // HDR-to-presentation graph boundary for every presentable recipe.
    section.emplace("Setup.PostProcessPolicy");
    PostProcessSettings effectivePostProcessSettings = m_postProcessSettings;
    effectivePostProcessSettings.toneMappingOutputColorSpace =
        ResolveToneMappingOutputColorSpace(backBufferFormat);
    if (deferredRecipeRequested)
    {
        effectivePostProcessSettings.enableToneMapping = true;
    }
    m_viewData.toonOutlineRequested =
        effectivePostProcessSettings.enableToonOutline ? 1 : 0;
    m_postProcessSettings.toneMappingOutputColorSpace =
        effectivePostProcessSettings.toneMappingOutputColorSpace;
    std::string deferredToneMappingPresentationDiagnostic;
    if (GetPostProcessStack())
    {
        GetPostProcessStack()->ApplySettings(effectivePostProcessSettings);
        m_postProcessStats.stackStats =
            GetPostProcessStack()->EvaluateEffects(backBufferFormat);
    }
    const bool deferredToneMappingPresentationReady =
        !deferredRecipeRequested ||
        ValidateDeferredToneMappingPresentationContract(
            m_postProcessStats.stackStats,
            backBufferFormat,
            deferredToneMappingPresentationDiagnostic);
    const bool postProcessActive = m_postProcessStats.stackStats.enabledEffectCount > 0 &&
                                   m_postProcessStats.stackStats.planValid &&
                                   m_postProcessStats.stackStats.toneMappingBoundaryValid &&
                                   deferredToneMappingPresentationReady;
    const RenderPassStatus transparentPassStatus = FindCompositionPass<TransparentPass>() != nullptr
        ? FindCompositionPass<TransparentPass>()->GetStatus()
        : RenderPassStatus{};
    const bool transparentSnapshotMayExecute =
        !m_preparedSceneDraws->transparentDrawItems.empty() &&
        transparentPassStatus.requestedEnabled &&
        transparentPassStatus.supported && transparentPassStatus.enabled;
    const ParticleVfxRequirements particleVfxRequirements =
        FindCompositionPass<ParticleFeaturePass>() != nullptr
            ? FindCompositionPass<ParticleFeaturePass>()->GetVfxRequirements()
            : ParticleVfxRequirements{};
    const bool particleSnapshotMayExecute =
        FindCompositionPass<ParticleFeaturePass>() != nullptr &&
        FindCompositionPass<ParticleFeaturePass>()->GetStatus().requestedEnabled &&
        FindCompositionPass<ParticleFeaturePass>()->GetStatus().supported &&
        FindCompositionPass<ParticleFeaturePass>()->GetStatus().enabled;
    const bool requiresHDRSceneColor = postProcessActive ||
        deferredRecipeRequested || transparentSnapshotMayExecute ||
        particleSnapshotMayExecute;
    m_sceneColorFormatPolicy = ResolveSceneColorFormatPolicy(
        backBufferFormat, requiresHDRSceneColor);
    if (m_sceneColorFormatPolicy.toneMappingOutputColorSpace !=
        effectivePostProcessSettings.toneMappingOutputColorSpace)
    {
        m_featureCompositionFailureReason =
            "post-process presentation color-space policy changed after preflight";
        return;
    }

    // Select the exact prior-presented exposure state before any HDR producer
    // records work. A configuration/history discontinuity deliberately picks
    // the finite bootstrap buffer; it never mutates committed history until a
    // matching candidate crosses Present later in this frame lifecycle.
    section.emplace("Setup.Exposure");
    ExposureFrameInput exposureFrameInput;
    if (GetPostProcessStack() == nullptr || m_pipelineCache == nullptr ||
        !m_activeViewHistoryCandidate.has_value() ||
        !m_activeViewHistoryAvailability.has_value())
    {
        m_featureCompositionFailureReason =
            "Physical exposure frame input is unavailable";
        return;
    }
    exposureFrameInput =
        GetPostProcessStack()->GetExposureController().PrepareFrameInput(
            effectivePostProcessSettings.exposureSettings,
            *m_activeViewHistoryCandidate,
            m_activeViewHistoryAvailability->available,
            m_activeViewHistoryAvailability->resetReasons);
    {
        const ScopedRenderSetupMeasurement measure("UpdateFrameExposureStateBuffer");
        if (!exposureFrameInput.IsValid() ||
            !m_pipelineCache->UpdateFrameExposureStateBuffer(
                exposureFrameInput.stateBuffer.Get()))
        {
            m_featureCompositionFailureReason =
                "Physical exposure state could not be prepared for HDR producers";
            return;
        }
    }
    const ExposureTemporalHistoryDecision effectiveTemporalHistory =
        ResolveExposureTemporalHistory(
            m_activeViewHistoryAvailability->available,
            m_viewData.resetTemporalHistory,
            m_activeViewHistoryAvailability->resetReasons,
            exposureFrameInput);
    if (!effectiveTemporalHistory.IsConsistent())
    {
        m_featureCompositionFailureReason =
            "Physical exposure produced an inconsistent temporal-history decision";
        return;
    }
    // Exposure configuration is part of every HDR history's color-space
    // identity. Propagate this one decision before reflection and post-process
    // features record so no temporal consumer samples a stale exposure domain.
    m_viewData.resetTemporalHistory = effectiveTemporalHistory.reset;
    m_viewData.exposureState = m_renderGraph->ImportBuffer(
        exposureFrameInput.stateBuffer,
        RHIResourceState::ShaderResource,
        {"ExposureCommittedState", RGImportedResourceClass::History});
    if (!m_viewData.exposureState.IsValid())
    {
        m_featureCompositionFailureReason =
            "Physical exposure state could not be imported into the render graph";
        return;
    }
    m_renderGraph->SetExportState(
        m_viewData.exposureState, RHIResourceState::ShaderResource);
    m_viewData.exposureStateSchemaVersion =
        SceneTextures::ExposureStateSchemaVersion;
    m_viewData.exposureStateStride = SceneTextures::ExposureStateStride;
    m_viewData.exposureStateMode =
        effectivePostProcessSettings.exposureSettings.mode;
    m_viewData.exposureStateConfigurationHash =
        exposureFrameInput.configurationHash;
    m_viewData.exposureStateContentHash = exposureFrameInput.contentHash;

    section.emplace("Setup.ColorTargets");
    m_postProcessStats.requestedSceneColorFormat = m_sceneColorFormatPolicy.requestedSceneColorFormat;
    m_postProcessStats.actualSceneColorFormat = m_sceneColorFormatPolicy.actualSceneColorFormat;
    m_postProcessStats.backBufferFormat = m_sceneColorFormatPolicy.backBufferFormat;
    m_postProcessStats.toneMappingOutputFormat = m_sceneColorFormatPolicy.toneMappingOutputFormat;
    m_postProcessStats.toneMappingOutputColorSpace = m_sceneColorFormatPolicy.toneMappingOutputColorSpace;
    m_postProcessStats.hdrSceneColorEnabled = m_sceneColorFormatPolicy.hdrSceneColorEnabled;
    m_postProcessStats.hdrFallbackReason = m_sceneColorFormatPolicy.hdrFallbackReason;
    if (!deferredToneMappingPresentationReady)
    {
        m_featureCompositionFailureReason =
            deferredToneMappingPresentationDiagnostic.empty()
                ? "DeferredQuality ToneMapping presentation contract is unavailable"
                : deferredToneMappingPresentationDiagnostic;
        return;
    }
    if (m_pipelineCache)
    {
        m_pipelineCache->SetRenderTargetFormats(m_sceneColorFormatPolicy.actualSceneColorFormat,
                                                m_sceneColorFormatPolicy.actualSceneColorFormat,
                                                m_sceneColorFormatPolicy.toneMappingOutputFormat);
    }
    m_postProcessStats.frameInputDepthAvailable = m_viewData.depthTarget.IsValid();
    m_postProcessStats.frameInputVelocityAvailable = m_viewData.velocityTarget.IsValid();
    m_postProcessStats.frameInputTemporalHistoryAvailable =
        !m_viewData.resetTemporalHistory && m_viewData.previousViewProjectionValid != 0;

    if ((effectivePostProcessSettings.antiAliasingMode ==
             RenderAntiAliasingMode::TAA ||
         transparentSnapshotMayExecute ||
         particleSnapshotMayExecute) &&
        m_viewData.viewportWidth > 0 && m_viewData.viewportHeight > 0)
    {
        RHITextureDesc reactiveMaskDesc = RHITextureDesc::RenderTarget(
            m_viewData.viewportWidth,
            m_viewData.viewportHeight,
            SceneTextures::ReactiveMaskContract.format);
        reactiveMaskDesc.sampleCount =
            SceneTextures::ReactiveMaskContract.sampleCount;
        reactiveMaskDesc.SetOptimizedClearColor(
            RHIClearColor{0.0f, 0.0f, 0.0f, 0.0f});
        reactiveMaskDesc.debugName = "SceneReactiveMask";
        m_viewData.reactiveMaskTarget =
            m_renderGraph->CreateTexture(reactiveMaskDesc);
        if (!m_viewData.reactiveMaskTarget.IsValid())
        {
            m_featureCompositionFailureReason =
                "TAA or transparent rendering requires a graph-owned full-resolution reactive mask";
            return;
        }
        AddReactiveMaskInitializationPass(
            *m_renderGraph, m_viewData.reactiveMaskTarget);
    }

    if (backBufferTarget.IsValid() &&
        (postProcessActive || transparentSnapshotMayExecute ||
         particleSnapshotMayExecute))
    {
        if (backBufferDesc)
        {
            RHITextureDesc sceneColorDesc = *backBufferDesc;
            sceneColorDesc.format = m_sceneColorFormatPolicy.actualSceneColorFormat;
            sceneColorDesc.usage = RHITextureUsage::RenderTarget |
                RHITextureUsage::ShaderResource | RHITextureUsage::CopySrc;
            if (deferredRecipeRequested)
            {
                sceneColorDesc.usage = sceneColorDesc.usage |
                    RHITextureUsage::UnorderedAccess;
            }
            const RenderViewClearActions clearActions =
                ResolveRenderViewClearActions(m_viewData.clearPolicy,
                                              m_viewData.clearColor);
            const RHIClearColor transientInitializationColor =
                clearActions.requiresDeterministicTransientColorInitialization
                ? RVX_SCENE_COLOR_TRANSIENT_LOAD_FALLBACK_VALUE
                : clearActions.colorClearValue;
            sceneColorDesc.SetOptimizedClearColor(transientInitializationColor);
            sceneColorDesc.debugName = "SceneColorGraphInput";

            sceneColorTarget = m_renderGraph->CreateTexture(sceneColorDesc);
            m_viewData.colorTarget = sceneColorTarget;
            // This target is transient and may be consumed by SkyboxPass or
            // post-process even when OpaquePass correctly fails closed. Give
            // it a concrete first write instead of depending on a conditional
            // main-chain producer. For DepthOnly/Nothing, this graph cannot
            // import a previous scene-color image, so the fresh target gets a
            // deterministic fallback before the later requested Load. This
            // does not turn the raster policy into SolidColor: Opaque still
            // loads and Skybox remains disabled.
            AddSceneColorInitializationPass(*m_renderGraph,
                                            sceneColorTarget,
                                            transientInitializationColor);
            m_postProcessStats.sceneColorStagingUsed = true;
            m_postProcessStats.directToBackBuffer = false;
            m_postProcessStats.sceneColorWidth = sceneColorDesc.width;
            m_postProcessStats.sceneColorHeight = sceneColorDesc.height;
            m_postProcessStats.sceneColorFormat = sceneColorDesc.format;
        }
        else
        {
            RVX_CORE_WARN("SceneRenderer: post-process requested but back buffer description is unavailable");
        }
    }

    m_hybridRayTracingFramePlan.reset();
    m_pendingHybridRayTracingObservation = {};
    m_hybridRayTracingExecutionReceipt.reset();
    const bool hybridRayTracingRequested =
        m_renderScene.GetSettings().pipelineRequest.recipe ==
        RenderPipelineRecipe::HybridRayTracing;
    if (hybridRayTracingRequested)
    {
        IRHIDevice* const hybridDevice = m_renderContext != nullptr
            ? m_renderContext->GetDevice() : m_featureReportDeviceForTesting;
        const RHICapabilities hybridCapabilities = hybridDevice != nullptr
            ? hybridDevice->GetCapabilities() : RHICapabilities{};
        const RHIBackendType hybridBackend = hybridDevice != nullptr
            ? hybridDevice->GetBackendType() : RHIBackendType::None;
        const bool productionHybridBackend =
            hybridBackend == RHIBackendType::DX12 ||
            hybridBackend == RHIBackendType::Vulkan;
        const bool sceneInputsReady =
            m_rayTracingFrameOwner->GetManager() != nullptr &&
            m_rayTracingFrameOwner->GetStats().prepared &&
            m_rayTracingFrameOwner->GetManager()->GetTopLevelAS() != nullptr &&
            m_rayTracingFrameOwner->GetManager()->GetInstanceBuffer() != nullptr;
        const bool shadowPipelineReady = m_pipelineCache != nullptr &&
            m_pipelineCache->GetRayTracedShadowPipeline() != nullptr &&
            m_pipelineCache->GetRayTracedShadowShaderTable() != nullptr &&
            FindCompositionPass<RayTracedShadowPass>() != nullptr &&
            FindCompositionPass<RayTracedShadowPass>()->IsSupported();
        const bool reflectionPipelineReady = m_pipelineCache != nullptr &&
            m_pipelineCache->GetRayTracedReflectionPipeline() != nullptr &&
            m_pipelineCache->GetRayTracedReflectionShaderTable() != nullptr &&
            FindCompositionPass<RayTracedReflectionPass>() != nullptr &&
            FindCompositionPass<RayTracedReflectionPass>()->IsSupported() &&
            FindCompositionPass<RayTracedReflectionDenoisePass>() != nullptr &&
            FindCompositionPass<RayTracedReflectionDenoisePass>()->IsEnabled() &&
            FindCompositionPass<RayTracedReflectionCompositePass>() != nullptr &&
            FindCompositionPass<RayTracedReflectionCompositePass>()->IsEnabled();

        HybridRayTracingFramePlanRequest request;
        const RenderFrameHeaderV5& hybridHeader =
            m_renderScene.GetAcceptedHeader();
        request.frameIdentity = {
            hybridHeader.sequence,
            hybridHeader.requiredSceneRevision,
            hybridHeader.surfaceGeneration,
            hybridHeader.configurationRevision};
        request.viewIdentity = m_renderScene.GetView().identity;
        request.outputExtent = m_renderScene.GetViewFamily().extent;
        request.recipe = RenderPipelineRecipe::HybridRayTracing;
        request.quality =
            m_renderScene.GetSettings().pipelineRequest.quality;
        request.profileHash = ComputeRenderPipelineProfileHash(
            request.recipe, request.quality);
        request.rayTracingScenePreparationGeneration =
            m_rayTracingFrameOwner->GetStats().preparationGeneration;
        request.rayTracingSceneStructuralHash =
            m_rayTracingFrameOwner->GetManager() != nullptr
                ? m_rayTracingFrameOwner->GetManager()
                      ->GetPreparedTLASStructuralSignature().hash
                : 0;
        request.reflectionHistoryReset =
            effectiveTemporalHistory.resetReasons;
        if (!effectiveTemporalHistory.reset && m_viewHistoryCoordinator != nullptr)
        {
            const std::optional<RenderViewHistoryIdentity>& presentedHistory =
                m_viewHistoryCoordinator->GetLastPresentedIdentity();
            if (presentedHistory.has_value())
            {
                request.reflectionHistoryIdentity = *presentedHistory;
                request.reflectionHistoryIdentity.extent =
                    ResolveHybridRayTracingHalfResolution(
                        request.outputExtent).halfResolution;
            }
        }
        if (!request.reflectionHistoryIdentity.IsValid() &&
            request.reflectionHistoryReset == RenderHistoryResetReason::None)
        {
            request.reflectionHistoryReset =
                RenderHistoryResetReason::HistoryUnavailable;
        }

        request.shadowRequirement = HybridRayTracingRequirement::Required;
        request.reflectionRequirement = HybridRayTracingRequirement::Required;
        request.shadow.requested = FindCompositionPass<RayTracedShadowPass>() != nullptr &&
            FindCompositionPass<RayTracedShadowPass>()->IsRequestedEnabled();
        request.shadow.compiled = FindCompositionPass<RayTracedShadowPass>() != nullptr;
        request.shadow.hardwareSupported =
            hybridCapabilities.supportsRaytracing;
        request.shadow.implementationSupported = productionHybridBackend;
        request.shadow.pipelineReady = shadowPipelineReady;
        request.shadow.inputsReady = sceneInputsReady &&
            m_lightingFrameOwner->GetLightingPlan()->GetPrimaryDirectionalLight() != nullptr;
        request.shadow.dispatchReady = request.shadow.requested &&
            request.shadow.pipelineReady && request.shadow.inputsReady;
        request.reflection.requested =
            FindCompositionPass<RayTracedReflectionPass>() != nullptr &&
            FindCompositionPass<RayTracedReflectionPass>()->IsRequestedEnabled() &&
            FindCompositionPass<RayTracedReflectionDenoisePass>() != nullptr &&
            FindCompositionPass<RayTracedReflectionDenoisePass>()->IsRequestedEnabled() &&
            FindCompositionPass<RayTracedReflectionCompositePass>() != nullptr &&
            FindCompositionPass<RayTracedReflectionCompositePass>()->IsRequestedEnabled();
        request.reflection.compiled =
            FindCompositionPass<RayTracedReflectionPass>() != nullptr &&
            FindCompositionPass<RayTracedReflectionDenoisePass>() != nullptr &&
            FindCompositionPass<RayTracedReflectionCompositePass>() != nullptr;
        request.reflection.hardwareSupported =
            hybridCapabilities.supportsRaytracing;
        request.reflection.implementationSupported = productionHybridBackend;
        request.reflection.pipelineReady = reflectionPipelineReady;
        request.reflection.inputsReady = sceneInputsReady &&
            m_viewData.colorTarget.IsValid() &&
            m_viewData.depthTarget.IsValid() &&
            m_viewData.exposureState.IsValid();
        request.reflection.dispatchReady = request.reflection.requested &&
            request.reflection.pipelineReady && request.reflection.inputsReady;
        request.rasterCSMReady = FindCompositionPass<ShadowPass>() != nullptr &&
            FindCompositionPass<ShadowPass>()->IsEnabled() &&
            m_lightingFrameOwner->GetLightingPlan()->GetCSMRequest().inputsReady;
        request.screenSpaceReflectionReady =
            m_reflectionFrameOwner->GetPlan() != nullptr &&
            m_reflectionFrameOwner->GetPlan()->GetSSRIdentity().inputsReady;
        request.reflectionProbeReady =
            m_reflectionFrameOwner->GetPlan() != nullptr &&
            !m_reflectionFrameOwner->GetPlan()->GetSelectedProbes().empty();
        request.imageBasedLightingReady =
            m_reflectionFrameOwner->GetPlan() != nullptr &&
            m_reflectionFrameOwner->GetPlan()->GetIBLIdentity()
                    .lightingPlanIdentityHash != 0;

        HybridRayTracingFramePlan hybridPlan =
            HybridRayTracingFramePlan::Build(request);
        if (!hybridPlan.IsValid())
        {
            m_featureCompositionFailureReason =
                "HybridRayTracing requires ready DX12/Vulkan RT shadow and half-resolution reflection paths";
            return;
        }
        m_hybridRayTracingFramePlan = std::move(hybridPlan);
    }

    section.emplace("Setup.Lighting");
    RayTracingSceneRecordInput rayTracingSceneRecordInput =
        AddRayTracingSceneBuildPass();

    if (!m_lightingFramePlanFailureReason.empty())
    {
        m_featureCompositionFailureReason = m_lightingFramePlanFailureReason;
        return;
    }
    auto lightingResources = m_lightingFrameOwner->FreezeLighting(
        {m_lightManager.get(), m_clusteredLighting.get(), m_pipelineCache.get()},
        *m_renderGraph, m_viewData, {irradianceView, prefilteredView, brdfLUTView},
        m_featureCompositionFailureReason);
    if (!lightingResources)
    {
        return;
    }

    // All main-chain raster passes record from this immutable, graph-specific
    // snapshot.  The epoch advances after every RenderGraph::Clear() / build;
    // a GPU slice from an older recording cannot be accepted by Depth/Opaque.
    section.emplace("Setup.PassContext");
    RenderPassRecordContext passRecordContext;
    passRecordContext.view = m_viewData;
    passRecordContext.primaryDirectionalLight = m_primaryDirectionalLight;
    passRecordContext.identity.graph = m_renderGraph.get();
    passRecordContext.identity.graphIdentity = m_renderGraph->GetGraphIdentity();
    passRecordContext.identity.graphRecordingGeneration =
        m_renderGraph->GetRecordingGeneration();
    passRecordContext.identity.frameSequence =
        m_viewData.renderFrameExecutionPlan != nullptr
            ? m_viewData.renderFrameExecutionPlan->frameSequence
            : m_renderScene.GetAcceptedHeader().sequence;
    passRecordContext.identity.viewOrdinal =
        m_viewData.renderFrameExecutionPlan != nullptr
            ? m_viewData.renderFrameExecutionPlan->viewOrdinal
            : 0;
    ++m_renderPassRecordEpoch;
    if (m_renderPassRecordEpoch == 0)
    {
        ++m_renderPassRecordEpoch;
    }
    passRecordContext.identity.recordEpoch = m_renderPassRecordEpoch;
    if (!rayTracingSceneRecordInput.IsEmpty())
    {
        rayTracingSceneRecordInput.identity = passRecordContext.identity;
        if (!rayTracingSceneRecordInput.IsCompatibleWith(
                passRecordContext.identity))
        {
            m_featureCompositionFailureReason =
                "Ray tracing scene graph dependency is unavailable or stale";
            return;
        }
        passRecordContext.rayTracingScene =
            std::move(rayTracingSceneRecordInput);
    }
    const RenderFrameHeaderV5& recordHeader =
        m_renderScene.GetAcceptedHeader();
    passRecordContext.featureFrameIdentity = RenderFrameIdentity{
        recordHeader.sequence,
        recordHeader.requiredSceneRevision,
        recordHeader.surfaceGeneration,
        recordHeader.configurationRevision};
    passRecordContext.effectTime = m_renderScene.GetViewFamily().effectTime;
    passRecordContext.featureViewIdentity =
        m_renderScene.GetView().identity;
    std::shared_ptr<const RenderDeformationFrameResources>
        deformationResources;
    std::string deformationFailure;
    IRHIDevice* const deformationDevice = m_renderContext != nullptr
        ? m_renderContext->GetDevice()
        : m_featureReportDeviceForTesting;
    if (!BuildRenderDeformationFrameResources(
            deformationDevice,
            *m_renderGraph,
            MakeRenderDeformationFrameIdentity(passRecordContext.identity),
            m_renderScene,
            deformationResources,
            deformationFailure))
    {
        m_featureCompositionFailureReason =
            "Render deformation resources are unavailable: " +
            deformationFailure;
        return;
    }
    passRecordContext.deformationResources =
        std::move(deformationResources);
    passRecordContext.lightingPlan = m_lightingFrameOwner->GetLightingPlan();
    passRecordContext.lightingResources = std::move(lightingResources);
    // Surface MRT allocation is a sealed-plan decision.  It is required when
    // either the optional SSR route was requested or the selected local probe
    // route needs a materialized receiver, never inferred from mutable pass
    // registration state later in composition.
    passRecordContext.requiresReflectionSurfaceData =
        m_reflectionFrameOwner->GetPlan() != nullptr &&
        (m_reflectionFrameOwner->GetPlan()->GetSSRIdentity().requested ||
         !m_reflectionFrameOwner->GetPlan()->GetSelectedProbes().empty());
    passRecordContext.requiresQualificationSurfaceData =
        m_qualificationCaptureBridge.IsAwaitingGraphRecord();
    passRecordContext.enableSceneGI = m_renderScene.GetSettings().rayTracing.enableSceneGI &&
                                       m_preparedSceneDraws->HasSceneGIReceivers();
    passRecordContext.sceneGISampling = passRecordContext.enableSceneGI
        ? m_renderScene.GetSettings().rayTracing.sceneGISampling : RenderSceneGISamplingSettings{};
    passRecordContext.requiresDiffuseSurfaceData = m_diffuseGIEnabled &&
        (!m_preparedSceneDraws->opaqueDrawItems.empty() ||
         (passRecordContext.enableSceneGI && !m_preparedSceneDraws->maskedDrawItems.empty()));
    passRecordContext.litReflections = m_litReflectionsEnabled && passRecordContext.requiresDiffuseSurfaceData;
    passRecordContext.diffuseGISamplesPerPixel = m_diffuseGISamplesPerPixel;
    passRecordContext.diffuseGIDiagnosticView = m_diffuseGIDiagnosticView;
    passRecordContext.pointBounceProbe = m_renderScene.GetSettings().rayTracing.pointBounceProbe;
    passRecordContext.enablePointLightDiffuseGI =
        m_renderScene.GetSettings().rayTracing.enablePointLightDiffuseGI;
    passRecordContext.enableSplitPointLightGIHistory =
        m_renderScene.GetSettings().rayTracing.enableSplitPointLightGIHistory;
    m_localShadowCapture.reset();
    if (auto* pass = FindCompositionPass<ShadowPass>())
    {
        pass->SetStaticLocalShadowCache(nullptr, RVX_INVALID_INDEX);
        const auto* plan = m_lightingFrameOwner->GetLocalShadowAtlasPlan().get();
        const bool request = m_renderScene.GetSettings().shadows.localStudy ==
                                 RenderLocalShadowStudy::ReuseStatic &&
            m_localShadowWorkBudget && m_retirementQueue && m_renderContext &&
            plan && !plan->GetPages().empty() && pass->IsEnabled();
        if (!request)
        {
            if (m_staticLocalShadows)
                m_staticLocalShadows->Discard();
        }
        else
        {
            const auto epoch = m_localShadowWorkBudget->GetSnapshot().epoch;
            auto* tracker = RenderContextInternalAccess::GetSubmissionTracker(*m_renderContext);
            auto* device = m_renderContext->GetDevice();
            if (m_staticLocalShadows && (epoch != m_localShadowBudgetEpoch || !tracker || !device))
            {
                m_staticLocalShadows->Shutdown(false);
                m_staticLocalShadows.reset();
            }
            if (!m_staticLocalShadows && epoch && tracker && device)
            {
                try
                {
                    m_staticLocalShadows = std::make_unique<StaticLocalShadowCache>(
                        *device, *tracker, *m_retirementQueue, m_localShadowWorkBudget, m_localShadowSlotCount);
                    m_localShadowBudgetEpoch = epoch;
                }
                catch (const std::bad_alloc&)
                {
                    // Fail before any import. The ordinary graph still owns its pages.
                }
            }
            if (m_staticLocalShadows)
                pass->SetStaticLocalShadowCache(m_staticLocalShadows.get(), m_renderContext->GetFrameIndex());
        }
    }
    else if (m_staticLocalShadows)
        m_staticLocalShadows->Discard();
    passRecordContext.localShadowAtlasPlan = m_lightingFrameOwner->GetLocalShadowAtlasPlan();
    if (!m_defaultRenderComposition)
    {
        m_defaultRenderComposition = std::make_unique<DefaultRenderComposition>();
    }
    passRecordContext.localShadowPass = m_defaultRenderComposition->BeginLocalShadowRecording();
    AddGPUDrivenCullingPass(passRecordContext.identity);
    passRecordContext.executionPlan = m_viewData.renderFrameExecutionPlan;
    passRecordContext.drawPlan = m_viewData.renderDrawPlan;
    passRecordContext.meshPassPreparation = m_viewData.meshPassPreparation;
    passRecordContext.instanceBatchPlans = m_viewData.instanceBatchPlans;
    passRecordContext.visibility = m_viewData.renderVisibility;
    passRecordContext.executionReport = m_viewData.renderFrameExecutionReport;
    passRecordContext.renderScene = &m_renderScene;
    passRecordContext.opaqueDrawItems = &m_preparedSceneDraws->opaqueDrawItems;
    passRecordContext.maskedDrawItems = &m_preparedSceneDraws->maskedDrawItems;
    passRecordContext.transparentDrawItems = &m_preparedSceneDraws->transparentDrawItems;
    passRecordContext.directOpaqueRasterReadbackQualification =
        &m_directOpaqueRasterReadbackQualification;
    passRecordContext.directOpaqueRasterReadbackSourceFrameSlot =
        m_directOpaqueRasterReadbackSourceFrameSlot;
    passRecordContext.results = std::make_shared<RenderPassRecordResults>();
    passRecordContext.results->identity = passRecordContext.identity;
    passRecordContext.results->directionalShadowOutput = {};
    passRecordContext.results->directionalShadowOutput.identity =
        passRecordContext.identity;
    passRecordContext.results->directionalShadowOutput.lightingPlanIdentity =
        m_lightingFrameOwner->GetLightingPlan()->GetIdentityHash();
    passRecordContext.results->localShadowOutput = {};
    passRecordContext.results->localShadowOutput.identity =
        passRecordContext.identity;
    passRecordContext.results->localShadowOutput.frameIdentity =
        passRecordContext.featureFrameIdentity;
    passRecordContext.results->localShadowOutput.viewIdentity =
        passRecordContext.featureViewIdentity;
    passRecordContext.results->localShadowOutput.lightingPlanIdentity =
        m_lightingFrameOwner->GetLightingPlan()->GetIdentityHash();
    passRecordContext.results->shadowStats = {};
    passRecordContext.preparedDraws = m_preparedSceneDraws;
    section.emplace("Setup.DrawSnapshot");
    if (rasterCopies.valid() && passRecordContext.preparedDraws.get() == prepared &&
        passRecordContext.executionPlan == execution && passRecordContext.instanceBatchPlans == batches &&
        passRecordContext.drawPlan == &prepared->drawPlan &&
        passRecordContext.visibility == &prepared->visibility)
    {
        section.emplace("Setup.JoinRasterCopies");
        auto copy = rasterCopies.get();
        section.emplace(copy.ReusedStorage() ? "Setup.FreezeReusedRaster" : "Setup.FreezeNewRaster");
        passRecordContext.frameSnapshot = m_rasterCopyCache->Freeze(
            passRecordContext, *passRecordContext.results, std::move(copy));
    }
    else
    {
        passRecordContext.frameSnapshot = MakeRenderPassFrameSnapshot(
            passRecordContext, *passRecordContext.results);
    }
    m_activeRenderPassResults = passRecordContext.results;
    m_activeRenderDeformationResources =
        passRecordContext.deformationResources;
    m_activeRenderPassIdentity = passRecordContext.identity;
    m_gpuDrivenFrameOwner->PopulateRecordInputs(passRecordContext);

    // Start read-only packet validation while the render owner registers
    // effects. Both consumers join through their own once_flag. The future
    // is scoped inside the snapshot owner, including on an early return.
    std::future<void> directPreparation;
    const auto* frozenDraws = passRecordContext.frameSnapshot.get();
    if (frozenDraws && frozenDraws->preparedDraws &&
        CanOverlapDirectPreparation(*frozenDraws->preparedDraws, frozenDraws->executionPlan) &&
        frozenDraws->GetMeshPassPreparation().opaque.packets.size() >= 1024)
    {
        try
        {
            directPreparation = std::async(std::launch::async | std::launch::deferred, [frozenDraws]
            {
                static_cast<void>(frozenDraws->GetFrozenShadowBatch(frozenDraws->view));
                static_cast<void>(frozenDraws->GetFrozenDirectBatch(
                    RenderPassKind::Opaque, frozenDraws->view));
            });
        }
        catch (const std::system_error&)
        {
            // A saturated worker pool leaves both calls to their consumers.
        }
    }

    const bool selectedCompositionMissing =
        m_defaultRenderComposition == nullptr ||
        !m_defaultRenderComposition->HasRecipeComposition(
            m_renderScene.GetSettings().pipelineRequest.recipe);
    if (GetRenderPassRegistry() != nullptr && selectedCompositionMissing &&
        !EnsureDefaultRenderComposition())
    {
        m_featureCompositionFailureReason =
            "Raster render feature composition could not be established";
        return;
    }
    if (!GetRenderPassRegistry() || m_defaultRenderComposition == nullptr ||
        !m_defaultRenderComposition->HasRecipeComposition(
            m_renderScene.GetSettings().pipelineRequest.recipe))
    {
        m_featureCompositionFailureReason =
            "Raster render feature composition is unavailable";
        return;
    }

    section.emplace("Setup.EffectInputs");
    RenderCompositionFrameInputs compositionInputs;
    compositionInputs.pass = passRecordContext;
    RenderCompositionReflectionInputs& reflectionRecordContext =
        compositionInputs.reflection;
    reflectionRecordContext.plan = m_reflectionFrameOwner->GetPlan();
    const std::optional<SSRConfig> resolvedSSRQualityPolicy =
        ResolveSSRQualityPolicy(
            m_renderScene.GetSettings().pipelineRequest.quality);
    if (!resolvedSSRQualityPolicy.has_value())
    {
        m_featureCompositionFailureReason =
            "Reflection composition rejected an undeclared SSR quality tier";
        return;
    }
    reflectionRecordContext.ssrQualityPolicy = *resolvedSSRQualityPolicy;
    reflectionRecordContext.ssrConfigurationIdentity =
        ComputeSSRConfigurationIdentity(*resolvedSSRQualityPolicy);
    if (m_reflectionFrameOwner->GetPlan() != nullptr &&
        m_reflectionFrameOwner->GetPlan()->GetSSRIdentity().requested)
    {
        const SSRPipelineIdentityResolution ssrPipeline =
            ResolveSSRPipelineIdentity(m_pipelineCache.get());
        reflectionRecordContext.ssrPipelineIdentity =
            ssrPipeline.ready ? ssrPipeline.identity : 0;
    }
    if (m_hybridRayTracingFramePlan.has_value())
    {
        reflectionRecordContext.hybridRayTracingPlan =
            *m_hybridRayTracingFramePlan;
    }
    if (m_reflectionFrameOwner->GetPlan() != nullptr)
    {
        const std::vector<ReflectionProbeSelection>& probes =
            m_reflectionFrameOwner->GetPlan()->GetSelectedProbes();
        const size_t realizedProbeCount = std::min(
            probes.size(), reflectionRecordContext.probeTextures.size());
        for (size_t probeIndex = 0; probeIndex < realizedProbeCount;
             ++probeIndex)
        {
            const RenderResourceHandle handle =
                probes[probeIndex].snapshot.texture;
            const RenderTextureResourceData* const texture =
                m_renderResourceRegistry != nullptr
                    ? m_renderResourceRegistry->ResolveTexture(handle)
                    : nullptr;
            if (texture == nullptr || !texture->texture ||
                texture->texture->GetDimension() !=
                    RHITextureDimension::TextureCube ||
                !RetainRenderSubmissionResource(
                    m_submissionBatch.get(),
                    Ref<RefCounted>(texture->texture)))
            {
                continue;
            }
            const RGTextureHandle graphTexture = m_renderGraph->ImportTexture(
                texture->texture, texture->accessSnapshot);
            if (!graphTexture.IsValid())
            {
                continue;
            }
            reflectionRecordContext.probeTextures[probeIndex] = graphTexture;
            reflectionRecordContext.probeReady[probeIndex] = true;
            m_frameExternalTextureAccesses.push_back({handle, graphTexture});
        }
    }
    RenderCompositionVolumetricInputs& volumetricLightingRecordContext =
        compositionInputs.volumetricLighting;
    volumetricLightingRecordContext.settings =
        m_renderScene.GetSettings().volumetricLighting;
    if (m_activeViewHistoryCandidate.has_value() &&
        m_activeViewHistoryAvailability.has_value())
    {
        volumetricLightingRecordContext.historyCandidate =
            *m_activeViewHistoryCandidate;
        volumetricLightingRecordContext.historyResetReasons =
            effectiveTemporalHistory.resetReasons;
        volumetricLightingRecordContext.historyAvailable =
            effectiveTemporalHistory.available;
        if (effectiveTemporalHistory.available &&
            m_viewHistoryCoordinator != nullptr)
        {
            const std::optional<RenderViewHistoryIdentity>& presentedHistory =
                m_viewHistoryCoordinator->GetLastPresentedIdentity();
            if (presentedHistory.has_value())
            {
                volumetricLightingRecordContext.historySource =
                    *presentedHistory;
            }
        }
    }
    RenderCompositionAmbientOcclusionInputs& ambientOcclusionRecordContext =
        compositionInputs.ambientOcclusion;
    ambientOcclusionRecordContext.settings = ResolveAmbientOcclusionSettings(
        m_renderScene.GetSettings());
    if (m_activeViewHistoryCandidate.has_value() &&
        m_activeViewHistoryAvailability.has_value())
    {
        ambientOcclusionRecordContext.historyIdentity =
            *m_activeViewHistoryCandidate;
        ambientOcclusionRecordContext.historyResetReasons =
            effectiveTemporalHistory.resetReasons;
        ambientOcclusionRecordContext.historyAvailable =
            effectiveTemporalHistory.available;
    }
    RenderCompositionPostProcessInputs& postProcessRecordContext =
        compositionInputs.postProcess;
    postProcessRecordContext.frameIdentity =
        passRecordContext.featureFrameIdentity;
    postProcessRecordContext.viewIdentity =
        passRecordContext.featureViewIdentity;
    postProcessRecordContext.presentableColor = backBufferTarget;
    postProcessRecordContext.presentableColorMetadata =
        SceneTextures::Metadata{
            RenderOutputExtent{
                m_viewData.viewportWidth, m_viewData.viewportHeight},
            m_sceneColorFormatPolicy.toneMappingOutputFormat,
            RHISampleCount::Count1};
    postProcessRecordContext.frameInputs.depth = m_viewData.depthTarget;
    postProcessRecordContext.frameInputs.velocity = m_viewData.velocityTarget;
    postProcessRecordContext.frameInputs.reactiveMask =
        m_viewData.reactiveMaskTarget;
    postProcessRecordContext.frameInputs.exposureState =
        m_viewData.exposureState;
    postProcessRecordContext.frameInputs.exposureStateContentHash =
        exposureFrameInput.contentHash;
    postProcessRecordContext.frameInputs.outputFormat =
        m_sceneColorFormatPolicy.toneMappingOutputFormat;
    postProcessRecordContext.frameInputs.frameIndex = m_viewData.frameNumber;
    postProcessRecordContext.frameInputs.fixedDeltaSeconds =
        m_renderScene.GetViewFamily().effectTime.fixedDeltaSeconds;
    postProcessRecordContext.frameInputs.jitterOffset =
        m_viewData.currentTemporalJitter.pixelOffset;
    postProcessRecordContext.frameInputs.currentViewProjection =
        m_viewData.jitteredViewProjectionMatrix;
    postProcessRecordContext.frameInputs.previousViewProjection =
        m_viewData.previousJitteredViewProjectionMatrix;
    postProcessRecordContext.frameInputs.currentViewProjectionValid = true;
    postProcessRecordContext.frameInputs.previousViewProjectionValid =
        m_viewData.previousViewProjectionValid != 0;
    postProcessRecordContext.frameInputs.resetTemporalHistory =
        effectiveTemporalHistory.reset;
    if (m_activeViewHistoryCandidate.has_value() &&
        m_activeViewHistoryAvailability.has_value())
    {
        postProcessRecordContext.frameInputs.historyIdentity =
            *m_activeViewHistoryCandidate;
        postProcessRecordContext.frameInputs.historyResetReasons =
            effectiveTemporalHistory.resetReasons;
        postProcessRecordContext.frameInputs.historyAvailable =
            effectiveTemporalHistory.available;
        // The ordinary reactive and disocclusion tests remain mandatory for
        // animated geometry, changes of view, partial source snapshots and
        // effects whose time-dependent coverage is independent of ECS writes.
        const auto& features = *m_featureSnapshot;
        postProcessRecordContext.frameInputs.stationaryRasterCoverage =
            effectiveTemporalHistory.available && !effectiveTemporalHistory.reset &&
            m_preparedSceneDraws->reusedStaticPreparation &&
            m_viewData.previousViewProjectionValid != 0 &&
            m_viewData.viewProjectionMatrix == m_viewData.previousViewProjectionMatrix &&
            !m_renderScene.GetSettings().rayTracing.enabled && features.metadata.complete &&
            features.metadata.skippedProviderCount == 0 &&
            features.particles.items.empty() && features.water.items.empty() &&
            features.terrain.items.empty() && features.vegetation.empty() && features.rivers.empty() &&
            std::none_of(m_preparedSceneDraws->classification.entries.begin(),
                         m_preparedSceneDraws->classification.entries.end(),
                         [](const auto& item) { return item.skinned; });
    }
    postProcessRecordContext.frameInputs.sceneColorDomain =
        PostProcessColorDomain::SceneLinearHDR;
    postProcessRecordContext.frameInputs.outputColorDomain =
        // sRGB render targets receive linear shader output and apply the
        // final display encode in hardware. The feature later publishes the
        // stored encoded presentation contract on the blackboard.
        IsSRGBFormat(backBufferFormat)
            ? PostProcessColorDomain::DisplayLinearLDR
            : PostProcessColorDomain::DisplayEncodedLDR;
    section.emplace("Setup.ConfigureComposition");
    m_defaultRenderComposition->SetFrameRecordInputs(std::move(compositionInputs));

    const RenderFrameHeaderV5& acceptedHeader =
        m_renderScene.GetAcceptedHeader();
    const RenderViewFamilySnapshot& acceptedViewFamily =
        m_renderScene.GetViewFamily();
    const RenderViewSnapshot& acceptedView = m_renderScene.GetView();
    IRHIDevice* const featureDevice =
        m_renderContext != nullptr
            ? m_renderContext->GetDevice()
            : m_featureReportDeviceForTesting;

    RenderFeatureContext featureContext;
    featureContext.frameIdentity = RenderFrameIdentity{
        acceptedHeader.sequence,
        acceptedHeader.requiredSceneRevision,
        acceptedHeader.surfaceGeneration,
        acceptedHeader.configurationRevision};
    featureContext.frameStamp = acceptedViewFamily.frame;
    featureContext.effectTime = acceptedViewFamily.effectTime;
    featureContext.outputExtent = acceptedViewFamily.extent;
    featureContext.viewFamilyId = acceptedViewFamily.familyId;
    featureContext.primaryViewIndex =
        acceptedViewFamily.primaryViewIndex;
    featureContext.viewCount =
        static_cast<uint32>(acceptedViewFamily.views.size());
    featureContext.viewIdentity = acceptedView.identity;
    featureContext.recordingViewOrdinal =
        passRecordContext.identity.viewOrdinal;
    featureContext.recordEpoch = passRecordContext.identity.recordEpoch;
    featureContext.pipeline = m_renderScene.GetSettings().pipelineRequest;
    featureContext.viewFamily =
        std::make_shared<const RenderViewFamilySnapshot>(acceptedViewFamily);
    featureContext.snapshotInputs = RenderFeatureSnapshotView(
        m_featureSnapshot,
        GetBuiltinRenderFeatureChannelRegistry());
    if (featureDevice != nullptr)
    {
        const RHICapabilities& capabilities =
            featureDevice->GetCapabilities();
        featureContext.backend = capabilities.backendType;
        featureContext.hardwareCapabilities =
            BuildRenderFeatureCapabilityMask(capabilities);
    }

    section.emplace("Setup.FeatureRegistration");
    const RenderFeatureFramePrepareResult featurePrepare = [&]
    {
        const ScopedRenderSetupMeasurement measure("PrepareFeatures");
        return m_defaultRenderComposition->PrepareFrame(featureContext);
    }();
    if (!featurePrepare.Succeeded())
    {
        m_featureCompositionFailureReason =
            featurePrepare.diagnostic.empty()
                ? GetRenderFeatureRegistryCodeName(featurePrepare.code)
                : featurePrepare.diagnostic;
        m_lastAttemptedRenderExecutionReceipt =
            m_defaultRenderComposition->CollectExecutionReceipt(
                m_executionBuildIdentity);
        return;
    }

    const RenderGraphBlackboardProvenance provenance{
        passRecordContext.identity.graphIdentity,
        passRecordContext.identity.graphRecordingGeneration,
        passRecordContext.identity.frameSequence,
        passRecordContext.identity.viewOrdinal,
        passRecordContext.identity.recordEpoch};
    RenderGraphBlackboard blackboard(provenance);
    RenderFeatureGraphBuilder featureGraphBuilder(*m_renderGraph, provenance);
    const RenderFeatureRegistryCode compositionCode = [&]
    {
        const ScopedRenderSetupMeasurement measure("AddFeaturePasses");
        return m_defaultRenderComposition->AddPasses(featureGraphBuilder, blackboard);
    }();

    if (directPreparation.valid())
    {
        section.emplace("Setup.JoinDirectPackets");
        directPreparation.get();
    }
    section.emplace("Setup.PostRegistration");
    const RenderCompositionPassChainSnapshot passChain =
        m_defaultRenderComposition->CollectPassChainSnapshot(
            featurePrepare.pipeline.resolvedRecipe);
    ++m_passChainStats.frameCount;
    m_passChainStats.passStatuses = passChain.passStatuses;
    m_passChainStats.registeredPassCount = passChain.registeredPassCount;
    m_passChainStats.graphPassCount = passChain.graphPassCount;
    m_passChainStats.skippedDisabledPassCount =
        passChain.skippedDisabledPassCount;
    m_passChainStats.skippedUnsupportedPassCount =
        passChain.skippedUnsupportedPassCount;

    for (const std::string& unsupportedName :
         passChain.unsupportedPassNames)
    {
        const auto statusIt = std::find_if(
            passChain.passStatuses.begin(),
            passChain.passStatuses.end(),
            [&unsupportedName](const RenderPassStatus& status)
            {
                return status.name == unsupportedName;
            });
        const bool alreadyLogged = std::find(
            m_loggedUnsupportedPassNames.begin(),
            m_loggedUnsupportedPassNames.end(),
            unsupportedName) != m_loggedUnsupportedPassNames.end();
        if (!alreadyLogged)
        {
            const std::string reason =
                statusIt != passChain.passStatuses.end() &&
                        !statusIt->unsupportedReason.empty()
                    ? statusIt->unsupportedReason
                    : "Unsupported";
            RVX_CORE_WARN(
                "SceneRenderer: Skipping unsupported requested pass '{}': {}",
                unsupportedName,
                reason);
            m_loggedUnsupportedPassNames.push_back(unsupportedName);
        }
    }

    if (compositionCode != RenderFeatureRegistryCode::Success)
    {
        m_featureCompositionFailureReason =
            GetRenderFeatureRegistryCodeName(compositionCode);
        m_featureCompositionFailureReason =
            m_defaultRenderComposition->GetCompositionFailureDiagnostic(
                featurePrepare.pipeline.resolvedRecipe, compositionCode);
        m_lastAttemptedRenderExecutionReceipt =
            m_defaultRenderComposition->CollectExecutionReceipt(
                m_executionBuildIdentity);
        return;
    }

    if (m_qualificationCaptureBridge.IsAwaitingGraphRecord())
    {
        // The capture consumer is deliberately local to the renderer facade:
        // it adds no feature implementation and cannot publish a substitute
        // scene surface. It only retains the exact typed feature outputs
        // already composed into this graph.
        RenderFeatureDescriptor captureConsumer;
        captureConsumer.featureId = BuiltinRenderFeatureIds::PostProcessPipeline;
        captureConsumer.schemaVersion = 1;
        captureConsumer.name = "RenderQualityCapture";
        captureConsumer.phase = RenderFeaturePhase::Present;
        captureConsumer.consumedResources = {
            {PostProcessOutputs::ResourceId, PostProcessOutputs::SchemaVersion},
            {TranslucencyOutputs::ResourceId, TranslucencyOutputs::SchemaVersion},
            {AmbientOcclusionOutputs::ResourceId,
             AmbientOcclusionOutputs::SchemaVersion}};

        RenderGraphBlackboardCode captureCode =
            RenderGraphBlackboardCode::Success;
        const PostProcessOutputs* const postProcess =
            blackboard.Require<PostProcessOutputs>(
                captureConsumer.featureId, captureConsumer, &captureCode);
        const TranslucencyOutputs* const translucency =
            captureCode == RenderGraphBlackboardCode::Success
                ? blackboard.Require<TranslucencyOutputs>(
                    captureConsumer.featureId, captureConsumer, &captureCode)
                : nullptr;
        const AmbientOcclusionOutputs* const ambientOcclusion =
            captureCode == RenderGraphBlackboardCode::Success
                ? blackboard.Require<AmbientOcclusionOutputs>(
                    captureConsumer.featureId, captureConsumer, &captureCode)
                : nullptr;

        bool reverseZ = false;
        const bool captureInputsValid =
            captureCode == RenderGraphBlackboardCode::Success &&
            postProcess != nullptr && translucency != nullptr &&
            ambientOcclusion != nullptr &&
            postProcess->provenance == provenance &&
            translucency->provenance == provenance &&
            ambientOcclusion->provenance == provenance &&
            postProcess->frameIdentity == featureContext.frameIdentity &&
            translucency->frameIdentity == featureContext.frameIdentity &&
            ambientOcclusion->frameIdentity == featureContext.frameIdentity &&
            postProcess->viewIdentity == featureContext.viewIdentity &&
            translucency->viewIdentity == featureContext.viewIdentity &&
            ambientOcclusion->viewIdentity == featureContext.viewIdentity &&
            TryDerivePerspectiveCaptureDepthConvention(acceptedView, reverseZ);
        if (!captureInputsValid)
        {
            // Qualification is intentionally optional for the visualizer but
            // never partial: the ordinary render remains valid while this
            // one-shot request receives an observable rejected state.
            m_qualificationCaptureBridge.RejectPending();
        }
        else
        {
            QualificationCaptureGraphInputs captureInputs;
            captureInputs.provenance = provenance;
            captureInputs.frameIdentity = featureContext.frameIdentity;
            captureInputs.viewIdentity = featureContext.viewIdentity;
            captureInputs.nearPlane = acceptedView.nearPlane;
            captureInputs.farPlane = acceptedView.farPlane;
            captureInputs.originBottomLeft = featureDevice != nullptr &&
                featureDevice->GetBackendType() == RHIBackendType::OpenGL;
            captureInputs.reverseZ = reverseZ;
            captureInputs.perspectiveProjection = true;
            captureInputs.sources = {{
                {QualificationCaptureAttachmentSemantic::BeautyLDR,
                 postProcess->presentableColor,
                 postProcess->presentableColorMetadata,
                 blackboard.GetProducer(PostProcessOutputs::ResourceId)},
                {QualificationCaptureAttachmentSemantic::PreToneHDR,
                 translucency->hdrSceneColor,
                 translucency->hdrSceneColorMetadata,
                 blackboard.GetProducer(TranslucencyOutputs::ResourceId)},
                {QualificationCaptureAttachmentSemantic::LinearDepth,
                 translucency->temporalLinearDepth.IsValid() ? translucency->temporalLinearDepth : translucency->deviceDepth,
                 translucency->temporalLinearDepth.IsValid() ? translucency->temporalLinearDepthMetadata : translucency->deviceDepthMetadata,
                 blackboard.GetProducer(TranslucencyOutputs::ResourceId)},
                {QualificationCaptureAttachmentSemantic::Normal,
                 translucency->worldNormal,
                 translucency->worldNormalMetadata,
                 blackboard.GetProducer(TranslucencyOutputs::ResourceId)},
                {QualificationCaptureAttachmentSemantic::Velocity,
                 translucency->velocity,
                 translucency->velocityMetadata,
                 blackboard.GetProducer(TranslucencyOutputs::ResourceId)},
                {QualificationCaptureAttachmentSemantic::AmbientOcclusion,
                 ambientOcclusion->ambientOcclusion,
                 ambientOcclusion->ambientOcclusionMetadata,
                 blackboard.GetProducer(AmbientOcclusionOutputs::ResourceId)},
                {QualificationCaptureAttachmentSemantic::ReactiveMask,
                 translucency->reactiveMask,
                 translucency->reactiveMaskMetadata,
                 blackboard.GetProducer(TranslucencyOutputs::ResourceId)}}};
            if (featureDevice == nullptr ||
                !m_qualificationCaptureBridge.Record(
                    *m_renderGraph, *featureDevice, captureInputs))
            {
                RVX_RENDER_WARN(
                    "SceneRenderer: RenderQuality qualification capture could not record a complete typed attachment bundle");
            }
        }
    }

    // The PostProcessPipeline feature is the sole owner of the typed HDR to
    // presentation boundary. SceneRenderer deliberately has no direct stack
    // execution bypass: the feature consumes TranslucencyOutputs v5 and
    // publishes PostProcessOutputs v2 inside the same graph composition.
    m_postProcessStats.stackStats = m_defaultRenderComposition->PostProcessGetLastPlanStats();
}

void SceneRenderer::AddPass(std::unique_ptr<IRenderPass> pass)
{
    InvalidateRenderFramePlan();
    if (m_defaultRenderComposition == nullptr)
    {
        m_defaultRenderComposition =
            std::make_unique<DefaultRenderComposition>();
    }
    m_defaultRenderComposition->GetPassBundle().AddPass(
        std::move(pass),
        m_renderContext != nullptr ? m_renderContext->GetDevice() : nullptr);
}

void SceneRenderer::RefreshFrameDiagnosticsForTesting(bool graphBuilt)
{
    m_passChainStats = {};
    if (GetRenderPassRegistry())
    {
        m_passChainStats.passStatuses = GetRenderPassRegistry()->GetPassStatuses();
        m_passChainStats.registeredPassCount = m_passChainStats.passStatuses.size();

        for (const RenderPassStatus& status : m_passChainStats.passStatuses)
        {
            if (!status.requestedEnabled)
            {
                ++m_passChainStats.skippedDisabledPassCount;
                continue;
            }

            if (!status.supported)
            {
                ++m_passChainStats.skippedUnsupportedPassCount;
                continue;
            }

            if (!status.enabled)
            {
                ++m_passChainStats.skippedDisabledPassCount;
                continue;
            }

            ++m_passChainStats.graphPassCount;
        }
    }

    RefreshFrameDiagnostics(false, false, graphBuilt, false, nullptr);
}

bool SceneRenderer::RemovePass(const char* name)
{
    InvalidateRenderFramePlan();
    if (m_defaultRenderComposition == nullptr || name == nullptr)
    {
        return false;
    }
    return m_defaultRenderComposition->GetPassBundle().RemovePass(name);
}

void SceneRenderer::ClearPasses()
{
    InvalidateRenderFramePlan();
    if (m_defaultRenderComposition != nullptr)
    {
        m_defaultRenderComposition->GetPassBundle().Clear();
    }
    m_passChainStats = {};
    m_loggedUnsupportedPassNames.clear();
}

size_t SceneRenderer::GetPassCount() const
{
    return GetRenderPassRegistry() ? GetRenderPassRegistry()->GetPassCount() : 0;
}

bool SceneRenderer::AddPreGraphPrepareCallback(const void* owner, PreGraphPrepareCallback callback)
{
    if (!owner || !callback)
        return false;

    const auto it = std::find_if(
        m_preGraphPrepareCallbacks.begin(),
        m_preGraphPrepareCallbacks.end(),
        [owner](const PreGraphPrepareCallbackEntry& entry)
        {
            return entry.owner == owner;
        });
    if (it != m_preGraphPrepareCallbacks.end())
        return false;

    InvalidateRenderFramePlan();

    PreGraphPrepareCallbackEntry entry;
    entry.owner = owner;
    entry.callback = std::move(callback);
    m_preGraphPrepareCallbacks.push_back(std::move(entry));
    return true;
}

bool SceneRenderer::RemovePreGraphPrepareCallback(const void* owner)
{
    if (!owner)
        return false;

    const auto it = std::find_if(
        m_preGraphPrepareCallbacks.begin(),
        m_preGraphPrepareCallbacks.end(),
        [owner](const PreGraphPrepareCallbackEntry& entry)
        {
            return entry.owner == owner;
        });
    if (it == m_preGraphPrepareCallbacks.end())
        return false;

    InvalidateRenderFramePlan();
    m_preGraphPrepareCallbacks.erase(it);
    return true;
}

void SceneRenderer::RunPreGraphPrepareCallbacks()
{
    const auto callbacks = m_preGraphPrepareCallbacks;
    for (const PreGraphPrepareCallbackEntry& entry : callbacks)
    {
        if (!entry.owner || !entry.callback)
            continue;

        const auto stillRegistered = std::find_if(
            m_preGraphPrepareCallbacks.begin(),
            m_preGraphPrepareCallbacks.end(),
            [&entry](const PreGraphPrepareCallbackEntry& current)
            {
                return current.owner == entry.owner;
            });
        if (stillRegistered == m_preGraphPrepareCallbacks.end())
            continue;

        entry.callback(m_viewData);
    }
}

void SceneRenderer::SetupDefaultPostProcess()
{
    if (!m_renderContext || !m_renderContext->GetDevice() ||
        m_defaultRenderComposition == nullptr)
    {
        return;
    }

    if (!m_defaultRenderComposition->InitializePostProcess(
            m_renderContext->GetDevice(),
            m_pipelineCache.get(),
            m_resourceViewCache.get()))
    {
        RVX_RENDER_ERROR(
            "SceneRenderer: failed to initialize default post-process composition");
        return;
    }

    ApplyPostProcessSettings(MakeDefaultRuntimePostProcessSettings());

    // SetupDefaultRenderFeatures may seal the registry before this stack is
    // constructed. Bind only after the stack, its effects, and its settings
    // are complete; SetStack invalidates any prior frozen graph state.
    if (m_defaultRenderComposition != nullptr && m_defaultRenderComposition->HasPostProcessPipeline())
    {
        m_defaultRenderComposition->PostProcessSetStack(
            GetPostProcessStack());
    }
}

} // namespace RVX
