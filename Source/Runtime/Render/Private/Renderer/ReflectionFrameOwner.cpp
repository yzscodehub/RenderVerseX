#include "Renderer/ReflectionFrameOwner.h"

#include "Render/PipelineCache.h"
#include "Render/Renderer/RenderScene.h"
#include "Render/Renderer/RenderSceneDatabase.h"
#include "Render/Renderer/ViewData.h"

#include <algorithm>
#include <utility>

namespace RVX
{
namespace
{
    [[nodiscard]] uint64 MixGPUCullingQualificationIdentity(
        uint64 seed, uint64 value) noexcept
    {
        value += 0x9E3779B97F4A7C15ull;
        value = (value ^ (value >> 30u)) * 0xBF58476D1CE4E5B9ull;
        value = (value ^ (value >> 27u)) * 0x94D049BB133111EBull;
        value ^= value >> 31u;
        seed ^= value + 0x9E3779B97F4A7C15ull + (seed << 6u) +
            (seed >> 2u);
        return seed;
    }

} // namespace

    /**
     * @brief Freeze the exact four-pipeline SSR family used by both
     * reflection planning and graph recording.
     */
    [[nodiscard]] SSRPipelineIdentityResolution
    ResolveSSRPipelineIdentity(const PipelineCache* pipelineCache) noexcept
    {
        if (pipelineCache == nullptr)
        {
            return {};
        }

        const PipelineCacheStats& stats = pipelineCache->GetStats();
        const bool ready = stats.ssrHiZBasePipelineHash != 0 &&
            stats.ssrHiZReducePipelineHash != 0 &&
            stats.ssrTracePipelineHash != 0 &&
            stats.ssrResolvePipelineHash != 0 &&
            pipelineCache->GetSSRHiZBasePipeline() != nullptr &&
            pipelineCache->GetSSRHiZReducePipeline() != nullptr &&
            pipelineCache->GetSSRTracePipeline() != nullptr &&
            pipelineCache->GetSSRResolvePipeline() != nullptr;
        if (!ready)
        {
            return {};
        }

        const uint64 identity = ComputeSSRPipelineIdentity(
            stats.ssrHiZBasePipelineHash,
            stats.ssrHiZReducePipelineHash,
            stats.ssrTracePipelineHash,
            stats.ssrResolvePipelineHash);
        return {identity, identity != 0};
    }


void ReflectionFrameOwner::CaptureProbeSnapshots(const RenderSceneDatabase& scene)
{
    m_reflectionProbeSnapshots.clear();
    m_reflectionProbeSnapshots.reserve(scene.GetProbes().size());
    for (const auto& [probeId, probe] : scene.GetProbes())
    {
        static_cast<void>(probeId);
        m_reflectionProbeSnapshots.push_back(probe);
    }
    std::sort(
        m_reflectionProbeSnapshots.begin(),
        m_reflectionProbeSnapshots.end(),
        [](const RenderProbeSnapshot& left,
           const RenderProbeSnapshot& right)
        {
            return left.probeId < right.probeId;
        });
    uint64 probeStateHash = 0xCBF29CE484222325ULL;
    probeStateHash = MixGPUCullingQualificationIdentity(
        probeStateHash, scene.GetRevision());
    probeStateHash = MixGPUCullingQualificationIdentity(
        probeStateHash, m_reflectionProbeSnapshots.size());
    for (const RenderProbeSnapshot& probe : m_reflectionProbeSnapshots)
    {
        probeStateHash = MixGPUCullingQualificationIdentity(
            probeStateHash, probe.probeId);
        probeStateHash = MixGPUCullingQualificationIdentity(
            probeStateHash,
            (static_cast<uint64>(probe.texture.slot) << 32U) |
                probe.texture.generation);
    }
    m_reflectionProbeStateHash = probeStateHash == 0
        ? 1 : probeStateHash;
}

bool ReflectionFrameOwner::Prepare(
    const ReflectionFrameInput& input, std::string& outDiagnostic)
{
    outDiagnostic.clear();
    m_reflectionFramePlan.reset();
    if (!input.lightingPlan || !input.lightingPlan->IsValid())
    {
        outDiagnostic =
            "Reflection planning requires the current sealed LightingFramePlan";
        return false;
    }

    const RenderFrameHeaderV5& header = input.scene.GetAcceptedHeader();
    const RenderViewSnapshot& view = input.scene.GetView();
    const RenderFrameSettings& settings = input.scene.GetSettings();
    const RenderFrameIdentity frameIdentity{
        header.sequence,
        header.requiredSceneRevision,
        header.surfaceGeneration,
        header.configurationRevision};
    const RenderOutputExtent extent{
        input.view.viewportWidth, input.view.viewportHeight};

    ReflectionFramePlanRequest request;
    request.frameIdentity = frameIdentity;
    request.viewIdentity = view.identity;
    request.sceneProbeStateHash = m_reflectionProbeStateHash;
    request.viewPosition = view.cameraPosition;
    // Probe admission must use the sealed non-jittered camera frustum, not
    // ReflectionFramePlanRequest's identity default.
    request.viewProjection = view.viewProjectionMatrix;
    request.viewCullingMask = input.view.cullingMask;
    request.probeCandidates = m_reflectionProbeSnapshots;

    const std::optional<SSRConfig> resolvedSSRQualityPolicy =
        ResolveSSRQualityPolicy(settings.pipelineRequest.quality);
    if (!resolvedSSRQualityPolicy.has_value())
    {
        outDiagnostic =
            "Reflection planning rejected an undeclared SSR quality tier";
        return false;
    }
    const SSRConfig& ssrConfig = *resolvedSSRQualityPolicy;
    const uint64 ssrConfigurationIdentity =
        ComputeSSRConfigurationIdentity(ssrConfig);
    const SSRPipelineIdentityResolution ssrPipeline =
        ResolveSSRPipelineIdentity(input.pipelines);

    request.ssr.requested = settings.postProcess.enabled &&
        settings.postProcess.enableSSR;
    if (request.ssr.requested)
    {
        request.ssr.configurationIdentityHash = ssrConfigurationIdentity;
        request.ssr.inputsReady = ssrPipeline.ready && extent.IsValid();
        if (request.ssr.inputsReady)
        {
            request.ssr.pipelineIdentityHash = ssrPipeline.identity;
            request.ssr.depthPyramidIdentityHash =
                ComputeSSRDepthPyramidIdentity(
                    frameIdentity, view.identity, extent,
                    ssrConfigurationIdentity, ssrPipeline.identity);
        }
    }

    request.ibl.lightingPlanIdentityHash =
        input.lightingPlan->GetIdentityHash();
    const LightingIBLRequest& lightingIBL =
        input.lightingPlan->GetIBLRequest();
    if (lightingIBL.requested && lightingIBL.inputsReady)
    {
        request.ibl.source = ReflectionIBLSource::Texture;
        request.ibl.resourceRevision = lightingIBL.resourceRevision;
        request.ibl.prefilteredMipLevels =
            lightingIBL.prefilteredMipLevels;
    }
    else
    {
        request.ibl.source = ReflectionIBLSource::Analytic;
        uint64 analyticIdentity = 0xCBF29CE484222325ULL;
        analyticIdentity = MixGPUCullingQualificationIdentity(
            analyticIdentity, request.ibl.lightingPlanIdentityHash);
        analyticIdentity = MixGPUCullingQualificationIdentity(
            analyticIdentity, settings.pipelineRequest.quality ==
                RenderQualityTier::Low ? 1U : 2U);
        request.ibl.analyticFallbackIdentityHash = analyticIdentity == 0
            ? 1 : analyticIdentity;
    }

    uint64 fallbackIdentity = 0xCBF29CE484222325ULL;
    fallbackIdentity = MixGPUCullingQualificationIdentity(
        fallbackIdentity, header.configurationRevision);
    fallbackIdentity = MixGPUCullingQualificationIdentity(
        fallbackIdentity, ssrConfigurationIdentity);
    request.fallback.configurationIdentityHash = fallbackIdentity == 0
        ? 1 : fallbackIdentity;
    uint64 reflectionRevision = MixGPUCullingQualificationIdentity(
        request.fallback.configurationIdentityHash,
        m_reflectionProbeStateHash);
    request.reflectionConfigurationRevision = reflectionRevision == 0
        ? 1 : reflectionRevision;

    ReflectionFramePlanBuilder builder;
    ReflectionFramePlanBuildResult result = builder.Build(request);
    if (!result.Succeeded() || !result.plan.IsValid())
    {
        outDiagnostic = result.diagnostic.empty()
            ? GetReflectionFramePlanCodeName(result.code)
            : std::move(result.diagnostic);
        return false;
    }
    m_reflectionFramePlan =
        std::make_shared<const ReflectionFramePlan>(std::move(result.plan));
    return true;
}
} // namespace RVX
