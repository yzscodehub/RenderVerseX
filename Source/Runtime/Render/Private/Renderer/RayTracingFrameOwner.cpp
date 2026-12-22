#include "Renderer/RayTracingFrameOwner.h"

#include "Core/Log.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Passes/RayTracedReflectionDenoisePass.h"
#include "Render/Passes/RayTracedReflectionPass.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Passes/ShadowPass.h"
#include "Render/RayTracing/HybridRayTracingFramePlan.h"
#include "Render/RayTracing/RayTracingScene.h"
#include "Render/Renderer/RenderScene.h"
#include "Render/Renderer/SceneRendererTypes.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderSubmissionTracker.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace RVX
{
namespace
{
    float ClampFiniteRange(float value, float fallback, float minValue, float maxValue)
    {
        return std::isfinite(value) ? std::clamp(value, minValue, maxValue) : fallback;
    }

    uint32 ResolveRayTracingBudgetReflectionDimension(uint32 dimension, float scale)
    {
        if (dimension == 0)
            return 0;

        const float scaled = std::ceil(static_cast<float>(dimension) * scale);
        return std::max(1u, static_cast<uint32>(scaled));
    }

    uint64 EstimateRayTracingPixelCount(uint32 width, uint32 height)
    {
        return static_cast<uint64>(width) * static_cast<uint64>(height);
    }

    uint64 EstimateReflectionRayCount(uint32 width, uint32 height, float resolutionScale, uint32 samplesPerPixel)
    {
        const uint32 scaledWidth = ResolveRayTracingBudgetReflectionDimension(width, resolutionScale);
        const uint32 scaledHeight = ResolveRayTracingBudgetReflectionDimension(height, resolutionScale);
        return EstimateRayTracingPixelCount(scaledWidth, scaledHeight) * static_cast<uint64>(samplesPerPixel);
    }

    float ReduceReflectionResolutionScaleToFitRayBudget(uint32 width,
                                                        uint32 height,
                                                        float resolutionScale,
                                                        float minResolutionScale,
                                                        uint32 samplesPerPixel,
                                                        uint64 availableRayBudget)
    {
        if (width == 0 || height == 0 || samplesPerPixel == 0 || availableRayBudget == 0)
        {
            return minResolutionScale;
        }

        float scale = std::clamp(resolutionScale, minResolutionScale, 1.0f);
        uint64 estimatedRayCount = EstimateReflectionRayCount(width, height, scale, samplesPerPixel);
        while (estimatedRayCount > availableRayBudget && scale > minResolutionScale)
        {
            const uint32 scaledWidth = ResolveRayTracingBudgetReflectionDimension(width, scale);
            const uint32 scaledHeight = ResolveRayTracingBudgetReflectionDimension(height, scale);

            float nextScale = scale;
            if (scaledWidth > 1)
            {
                nextScale = std::min(
                    nextScale,
                    std::nextafter(static_cast<float>(scaledWidth - 1u) / static_cast<float>(width), 0.0f));
            }
            if (scaledHeight > 1)
            {
                nextScale = std::min(
                    nextScale,
                    std::nextafter(static_cast<float>(scaledHeight - 1u) / static_cast<float>(height), 0.0f));
            }

            nextScale = std::max(minResolutionScale, nextScale);
            if (nextScale >= scale)
            {
                break;
            }

            scale = nextScale;
            estimatedRayCount = EstimateReflectionRayCount(width, height, scale, samplesPerPixel);
        }

        return scale;
    }

    uint32 EstimateReflectionDenoiseKernelTapCount(uint32 radius)
    {
        if (radius == 0)
            return 0;

        const uint32 diameter = radius * 2u + 1u;
        return diameter * diameter;
    }

    uint64 EstimateReflectionDenoiseTapCount(uint32 width, uint32 height, float resolutionScale, uint32 radius)
    {
        const uint32 scaledWidth = ResolveRayTracingBudgetReflectionDimension(width, resolutionScale);
        const uint32 scaledHeight = ResolveRayTracingBudgetReflectionDimension(height, resolutionScale);
        return EstimateRayTracingPixelCount(scaledWidth, scaledHeight) *
               static_cast<uint64>(EstimateReflectionDenoiseKernelTapCount(radius));
    }

    uint32 ApplyRayTracingGpuBudgetScale(uint32 value, uint32 minValue, float qualityScale)
    {
        if (value == 0 || qualityScale >= 0.999f)
            return value;

        const uint32 scaledValue = std::max(minValue,
                                           static_cast<uint32>(std::floor(static_cast<float>(value) * qualityScale)));
        if (scaledValue == value && value > minValue)
            return value - 1u;

        return scaledValue;
    }

} // namespace

void RayTracingFrameOwner::Initialize(IRHIDevice* device)
{
    m_rayTracingSceneManager = std::make_unique<RayTracingSceneManager>();
    m_rayTracingSceneManager->Initialize(device);
    m_rayTracingSceneStats = m_rayTracingSceneManager->GetStats();
}

void RayTracingFrameOwner::Shutdown()
{
    if (m_rayTracingSceneManager)
    {
        ReleaseUnsubmitted();
        m_rayTracingSceneManager->Shutdown();
        m_rayTracingSceneManager.reset();
    }
    m_rayTracingSceneRecordingToken = {};
    m_rayTracingSceneStats = {};
    m_rayTracingFrameBudgetStats = {};
}

bool RayTracingFrameOwner::HasMissingRecordingToken() const noexcept
{
    return m_rayTracingSceneStats.prepared && !m_rayTracingSceneRecordingToken.IsValid();
}

bool RayTracingFrameOwner::NotifySubmission(
    const GPUCompletionToken& completion, RenderSubmissionTracker& tracker,
    const HybridRayTracingFramePlan* hybridPlan, bool& submissionAccepted)
{
    bool rayTracingSceneSubmissionAccepted = hybridPlan == nullptr;
    if (m_rayTracingSceneManager != nullptr &&
        m_rayTracingSceneRecordingToken.IsValid())
    {
        const bool sceneSubmissionAccepted =
            m_rayTracingSceneManager->NotifySubmission(
                m_rayTracingSceneRecordingToken, completion, tracker);
        if (!sceneSubmissionAccepted)
        {
            RVX_RENDER_ERROR(
                "SceneRenderer: ray-tracing scene rejected exact submission evidence");
            submissionAccepted = false;
        }
        if (hybridPlan != nullptr)
        {
            const RayTracingSceneExecutionReceipt& sceneReceipt =
                m_rayTracingSceneManager->GetExecutionReceipt();
            rayTracingSceneSubmissionAccepted = sceneSubmissionAccepted &&
                sceneReceipt.submitted &&
                sceneReceipt.preparationGeneration ==
                    hybridPlan
                        ->GetRayTracingScenePreparationGeneration() &&
                sceneReceipt.structuralSignature.hash ==
                    hybridPlan
                        ->GetRayTracingSceneStructuralHash();
            if (!rayTracingSceneSubmissionAccepted)
            {
                RVX_RENDER_ERROR(
                    "SceneRenderer: submitted ray-tracing scene did not match the frozen HybridRayTracing plan");
                submissionAccepted = false;
            }
        }
        m_rayTracingSceneRecordingToken = {};
        m_rayTracingSceneStats = m_rayTracingSceneManager->GetStats();
    }
    return rayTracingSceneSubmissionAccepted;
}

void RayTracingFrameOwner::ReleaseUnsubmitted()
{
    if (m_rayTracingSceneManager != nullptr &&
        m_rayTracingSceneRecordingToken.IsValid())
    {
        m_rayTracingSceneManager->ReleaseUnsubmitted(
            m_rayTracingSceneRecordingToken);
        m_rayTracingSceneRecordingToken = {};
        m_rayTracingSceneStats = m_rayTracingSceneManager->GetStats();
    }
}

void RayTracingFrameOwner::RetireOwnerSnapshots(
    const GPUCompletionToken& completion, RenderRetirementQueue& retirement)
{
    if (m_rayTracingSceneManager)
    {
        m_rayTracingSceneManager->RetireOwnerSnapshots(completion, retirement);
    }
}

void RayTracingFrameOwner::Prepare(
    const RenderScene& scene, const RenderResourceRegistry* resources,
    RenderSubmissionTracker* tracker, std::span<const uint32> candidates,
    bool requested, bool diffuseGIEnabled)
{
    m_rayTracingSceneStats = {};
    m_rayTracingSceneRecordingToken = {};

    if (m_rayTracingSceneManager && tracker)
    {
        (void)m_rayTracingSceneManager->PollCompletedBLASCompaction(*tracker);
    }
    if (!requested)
    {
        m_rayTracingSceneStats.supported =
            m_rayTracingSceneManager && m_rayTracingSceneManager->IsSupported();
        return;
    }

    if (!m_rayTracingSceneManager || !resources)
    {
        m_rayTracingSceneStats.fallbackReason = "ray tracing scene dependencies are unavailable";
        return;
    }

    if (!m_rayTracingSceneManager->IsSupported())
    {
        m_rayTracingSceneStats = m_rayTracingSceneManager->GetStats();
        m_rayTracingSceneStats.fallbackReason = "RHI device does not support ray tracing";
        return;
    }

    m_rayTracingSceneManager->SetBLASCacheEvictionFrameThreshold(
        m_rayTracingBudgetSettings.blasCacheEvictionFrameThreshold);
    m_rayTracingSceneManager->SetTrackedResourceBudget(
        m_rayTracingBudgetSettings.enabled ? m_rayTracingBudgetSettings.maxTrackedResourceBytes : 0u);

    RayTracingSceneOptions options;
    options.includeTransparent = diffuseGIEnabled;
    std::vector<uint32> giCandidates;
    if (diffuseGIEnabled)
    {
        giCandidates.reserve(scene.GetObjectCount());
        for (uint32 i = 0; i < scene.GetObjectCount(); ++i)
        {
            giCandidates.push_back(i);
        }
    }
    RayTracingSceneBuildPlan plan = BuildRayTracingSceneBuildPlan(
        scene,
        diffuseGIEnabled ? std::span<const uint32>(giCandidates) : candidates,
        *resources,
        options);

    m_rayTracingSceneManager->Prepare(plan);
    m_rayTracingSceneStats = m_rayTracingSceneManager->GetStats();
}

RayTracingSceneRecordInput RayTracingFrameOwner::AddBuildPass(
    RenderGraph* graph, bool required)
{
    RayTracingSceneRecordInput result;
    result.required = required;
    if (!graph || !m_rayTracingSceneManager ||
        !m_rayTracingSceneStats.prepared)
    {
        return result;
    }

    RHIBuffer* instanceBuffer = m_rayTracingSceneManager->GetInstanceBuffer();
    RHIBuffer* tlasScratch = m_rayTracingSceneManager->GetTopLevelScratchBuffer();
    RHIAccelerationStructureRef topLevelAS(
        m_rayTracingSceneManager->GetTopLevelAS());
    RHIBuffer* const topLevelASStorage =
        topLevelAS ? topLevelAS->GetStorageBuffer() : nullptr;
    const RayTracingTLASStructuralSignature& structuralSignature =
        m_rayTracingSceneManager->GetPreparedTLASStructuralSignature();
    if (!instanceBuffer || !tlasScratch || !topLevelAS ||
        !topLevelASStorage ||
        !HasFlag(topLevelASStorage->GetUsage(),
                 RHIBufferUsage::AccelerationStructureStorage) ||
        !topLevelASStorage->GetResourceInstanceId().IsValid() ||
        m_rayTracingSceneStats.preparationGeneration == 0 ||
        structuralSignature.hash == 0)
    {
        return result;
    }

    std::vector<RHIBuffer*> blasScratchBuffers;
    m_rayTracingSceneManager->GatherPendingBuildScratchBuffers(blasScratchBuffers);

    std::vector<RGBufferHandle> blasScratchHandles;
    blasScratchHandles.reserve(blasScratchBuffers.size());
    for (RHIBuffer* scratchBuffer : blasScratchBuffers)
    {
        if (!scratchBuffer)
            continue;

        RGBufferHandle scratchBufferHandle =
            graph->ImportBuffer(RHIBufferRef(scratchBuffer), RHIResourceState::Common);
        graph->SetExportState(scratchBufferHandle, RHIResourceState::Common);
        blasScratchHandles.push_back(scratchBufferHandle);
    }

    struct RayTracingSceneBuildPassData
    {
        RayTracingSceneManager* manager = nullptr;
        RayTracingSceneRecordingToken* recordingToken = nullptr;
        RGBufferHandle instanceBuffer;
        std::vector<RGBufferHandle> blasScratchBuffers;
        RGBufferHandle tlasScratch;
        RHIAccelerationStructureRef topLevelAS;
        RHIResourceInstanceId topLevelASStorageId{};
        RGBufferHandle topLevelASStorage;
    };

    RGBufferHandle instanceHandle =
        graph->ImportBuffer(RHIBufferRef(instanceBuffer), RHIResourceState::ShaderResource);
    RGBufferHandle scratchHandle =
        graph->ImportBuffer(RHIBufferRef(tlasScratch), RHIResourceState::Common);
    const RHIBufferAccessSnapshot topLevelASStorageAccess =
        MakeRHIBufferAccessSnapshot(
            RHIResourceState::AccelerationStructureRead,
            RHIShaderStage::AllRayTracing);
    RGBufferHandle topLevelASStorageHandle = graph->ImportBuffer(
        RHIBufferRef(topLevelASStorage),
        topLevelASStorageAccess);
    graph->SetExportState(instanceHandle, RHIResourceState::ShaderResource);
    graph->SetExportState(scratchHandle, RHIResourceState::Common);
    graph->SetExportAccess(
        topLevelASStorageHandle,
        topLevelASStorageAccess.uniformAccess);

    result.topLevelAS = topLevelAS;
    result.storageResourceId = topLevelASStorage->GetResourceInstanceId();
    result.topLevelASStorage = topLevelASStorageHandle;
    result.preparationGeneration =
        m_rayTracingSceneStats.preparationGeneration;
    result.structuralHash = structuralSignature.hash;

    graph->AddPass<RayTracingSceneBuildPassData>(
        "RayTracingSceneBuild",
        RenderGraphPassType::RayTracing,
        [this,
         instanceHandle,
         blasScratchHandles,
         scratchHandle,
         topLevelAS,
         topLevelASStorageHandle,
         topLevelASStorageId = result.storageResourceId](
            RenderGraphBuilder& builder,
            RayTracingSceneBuildPassData& data)
        {
            data.manager = m_rayTracingSceneManager.get();
            data.recordingToken = &m_rayTracingSceneRecordingToken;
            data.instanceBuffer = builder.Read(instanceHandle, RHIShaderStage::AllRayTracing);
            data.blasScratchBuffers.clear();
            data.blasScratchBuffers.reserve(blasScratchHandles.size());
            for (RGBufferHandle handle : blasScratchHandles)
            {
                data.blasScratchBuffers.push_back(builder.Write(handle, RHIResourceState::UnorderedAccess));
            }
            data.tlasScratch = builder.Write(scratchHandle, RHIResourceState::UnorderedAccess);
            data.topLevelAS = topLevelAS;
            data.topLevelASStorageId = topLevelASStorageId;
            data.topLevelASStorage = builder.Write(
                topLevelASStorageHandle,
                RHIResourceState::AccelerationStructureBuildWrite);
        },
        [](const RayTracingSceneBuildPassData& data,
           RenderGraphPassContext& context)
        {
            if (data.manager == nullptr || data.recordingToken == nullptr ||
                !data.topLevelAS || !data.topLevelASStorage.IsValid() ||
                data.manager->GetTopLevelAS() != data.topLevelAS.Get() ||
                data.topLevelAS->GetStorageBuffer() == nullptr ||
                data.topLevelAS->GetStorageBuffer()->GetResourceInstanceId() !=
                    data.topLevelASStorageId ||
                context.GetBuffer(data.topLevelASStorage) !=
                    data.topLevelAS->GetStorageBuffer() ||
                !data.manager->RecordBuildCommands(
                    context.Commands(),
                    *data.recordingToken,
                    RayTracingSceneRecordingFlags::EnableBLASCompaction))
            {
                context.MarkExecutionFailed(
                    "RayTracingSceneBuild did not produce a submission-bound recording token");
            }
        });
    return result;
}
void RayTracingFrameOwner::ApplyBudgetSettings(const SceneRayTracingBudgetSettings& settings)
{
    m_rayTracingBudgetSettings = settings;
    m_rayTracingBudgetSettings.maxTrackedResourceBytes = settings.maxTrackedResourceBytes;
    m_rayTracingBudgetSettings.maxMeasuredGpuMs =
        ClampFiniteRange(settings.maxMeasuredGpuMs, 0.0f, 0.0f, 1000.0f);
    m_rayTracingBudgetSettings.maxShadowMeasuredGpuMs =
        ClampFiniteRange(settings.maxShadowMeasuredGpuMs, 0.0f, 0.0f, 1000.0f);
    m_rayTracingBudgetSettings.maxReflectionMeasuredGpuMs =
        ClampFiniteRange(settings.maxReflectionMeasuredGpuMs, 0.0f, 0.0f, 1000.0f);
    m_rayTracingBudgetSettings.gpuTimingHysteresis =
        ClampFiniteRange(settings.gpuTimingHysteresis, 0.15f, 0.0f, 0.95f);
    m_rayTracingBudgetSettings.gpuTimingRecoveryRate =
        ClampFiniteRange(settings.gpuTimingRecoveryRate, 0.05f, 0.001f, 1.0f);
    m_rayTracingBudgetSettings.gpuTimingAdjustmentFrameCount =
        std::clamp(settings.gpuTimingAdjustmentFrameCount, 1u, 120u);
    m_rayTracingBudgetSettings.minReflectionResolutionScale =
        ClampFiniteRange(settings.minReflectionResolutionScale, 0.25f, 0.25f, 1.0f);
    m_rayTracingBudgetSettings.minShadowSamplesPerPixel =
        std::clamp(settings.minShadowSamplesPerPixel, 1u, 8u);
    m_rayTracingBudgetSettings.minReflectionSamplesPerPixel =
        std::clamp(settings.minReflectionSamplesPerPixel, 1u, 4u);
    m_rayTracingBudgetSettings.minReflectionDenoiseRadius =
        std::min(settings.minReflectionDenoiseRadius, 3u);
    m_rayTracingBudgetSettings.blasCacheEvictionFrameThreshold =
        std::min<uint64>(settings.blasCacheEvictionFrameThreshold, 36000u);
    if (!m_rayTracingBudgetSettings.enabled)
    {
        m_rayTracingGpuBudgetQualityScale = 1.0f;
        m_rayTracingShadowGpuBudgetQualityScale = 1.0f;
        m_rayTracingReflectionGpuBudgetQualityScale = 1.0f;
        m_rayTracingLastMeasuredGpuMs = 0.0f;
        m_rayTracingLastShadowMeasuredGpuMs = 0.0f;
        m_rayTracingLastReflectionMeasuredGpuMs = 0.0f;
        m_rayTracingLastMeasuredGpuMsValid = false;
        m_rayTracingLastShadowMeasuredGpuMsValid = false;
        m_rayTracingLastReflectionMeasuredGpuMsValid = false;
        m_rayTracingGpuBudgetLastShadowEndTimestamp = 0;
        m_rayTracingGpuBudgetLastReflectionEndTimestamp = 0;
        m_rayTracingGpuBudgetOverBudgetFrameCount = 0;
        m_rayTracingGpuBudgetUnderBudgetFrameCount = 0;
        m_rayTracingShadowGpuBudgetOverBudgetFrameCount = 0;
        m_rayTracingShadowGpuBudgetUnderBudgetFrameCount = 0;
        m_rayTracingReflectionGpuBudgetOverBudgetFrameCount = 0;
        m_rayTracingReflectionGpuBudgetUnderBudgetFrameCount = 0;
    }
    else
    {
        if (m_rayTracingBudgetSettings.maxMeasuredGpuMs <= 0.0f)
        {
            m_rayTracingGpuBudgetQualityScale = 1.0f;
            m_rayTracingLastMeasuredGpuMs = 0.0f;
            m_rayTracingLastMeasuredGpuMsValid = false;
            m_rayTracingGpuBudgetOverBudgetFrameCount = 0;
            m_rayTracingGpuBudgetUnderBudgetFrameCount = 0;
        }
        if (m_rayTracingBudgetSettings.maxShadowMeasuredGpuMs <= 0.0f)
        {
            m_rayTracingShadowGpuBudgetQualityScale = 1.0f;
            m_rayTracingLastShadowMeasuredGpuMs = 0.0f;
            m_rayTracingLastShadowMeasuredGpuMsValid = false;
            m_rayTracingShadowGpuBudgetOverBudgetFrameCount = 0;
            m_rayTracingShadowGpuBudgetUnderBudgetFrameCount = 0;
        }
        if (m_rayTracingBudgetSettings.maxReflectionMeasuredGpuMs <= 0.0f)
        {
            m_rayTracingReflectionGpuBudgetQualityScale = 1.0f;
            m_rayTracingLastReflectionMeasuredGpuMs = 0.0f;
            m_rayTracingLastReflectionMeasuredGpuMsValid = false;
            m_rayTracingReflectionGpuBudgetOverBudgetFrameCount = 0;
            m_rayTracingReflectionGpuBudgetUnderBudgetFrameCount = 0;
        }
    }
}

void RayTracingFrameOwner::ApplyBudget(
    uint32 width, uint32 height,
    const RayTracedShadowPassStats& previousShadowStats,
    const RayTracedReflectionPassStats& previousReflectionStats,
    ShadowPassConfig& shadowConfig, RayTracedReflectionPassConfig& reflectionConfig,
    RayTracedReflectionDenoisePassConfig& denoiseConfig,
    bool shadowRequested, bool reflectionRequested, bool denoiseRequested)
{


    SceneRayTracingFrameStats budgetStats;
    budgetStats.budgetEnabled = m_rayTracingBudgetSettings.enabled;
    budgetStats.rayBudget = m_rayTracingBudgetSettings.maxRayCount;
    budgetStats.denoiseTapBudget = m_rayTracingBudgetSettings.maxDenoiseTapCount;
    budgetStats.trackedResourceBudget = m_rayTracingBudgetSettings.maxTrackedResourceBytes;
    budgetStats.shadowRequested = shadowRequested;
    budgetStats.reflectionRequested = reflectionRequested;
    budgetStats.reflectionDenoiseRequested = denoiseRequested;
    budgetStats.cachedBLASCount = m_rayTracingSceneStats.cachedBLASCount;
    budgetStats.evictedBLASCount = m_rayTracingSceneStats.evictedBLASCount;
    budgetStats.resourceBudgetEvictedBLASCount = m_rayTracingSceneStats.resourceBudgetEvictedBLASCount;
    budgetStats.releasedBLASScratchCount = m_rayTracingSceneStats.releasedBLASScratchCount;
    budgetStats.pendingBLASScratchReleaseCount = m_rayTracingSceneStats.pendingBLASScratchReleaseCount;
    budgetStats.cachedBLASAccelerationStructureBytes =
        m_rayTracingSceneStats.cachedBLASAccelerationStructureBytes;
    budgetStats.cachedBLASScratchBytes = m_rayTracingSceneStats.cachedBLASScratchBytes;
    budgetStats.releasedBLASScratchBytes = m_rayTracingSceneStats.releasedBLASScratchBytes;
    budgetStats.topLevelAccelerationStructureBytes =
        m_rayTracingSceneStats.topLevelAccelerationStructureBytes;
    budgetStats.topLevelScratchBytes = m_rayTracingSceneStats.topLevelScratchBytes;
    budgetStats.instanceBufferBytes = m_rayTracingSceneStats.instanceBufferBytes;
    budgetStats.materialMetadataBufferBytes = m_rayTracingSceneStats.materialMetadataBufferBytes;
    budgetStats.alphaMetadataBufferBytes = m_rayTracingSceneStats.alphaMetadataBufferBytes;
    budgetStats.totalTrackedResourceBytes = m_rayTracingSceneStats.totalTrackedResourceBytes;
    budgetStats.resourceByteAccountingOverflowed = m_rayTracingSceneStats.resourceByteAccountingOverflowed;
    budgetStats.resourceBudgetExceeded =
        m_rayTracingBudgetSettings.enabled &&
        m_rayTracingBudgetSettings.maxTrackedResourceBytes > 0 &&
        m_rayTracingSceneStats.resourceBudgetExceeded;
    budgetStats.resourceBudgetEvictionAttempted = m_rayTracingSceneStats.resourceBudgetEvictionAttempted;
    budgetStats.shadowWidth = shadowRequested ? width : 0;
    budgetStats.shadowHeight = shadowRequested ? height : 0;

    const uint32 requestedShadowSamples =
        shadowRequested ? std::clamp(shadowConfig.rayTracedSamplesPerPixel, 1u, 8u) : 0u;
    const uint32 requestedReflectionSamples =
        reflectionRequested ? std::clamp(reflectionConfig.samplesPerPixel, 1u, 4u) : 0u;
    const float requestedReflectionScale =
        reflectionRequested ? ClampFiniteRange(reflectionConfig.resolutionScale, 1.0f, 0.25f, 1.0f) : 0.0f;
    const uint32 requestedDenoiseRadius = denoiseRequested ? std::min(denoiseConfig.radius, 3u) : 0u;

    uint32 appliedShadowSamples = requestedShadowSamples;
    uint32 appliedReflectionSamples = requestedReflectionSamples;
    float appliedReflectionScale = requestedReflectionScale;
    uint32 appliedDenoiseRadius = requestedDenoiseRadius;

    const auto estimateShadowRays =
        [width, height](uint32 samplesPerPixel) -> uint64
        {
            return EstimateRayTracingPixelCount(width, height) *
                   static_cast<uint64>(samplesPerPixel);
        };
    const auto estimateReflectionRays =
        [width, height](float resolutionScale, uint32 samplesPerPixel) -> uint64
        {
            return EstimateReflectionRayCount(width,
                                              height,
                                              resolutionScale,
                                              samplesPerPixel);
        };
    const auto estimateTotalRays =
        [&](uint32 shadowSamples, float reflectionScale, uint32 reflectionSamples) -> uint64
        {
            const uint64 shadowRays = shadowRequested ? estimateShadowRays(shadowSamples) : 0u;
            const uint64 reflectionRays = reflectionRequested
                                              ? estimateReflectionRays(reflectionScale, reflectionSamples)
                                              : 0u;
            return shadowRays + reflectionRays;
        };

    budgetStats.requestedShadowSamplesPerPixel = requestedShadowSamples;
    budgetStats.requestedReflectionSamplesPerPixel = requestedReflectionSamples;
    budgetStats.requestedReflectionResolutionScale = requestedReflectionScale;
    budgetStats.requestedReflectionDenoiseRadius = requestedDenoiseRadius;
    budgetStats.requestedReflectionDenoiseKernelTapCount =
        EstimateReflectionDenoiseKernelTapCount(requestedDenoiseRadius);
    budgetStats.estimatedRayCountBeforeBudget =
        estimateTotalRays(requestedShadowSamples, requestedReflectionScale, requestedReflectionSamples);
    budgetStats.estimatedDenoiseTapCountBeforeBudget =
        denoiseRequested
            ? EstimateReflectionDenoiseTapCount(width,
                                                height,
                                                requestedReflectionScale,
                                                requestedDenoiseRadius)
            : 0u;

    const bool shadowTimingAvailable = previousShadowStats.gpuTimingResultAvailable;
    const bool reflectionTimingAvailable = previousReflectionStats.gpuTimingResultAvailable;
    const bool hasNewShadowGpuTimingSample =
        shadowTimingAvailable &&
        previousShadowStats.gpuTimingEndTimestamp != m_rayTracingGpuBudgetLastShadowEndTimestamp;
    const bool hasNewReflectionGpuTimingSample =
        reflectionTimingAvailable &&
        previousReflectionStats.gpuTimingEndTimestamp != m_rayTracingGpuBudgetLastReflectionEndTimestamp;
    const bool hasNewGpuTimingSample = hasNewShadowGpuTimingSample || hasNewReflectionGpuTimingSample;

    if (hasNewGpuTimingSample)
    {
        float measuredGpuMs = 0.0f;
        if (shadowTimingAvailable)
        {
            measuredGpuMs += previousShadowStats.gpuTimingElapsedMs;
        }
        if (reflectionTimingAvailable)
        {
            measuredGpuMs += previousReflectionStats.gpuTimingElapsedMs;
        }

        if (hasNewShadowGpuTimingSample && std::isfinite(previousShadowStats.gpuTimingElapsedMs) &&
            previousShadowStats.gpuTimingElapsedMs >= 0.0f)
        {
            m_rayTracingLastShadowMeasuredGpuMs = previousShadowStats.gpuTimingElapsedMs;
            m_rayTracingLastShadowMeasuredGpuMsValid = true;
        }
        if (hasNewReflectionGpuTimingSample && std::isfinite(previousReflectionStats.gpuTimingElapsedMs) &&
            previousReflectionStats.gpuTimingElapsedMs >= 0.0f)
        {
            m_rayTracingLastReflectionMeasuredGpuMs = previousReflectionStats.gpuTimingElapsedMs;
            m_rayTracingLastReflectionMeasuredGpuMsValid = true;
        }
        if (std::isfinite(measuredGpuMs) && measuredGpuMs >= 0.0f)
        {
            m_rayTracingLastMeasuredGpuMs = measuredGpuMs;
            m_rayTracingLastMeasuredGpuMsValid = true;
        }

        if (hasNewShadowGpuTimingSample)
        {
            m_rayTracingGpuBudgetLastShadowEndTimestamp = previousShadowStats.gpuTimingEndTimestamp;
        }
        if (hasNewReflectionGpuTimingSample)
        {
            m_rayTracingGpuBudgetLastReflectionEndTimestamp = previousReflectionStats.gpuTimingEndTimestamp;
        }
    }

    budgetStats.gpuTimeBudget = m_rayTracingBudgetSettings.maxMeasuredGpuMs;
    budgetStats.shadowGpuTimeBudget = m_rayTracingBudgetSettings.maxShadowMeasuredGpuMs;
    budgetStats.reflectionGpuTimeBudget = m_rayTracingBudgetSettings.maxReflectionMeasuredGpuMs;
    budgetStats.measuredGpuTimeAvailable = m_rayTracingLastMeasuredGpuMsValid;
    budgetStats.measuredGpuTimeForBudgetMs = m_rayTracingLastMeasuredGpuMsValid
                                               ? m_rayTracingLastMeasuredGpuMs
                                               : 0.0f;
    budgetStats.measuredShadowGpuTimeForBudgetMs = m_rayTracingLastShadowMeasuredGpuMsValid
                                                     ? m_rayTracingLastShadowMeasuredGpuMs
                                                     : 0.0f;
    budgetStats.measuredReflectionGpuTimeForBudgetMs = m_rayTracingLastReflectionMeasuredGpuMsValid
                                                         ? m_rayTracingLastReflectionMeasuredGpuMs
                                                         : 0.0f;
    budgetStats.gpuTimingRecoveryRate = m_rayTracingBudgetSettings.gpuTimingRecoveryRate;
    budgetStats.gpuTimeBudgetAdjustmentFrameCount =
        m_rayTracingBudgetSettings.gpuTimingAdjustmentFrameCount;

    const auto updateGpuBudgetFeedback =
        [this](float budget,
               float measuredGpuMs,
               bool measuredGpuMsValid,
               bool hasNewSample,
               bool requested,
               float& qualityScale,
               uint32& overBudgetFrameCount,
               uint32& underBudgetFrameCount,
               bool& budgetExceeded,
               bool& qualityScaleAdjusted)
        {
            if (!m_rayTracingBudgetSettings.enabled || budget <= 0.0f || !requested)
            {
                qualityScale = 1.0f;
                overBudgetFrameCount = 0;
                underBudgetFrameCount = 0;
                return;
            }

            if (!measuredGpuMsValid)
                return;

            budgetExceeded = measuredGpuMs > budget;
            if (!hasNewSample)
                return;

            const float recoveryThreshold = budget * (1.0f - m_rayTracingBudgetSettings.gpuTimingHysteresis);
            const uint32 adjustmentFrameCount = m_rayTracingBudgetSettings.gpuTimingAdjustmentFrameCount;
            if (budgetExceeded && measuredGpuMs > 0.0f)
            {
                ++overBudgetFrameCount;
                underBudgetFrameCount = 0;
                if (overBudgetFrameCount >= adjustmentFrameCount)
                {
                    const float targetScale = static_cast<float>(
                        std::sqrt(static_cast<double>(budget) / static_cast<double>(measuredGpuMs)));
                    const float previousQualityScale = qualityScale;
                    qualityScale = std::clamp(std::min(qualityScale, targetScale),
                                              m_rayTracingBudgetSettings.minReflectionResolutionScale,
                                              1.0f);
                    qualityScaleAdjusted = qualityScale < previousQualityScale;
                    overBudgetFrameCount = 0;
                }
            }
            else if (measuredGpuMs < recoveryThreshold && qualityScale < 1.0f)
            {
                ++underBudgetFrameCount;
                overBudgetFrameCount = 0;
                if (underBudgetFrameCount >= adjustmentFrameCount)
                {
                    const float previousQualityScale = qualityScale;
                    qualityScale = std::min(
                        1.0f,
                        qualityScale * (1.0f + m_rayTracingBudgetSettings.gpuTimingRecoveryRate));
                    qualityScaleAdjusted = qualityScale > previousQualityScale;
                    underBudgetFrameCount = 0;
                }
            }
            else
            {
                overBudgetFrameCount = 0;
                underBudgetFrameCount = 0;
            }
        };

    updateGpuBudgetFeedback(m_rayTracingBudgetSettings.maxMeasuredGpuMs,
                            m_rayTracingLastMeasuredGpuMs,
                            m_rayTracingLastMeasuredGpuMsValid,
                            hasNewGpuTimingSample,
                            shadowRequested || reflectionRequested,
                            m_rayTracingGpuBudgetQualityScale,
                            m_rayTracingGpuBudgetOverBudgetFrameCount,
                            m_rayTracingGpuBudgetUnderBudgetFrameCount,
                            budgetStats.gpuTimeBudgetExceeded,
                            budgetStats.gpuTimeBudgetQualityScaleAdjusted);
    updateGpuBudgetFeedback(m_rayTracingBudgetSettings.maxShadowMeasuredGpuMs,
                            m_rayTracingLastShadowMeasuredGpuMs,
                            m_rayTracingLastShadowMeasuredGpuMsValid,
                            hasNewShadowGpuTimingSample,
                            shadowRequested,
                            m_rayTracingShadowGpuBudgetQualityScale,
                            m_rayTracingShadowGpuBudgetOverBudgetFrameCount,
                            m_rayTracingShadowGpuBudgetUnderBudgetFrameCount,
                            budgetStats.shadowGpuTimeBudgetExceeded,
                            budgetStats.shadowGpuTimeBudgetQualityScaleAdjusted);
    updateGpuBudgetFeedback(m_rayTracingBudgetSettings.maxReflectionMeasuredGpuMs,
                            m_rayTracingLastReflectionMeasuredGpuMs,
                            m_rayTracingLastReflectionMeasuredGpuMsValid,
                            hasNewReflectionGpuTimingSample,
                            reflectionRequested,
                            m_rayTracingReflectionGpuBudgetQualityScale,
                            m_rayTracingReflectionGpuBudgetOverBudgetFrameCount,
                            m_rayTracingReflectionGpuBudgetUnderBudgetFrameCount,
                            budgetStats.reflectionGpuTimeBudgetExceeded,
                            budgetStats.reflectionGpuTimeBudgetQualityScaleAdjusted);

    budgetStats.gpuTimeBudgetOverBudgetFrameCount = m_rayTracingGpuBudgetOverBudgetFrameCount;
    budgetStats.gpuTimeBudgetUnderBudgetFrameCount = m_rayTracingGpuBudgetUnderBudgetFrameCount;
    budgetStats.shadowGpuTimeBudgetOverBudgetFrameCount = m_rayTracingShadowGpuBudgetOverBudgetFrameCount;
    budgetStats.shadowGpuTimeBudgetUnderBudgetFrameCount = m_rayTracingShadowGpuBudgetUnderBudgetFrameCount;
    budgetStats.reflectionGpuTimeBudgetOverBudgetFrameCount = m_rayTracingReflectionGpuBudgetOverBudgetFrameCount;
    budgetStats.reflectionGpuTimeBudgetUnderBudgetFrameCount = m_rayTracingReflectionGpuBudgetUnderBudgetFrameCount;

    if (m_rayTracingBudgetSettings.enabled && m_rayTracingBudgetSettings.maxRayCount > 0 &&
        budgetStats.estimatedRayCountBeforeBudget > m_rayTracingBudgetSettings.maxRayCount)
    {
        const uint32 minReflectionSamples = std::min(m_rayTracingBudgetSettings.minReflectionSamplesPerPixel,
                                                     appliedReflectionSamples == 0 ? 1u : appliedReflectionSamples);
        const uint32 minShadowSamples = std::min(m_rayTracingBudgetSettings.minShadowSamplesPerPixel,
                                                 appliedShadowSamples == 0 ? 1u : appliedShadowSamples);

        if (reflectionRequested && appliedReflectionSamples > minReflectionSamples)
        {
            appliedReflectionSamples = minReflectionSamples;
            budgetStats.budgetApplied = true;
        }
        if (shadowRequested && appliedShadowSamples > minShadowSamples)
        {
            appliedShadowSamples = minShadowSamples;
            budgetStats.budgetApplied = true;
        }

        uint64 estimatedRays = estimateTotalRays(appliedShadowSamples,
                                                 appliedReflectionScale,
                                                 appliedReflectionSamples);
        if (reflectionRequested && estimatedRays > m_rayTracingBudgetSettings.maxRayCount &&
            appliedReflectionScale > m_rayTracingBudgetSettings.minReflectionResolutionScale)
        {
            const uint64 shadowRays = shadowRequested ? estimateShadowRays(appliedShadowSamples) : 0u;
            const uint64 remainingReflectionBudget =
                m_rayTracingBudgetSettings.maxRayCount > shadowRays
                    ? m_rayTracingBudgetSettings.maxRayCount - shadowRays
                    : 0u;
            float budgetScale = m_rayTracingBudgetSettings.minReflectionResolutionScale;
            if (remainingReflectionBudget > 0 && appliedReflectionSamples > 0 &&
                width > 0 && height > 0)
            {
                const double fullResolutionPixels = static_cast<double>(width) *
                                                    static_cast<double>(height);
                const double affordablePixels =
                    static_cast<double>(remainingReflectionBudget) /
                    static_cast<double>(appliedReflectionSamples);
                budgetScale = static_cast<float>(std::sqrt(std::max(0.0, affordablePixels / fullResolutionPixels)));
            }
            const float previousReflectionScale = appliedReflectionScale;
            appliedReflectionScale = std::clamp(budgetScale,
                                                m_rayTracingBudgetSettings.minReflectionResolutionScale,
                                                appliedReflectionScale);
            appliedReflectionScale = ReduceReflectionResolutionScaleToFitRayBudget(
                width,
                height,
                appliedReflectionScale,
                m_rayTracingBudgetSettings.minReflectionResolutionScale,
                appliedReflectionSamples,
                remainingReflectionBudget);
            budgetStats.budgetApplied = budgetStats.budgetApplied ||
                                        appliedReflectionScale < previousReflectionScale;
            estimatedRays = estimateTotalRays(appliedShadowSamples,
                                              appliedReflectionScale,
                                              appliedReflectionSamples);
        }

        budgetStats.rayBudgetExceeded = estimatedRays > m_rayTracingBudgetSettings.maxRayCount;
    }

    if (m_rayTracingBudgetSettings.enabled && m_rayTracingBudgetSettings.maxDenoiseTapCount > 0 &&
        budgetStats.estimatedDenoiseTapCountBeforeBudget > m_rayTracingBudgetSettings.maxDenoiseTapCount)
    {
        const uint32 minDenoiseRadius = std::min(m_rayTracingBudgetSettings.minReflectionDenoiseRadius,
                                                 appliedDenoiseRadius);
        while (appliedDenoiseRadius > minDenoiseRadius)
        {
            const uint64 estimatedTapCount =
                EstimateReflectionDenoiseTapCount(width,
                                                  height,
                                                  appliedReflectionScale,
                                                  appliedDenoiseRadius);
            if (estimatedTapCount <= m_rayTracingBudgetSettings.maxDenoiseTapCount)
                break;

            --appliedDenoiseRadius;
            budgetStats.budgetApplied = true;
        }
    }

    const bool gpuTimeBudgetingEnabled =
        m_rayTracingBudgetSettings.enabled &&
        (m_rayTracingBudgetSettings.maxMeasuredGpuMs > 0.0f ||
         m_rayTracingBudgetSettings.maxShadowMeasuredGpuMs > 0.0f ||
         m_rayTracingBudgetSettings.maxReflectionMeasuredGpuMs > 0.0f);
    const float shadowGpuQualityScale =
        std::min(m_rayTracingGpuBudgetQualityScale, m_rayTracingShadowGpuBudgetQualityScale);
    const float reflectionGpuQualityScale =
        std::min(m_rayTracingGpuBudgetQualityScale, m_rayTracingReflectionGpuBudgetQualityScale);
    if (gpuTimeBudgetingEnabled && shadowRequested && shadowGpuQualityScale < 0.999f)
    {
        appliedShadowSamples = ApplyRayTracingGpuBudgetScale(
            appliedShadowSamples,
            std::min(m_rayTracingBudgetSettings.minShadowSamplesPerPixel,
                     appliedShadowSamples == 0 ? 1u : appliedShadowSamples),
            shadowGpuQualityScale);
        budgetStats.shadowGpuTimeBudgetApplied = true;
    }
    if (gpuTimeBudgetingEnabled && reflectionRequested && reflectionGpuQualityScale < 0.999f)
    {
        appliedReflectionScale = std::max(m_rayTracingBudgetSettings.minReflectionResolutionScale,
                                          appliedReflectionScale * reflectionGpuQualityScale);
        appliedReflectionSamples = ApplyRayTracingGpuBudgetScale(
            appliedReflectionSamples,
            std::min(m_rayTracingBudgetSettings.minReflectionSamplesPerPixel,
                     appliedReflectionSamples == 0 ? 1u : appliedReflectionSamples),
            reflectionGpuQualityScale);
        budgetStats.reflectionGpuTimeBudgetApplied = true;
    }
    if (gpuTimeBudgetingEnabled && denoiseRequested && reflectionGpuQualityScale < 0.999f)
    {
        appliedDenoiseRadius = ApplyRayTracingGpuBudgetScale(
            appliedDenoiseRadius,
            std::min(m_rayTracingBudgetSettings.minReflectionDenoiseRadius, appliedDenoiseRadius),
            reflectionGpuQualityScale);
        budgetStats.reflectionGpuTimeBudgetApplied = true;
    }
    budgetStats.gpuTimeBudgetApplied =
        budgetStats.shadowGpuTimeBudgetApplied || budgetStats.reflectionGpuTimeBudgetApplied;
    if (budgetStats.gpuTimeBudgetApplied)
    {
        budgetStats.budgetApplied = true;
    }
    budgetStats.gpuTimeBudgetQualityScale = m_rayTracingGpuBudgetQualityScale;
    budgetStats.shadowGpuTimeBudgetQualityScale = m_rayTracingShadowGpuBudgetQualityScale;
    budgetStats.reflectionGpuTimeBudgetQualityScale = m_rayTracingReflectionGpuBudgetQualityScale;

    if (shadowRequested)
    {
        shadowConfig.rayTracedSamplesPerPixel = appliedShadowSamples;
    }
    if (reflectionRequested)
    {
        reflectionConfig.samplesPerPixel = appliedReflectionSamples;
        reflectionConfig.resolutionScale = appliedReflectionScale;
    }
    if (denoiseRequested)
    {
        denoiseConfig.radius = appliedDenoiseRadius;
    }

    budgetStats.shadowSamplesPerPixel = appliedShadowSamples;
    budgetStats.reflectionSamplesPerPixel = appliedReflectionSamples;
    budgetStats.reflectionResolutionScale = appliedReflectionScale;
    budgetStats.reflectionDenoiseRadius = appliedDenoiseRadius;
    budgetStats.reflectionDenoiseKernelTapCount = EstimateReflectionDenoiseKernelTapCount(appliedDenoiseRadius);
    budgetStats.reflectionWidth = reflectionRequested
                                      ? ResolveRayTracingBudgetReflectionDimension(width,
                                                                                   appliedReflectionScale)
                                      : 0u;
    budgetStats.reflectionHeight = reflectionRequested
                                       ? ResolveRayTracingBudgetReflectionDimension(height,
                                                                                    appliedReflectionScale)
                                       : 0u;
    budgetStats.estimatedShadowRayCount = shadowRequested ? estimateShadowRays(appliedShadowSamples) : 0u;
    budgetStats.estimatedReflectionRayCount = reflectionRequested
                                                  ? estimateReflectionRays(appliedReflectionScale,
                                                                           appliedReflectionSamples)
                                                  : 0u;
    budgetStats.estimatedTotalRayCount = budgetStats.estimatedShadowRayCount +
                                         budgetStats.estimatedReflectionRayCount;
    budgetStats.estimatedReflectionDenoiseTapCount =
        denoiseRequested
            ? EstimateReflectionDenoiseTapCount(width,
                                                height,
                                                appliedReflectionScale,
                                                appliedDenoiseRadius)
            : 0u;
    if (m_rayTracingBudgetSettings.enabled && m_rayTracingBudgetSettings.maxRayCount > 0)
    {
        budgetStats.rayBudgetExceeded =
            budgetStats.estimatedTotalRayCount > m_rayTracingBudgetSettings.maxRayCount;
    }
    if (m_rayTracingBudgetSettings.enabled && m_rayTracingBudgetSettings.maxMeasuredGpuMs > 0.0f &&
        m_rayTracingLastMeasuredGpuMsValid)
    {
        budgetStats.gpuTimeBudgetExceeded =
            m_rayTracingLastMeasuredGpuMs > m_rayTracingBudgetSettings.maxMeasuredGpuMs;
    }
    if (m_rayTracingBudgetSettings.enabled && m_rayTracingBudgetSettings.maxShadowMeasuredGpuMs > 0.0f &&
        m_rayTracingLastShadowMeasuredGpuMsValid)
    {
        budgetStats.shadowGpuTimeBudgetExceeded =
            m_rayTracingLastShadowMeasuredGpuMs > m_rayTracingBudgetSettings.maxShadowMeasuredGpuMs;
    }
    if (m_rayTracingBudgetSettings.enabled && m_rayTracingBudgetSettings.maxReflectionMeasuredGpuMs > 0.0f &&
        m_rayTracingLastReflectionMeasuredGpuMsValid)
    {
        budgetStats.reflectionGpuTimeBudgetExceeded =
            m_rayTracingLastReflectionMeasuredGpuMs > m_rayTracingBudgetSettings.maxReflectionMeasuredGpuMs;
    }
    if (m_rayTracingBudgetSettings.enabled && m_rayTracingBudgetSettings.maxDenoiseTapCount > 0)
    {
        budgetStats.denoiseTapBudgetExceeded =
            budgetStats.estimatedReflectionDenoiseTapCount > m_rayTracingBudgetSettings.maxDenoiseTapCount;
    }
    if (m_rayTracingBudgetSettings.enabled && m_rayTracingBudgetSettings.maxTrackedResourceBytes > 0)
    {
        budgetStats.resourceBudgetExceeded = m_rayTracingSceneStats.resourceBudgetExceeded;
    }

    m_rayTracingFrameBudgetStats = budgetStats;
}
} // namespace RVX
