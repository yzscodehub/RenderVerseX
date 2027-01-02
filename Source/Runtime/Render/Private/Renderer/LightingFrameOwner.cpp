#include "Renderer/LightingFrameOwner.h"

#include "Lighting/DirectionalShadowRange.h"
#include "Render/Lighting/ClusteredLighting.h"
#include "Render/Lighting/LightManager.h"
#include "Render/Passes/ParticleFeaturePass.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Passes/ShadowPass.h"
#include "Render/PipelineCache.h"
#include "Render/Renderer/RenderScene.h"
#include "Render/Renderer/SceneRendererTypes.h"
#include "Render/Renderer/ViewData.h"
#include "RenderContracts/TemporalJitter.h"
#include "Resources/RenderResourceRegistry.h"

#include <algorithm>
#include <limits>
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

    [[nodiscard]] LocalShadowAtlasConfig ResolveLocalShadowAtlasConfig(
        RenderQualityTier quality) noexcept
    {
        LocalShadowAtlasConfig config;
        config.overflowPolicy =
            LocalShadowOverflowPolicy::StableUnshadowedFallback;
        switch (quality)
        {
            case RenderQualityTier::Low:
                config.pageResolution = 512;
                config.pageCapacity = 8;
                config.pointLightCapacity = 1;
                config.spotLightCapacity = 2;
                break;
            case RenderQualityTier::Medium:
                config.pageResolution = 1024;
                config.pageCapacity = 16;
                config.pointLightCapacity = 2;
                config.spotLightCapacity = 4;
                break;
            case RenderQualityTier::High:
            case RenderQualityTier::Ultra:
                config.pageResolution = 1024;
                config.pageCapacity = 32;
                config.pointLightCapacity = 4;
                config.spotLightCapacity = 8;
                break;
            case RenderQualityTier::Count:
            default:
                break;
        }
        return config;
    }

    [[nodiscard]] uint64 HashLocalShadowAtlasConfig(
        const LocalShadowAtlasConfig& config) noexcept
    {
        uint64 hash = 0xCBF29CE484222325ull;
        hash = MixGPUCullingQualificationIdentity(hash, config.pageResolution);
        hash = MixGPUCullingQualificationIdentity(hash, config.pageCapacity);
        hash = MixGPUCullingQualificationIdentity(
            hash, config.pointLightCapacity);
        hash = MixGPUCullingQualificationIdentity(
            hash, config.spotLightCapacity);
        return MixGPUCullingQualificationIdentity(
            hash, static_cast<uint64>(config.overflowPolicy));
    }

} // namespace

bool LightingFrameOwner::PrepareLighting(
    const LightingFrameInput& input, std::string& outDiagnostic)
{
    outDiagnostic.clear();
    ClearLightingPlan();

    const RenderFrameHeaderV5& header = input.scene.GetAcceptedHeader();
    const RenderViewSnapshot& view = input.scene.GetView();
    const RenderFrameSettings& settings = input.scene.GetSettings();

    LightingFramePlanRequest request;
    request.frameIdentity = RenderFrameIdentity{
        header.sequence,
        header.requiredSceneRevision,
        header.surfaceGeneration,
        header.configurationRevision};
    request.viewIdentity = view.identity;
    request.lightingConfigurationRevision = header.configurationRevision;
    request.quality = settings.pipelineRequest.quality;
    request.qualityRevision = ComputeRenderPipelineProfileHash(
        settings.pipelineRequest.recipe,
        settings.pipelineRequest.quality);
    request.pointLightCapacity = LightManager::MaxPointLights;
    request.spotLightCapacity = LightManager::MaxSpotLights;
    // No quality tier silently drops authored lights. A future recipe may opt
    // into a declared stable truncation fallback, but required rendering and
    // qualification remain fail-closed until that policy is machine-visible.
    request.allowLocalLightTruncation = false;

    request.lightCandidates.reserve(input.scene.GetLightCount());
    for (const RenderLight& light : input.scene.GetLights())
    {
        // Replaying the dark control must preserve the same point selection,
        // IDs and lamp segments. Keep the normal lighting policy unchanged.
        const bool darkControl = settings.rayTracing.pointBounceProbe &&
            light.type == RenderLight::Type::Point && light.intensity == 0.0f;
        if ((!(light.intensity > 0.0f) && !darkControl) ||
            !IsRenderLayerVisible(light.layerMask, input.view.cullingMask))
        {
            continue;
        }

        LightingLightCandidate candidate;
        candidate.lightId = light.lightId;
        switch (light.type)
        {
            case RenderLight::Type::Directional:
                candidate.type = RenderLightType::Directional;
                break;
            case RenderLight::Type::Point:
                candidate.type = RenderLightType::Point;
                break;
            case RenderLight::Type::Spot:
                candidate.type = RenderLightType::Spot;
                break;
            default:
                outDiagnostic = "RenderScene contains an undeclared light type";
                return false;
        }
        // Equal authoring priority is intentional for the first contract:
        // stable lightId is the deterministic tie-breaker and scene order is
        // never used as hidden policy.
        candidate.priority = 0;
        candidate.position = light.position;
        candidate.direction = light.direction;
        candidate.color = light.color;
        if (light.colorTemperatureKelvin.has_value())
        {
            candidate.color *= EvaluateBlackbodyColorTemperature(
                *light.colorTemperatureKelvin);
        }
        candidate.normalizedIntensity = light.intensity;
        candidate.range = light.range;
        candidate.innerConeRadians = light.innerConeAngle;
        candidate.outerConeRadians = light.outerConeAngle;
        candidate.layerMask = light.layerMask;
        candidate.castsShadows = light.castsShadow;
        request.lightCandidates.push_back(std::move(candidate));
    }

    // Particle systems contribute at most one value-owned, unshadowed point
    // light each. This happens before LightingFramePlan is sealed so every
    // raster path consumes the same admitted set; particle draw submission
    // never reaches back into LightManager.
    std::vector<ParticleRenderLightHint> particleLightHints;
    if (input.particles != nullptr)
    {
        std::string particleLightDiagnostic;
        if (!input.particles->CollectLightingHints(
                particleLightHints, particleLightDiagnostic))
        {
            input.particles->SetLightingHintAdmissionStats(0u, 0u, 0u);
            outDiagnostic = particleLightDiagnostic.empty()
                ? "Particle light hint validation failed"
                : std::move(particleLightDiagnostic);
            return false;
        }
        if (particleLightHints.size() > std::numeric_limits<uint32>::max())
        {
            input.particles->SetLightingHintAdmissionStats(0u, 0u, 0u);
            outDiagnostic = "Particle light hint count exceeds uint32 diagnostics";
            return false;
        }
        request.lightCandidates.reserve(request.lightCandidates.size() +
                                        particleLightHints.size());
        for (const ParticleRenderLightHint& hint : particleLightHints)
        {
            LightingLightCandidate candidate;
            candidate.lightId = hint.stableLightId;
            candidate.type = RenderLightType::Point;
            candidate.priority = 0u;
            candidate.position = hint.position;
            candidate.color = hint.color;
            candidate.normalizedIntensity = hint.intensityCandela;
            candidate.range = hint.rangeMeters;
            candidate.layerMask = input.view.cullingMask;
            candidate.castsShadows = false;
            request.lightCandidates.push_back(std::move(candidate));
        }
    }

    // The candidate order and capacity selection are data, not insertion
    // order. In particular this gives particle hints stable admission when a
    // declared local-light truncation policy is enabled in a future recipe.
    std::sort(request.lightCandidates.begin(), request.lightCandidates.end(),
              [](const LightingLightCandidate& left,
                 const LightingLightCandidate& right)
              {
                  return left.lightId < right.lightId;
              });
    for (size_t index = 1; index < request.lightCandidates.size(); ++index)
    {
        if (request.lightCandidates[index - 1].lightId ==
            request.lightCandidates[index].lightId)
        {
            if (input.particles != nullptr)
            {
                const uint32 requested = static_cast<uint32>(
                    particleLightHints.size());
                input.particles->SetLightingHintAdmissionStats(
                    requested, 0u, requested);
            }
            outDiagnostic =
                "Lighting frame plan rejects duplicate authored or particle stable light identities";
            return false;
        }
    }

    // The frame's accepted scene revision is the authoritative incremental
    // lighting-state revision. Candidate values are additionally mixed into
    // the plan identity by LightingFramePlanBuilder.
    uint64 sceneLightStateHash = 0xCBF29CE484222325ull;
    sceneLightStateHash = MixGPUCullingQualificationIdentity(
        sceneLightStateHash, header.requiredSceneRevision);
    sceneLightStateHash = MixGPUCullingQualificationIdentity(
        sceneLightStateHash, request.lightCandidates.size());
    request.sceneLightStateHash = sceneLightStateHash == 0
        ? 1 : sceneLightStateHash;

    const auto primaryDirectional = std::min_element(
        request.lightCandidates.begin(),
        request.lightCandidates.end(),
        [](const LightingLightCandidate& left,
           const LightingLightCandidate& right)
        {
            if (left.type != RenderLightType::Directional)
            {
                return false;
            }
            if (right.type != RenderLightType::Directional)
            {
                return true;
            }
            return left.priority != right.priority
                ? left.priority > right.priority
                : left.lightId < right.lightId;
        });
    const bool primaryDirectionalSelected =
        primaryDirectional != request.lightCandidates.end() &&
        primaryDirectional->type == RenderLightType::Directional;
    request.csm.requested = settings.shadows.enabled &&
        primaryDirectionalSelected && primaryDirectional->castsShadows;
    if (request.csm.requested)
    {
        request.csm.inputsReady =
            !IsDirectionalShadowRangeEmpty(view.nearPlane, input.shadowConfig.maxDistance) &&
            input.shadowConfig.shadowMapSize != 0 &&
            input.shadowConfig.numCascades != 0 &&
            input.shadowConfig.numCascades <=
                RVX_MAX_DIRECTIONAL_SHADOW_CASCADES;
        request.csm.cascadeCount = input.shadowConfig.numCascades;
        request.csm.configurationRevision = header.configurationRevision;
    }

    const RenderEnvironmentSnapshot& environment =
        input.scene.GetEnvironment();
    const bool completeEnvironmentHandles =
        environment.irradianceTexture.IsValid() &&
        environment.prefilteredTexture.IsValid() &&
        environment.brdfLutTexture.IsValid();
    const RenderTextureResourceData* irradiance = nullptr;
    const RenderTextureResourceData* prefiltered = nullptr;
    const RenderTextureResourceData* brdfLUT = nullptr;
    if (completeEnvironmentHandles && input.resources)
    {
        irradiance = input.resources->ResolveTexture(
            environment.irradianceTexture);
        prefiltered = input.resources->ResolveTexture(
            environment.prefilteredTexture);
        brdfLUT = input.resources->ResolveTexture(
            environment.brdfLutTexture);
    }
    const bool localRequested = settings.enableLocalIrradiance && input.environmentIBLRequested;
    const auto* localIrradiance = localRequested && input.resources
        ? input.resources->ResolveTexture(environment.localIrradianceTexture) : nullptr;
    const bool completeEnvironmentResources = irradiance && irradiance->texture &&
        prefiltered && prefiltered->texture && brdfLUT && brdfLUT->texture &&
        (!localRequested || (localIrradiance && localIrradiance->texture));
    request.ibl.requested = input.environmentIBLRequested;
    if (request.ibl.requested)
    {
        request.ibl.inputsReady = completeEnvironmentResources;
        request.ibl.normalizedIntensity = environment.intensity;
        if (request.ibl.inputsReady)
        {
            uint64 resourceRevision = 0xCBF29CE484222325ull;
            const auto mixHandle = [&resourceRevision](RenderResourceHandle handle)
            {
                resourceRevision = MixGPUCullingQualificationIdentity(
                    resourceRevision,
                    (static_cast<uint64>(handle.slot) << 32U) |
                        handle.generation);
            };
            mixHandle(environment.irradianceTexture);
            mixHandle(environment.prefilteredTexture);
            mixHandle(environment.brdfLutTexture);
            if (localRequested)
            {
                mixHandle(environment.localIrradianceTexture);
                resourceRevision = MixGPUCullingQualificationIdentity(resourceRevision,
                    input.resources->GetContentRevision(environment.localIrradianceTexture));
            }
            request.ibl.resourceRevision = resourceRevision == 0
                ? 1 : resourceRevision;
            request.ibl.prefilteredMipLevels =
                std::max(1U, prefiltered->texture->GetMipLevels());
        }
    }

    LightingFramePlanBuilder builder;
    LightingFramePlanBuildResult result = builder.Build(request);
    if (!result.Succeeded() || !result.plan.IsValid())
    {
        if (input.particles != nullptr)
        {
            const uint32 requested = static_cast<uint32>(particleLightHints.size());
            // A failed plan publishes no local-light set, so none of the
            // packet hints may be reported as admitted.
            input.particles->SetLightingHintAdmissionStats(
                requested, 0u, requested);
        }
        outDiagnostic = result.diagnostic.empty()
            ? GetLightingFramePlanCodeName(result.code)
            : std::move(result.diagnostic);
        return false;
    }

    if (input.particles != nullptr)
    {
        uint32 admitted = 0u;
        const std::vector<LightingLightCandidate>& localLights =
            result.plan.GetLocalLights();
        for (const ParticleRenderLightHint& hint : particleLightHints)
        {
            const bool wasAdmitted = std::any_of(
                localLights.begin(), localLights.end(),
                [&hint](const LightingLightCandidate& candidate)
                {
                    return candidate.lightId == hint.stableLightId;
                });
            admitted += wasAdmitted ? 1u : 0u;
        }
        const uint32 requested = static_cast<uint32>(particleLightHints.size());
        input.particles->SetLightingHintAdmissionStats(
            requested, admitted, requested - admitted);
    }

    m_lightingFramePlan =
        std::make_shared<const LightingFramePlan>(std::move(result.plan));
    return true;
}

bool LightingFrameOwner::PrepareLocalShadows(std::string& outDiagnostic, bool fullCapacity)
{
    outDiagnostic.clear();
    ClearLocalShadowPlan();
    ClearLocalShadowAtlasPlan();
    if (!m_lightingFramePlan || !m_lightingFramePlan->IsValid())
    {
        outDiagnostic =
            "Local-shadow planning requires the current sealed LightingFramePlan";
        return false;
    }

    const LocalShadowAtlasConfig atlasConfig =
        ResolveLocalShadowAtlasConfig(m_lightingFramePlan->GetQuality());
    if (atlasConfig.pageResolution == 0 || atlasConfig.pageCapacity == 0 ||
        atlasConfig.pointLightCapacity == 0 ||
        atlasConfig.spotLightCapacity == 0)
    {
        outDiagnostic = "The selected quality tier has no local-shadow atlas contract";
        return false;
    }

    uint64 configurationHash = HashLocalShadowAtlasConfig(atlasConfig);
    if (fullCapacity)
        configurationHash = MixGPUCullingQualificationIdentity(configurationHash, 1u);
    if (m_localShadowAtlasConfigurationHash != 0 &&
        m_localShadowAtlasConfigurationHash != configurationHash)
    {
        ++m_localShadowAtlasGeneration;
        if (m_localShadowAtlasGeneration == 0)
        {
            m_localShadowAtlasGeneration = 1;
        }
    }
    m_localShadowAtlasConfigurationHash = configurationHash;

    LocalShadowFramePlanRequest frameRequest;
    frameRequest.atlas = atlasConfig;
    frameRequest.atlasGeneration = m_localShadowAtlasGeneration;
    frameRequest.expectedLightingPlanIdentity =
        m_lightingFramePlan->GetIdentityHash();
    LocalShadowFramePlanBuilder frameBuilder;
    LocalShadowFramePlanBuildResult frameResult =
        frameBuilder.Build(*m_lightingFramePlan, frameRequest);
    if (!frameResult.Succeeded() || !frameResult.plan.IsValid())
    {
        outDiagnostic = frameResult.diagnostic.empty()
            ? GetLocalShadowFramePlanCodeName(frameResult.code)
            : std::move(frameResult.diagnostic);
        return false;
    }

    auto framePlan = std::make_shared<const LocalShadowFramePlan>(
        std::move(frameResult.plan));
    LocalShadowAtlasPlanRequest atlasRequest;
    atlasRequest.fullCapacity = fullCapacity;
    atlasRequest.atlasGeneration = m_localShadowAtlasGeneration;
    atlasRequest.expectedLocalShadowPlanIdentity = framePlan->GetIdentityHash();
    LocalShadowAtlasPlanBuilder atlasBuilder;
    LocalShadowAtlasPlanBuildResult atlasResult = atlasBuilder.Build(
        *m_lightingFramePlan, *framePlan, atlasRequest);
    if (!atlasResult.Succeeded() || !atlasResult.plan.IsValid())
    {
        outDiagnostic = atlasResult.diagnostic.empty()
            ? GetLocalShadowAtlasPlanCodeName(atlasResult.code)
            : std::move(atlasResult.diagnostic);
        return false;
    }

    m_localShadowFramePlan = std::move(framePlan);
    m_localShadowAtlasPlan = std::make_shared<const LocalShadowAtlasPlan>(
        std::move(atlasResult.plan));
    return true;
}

void LightingFrameOwner::UploadLighting(
    const LightingFrameRuntime& runtime, const ViewData& view,
    SceneLocalLightingStats& local, SceneClusteredLightingStats& clustered,
    std::string& outDiagnostic)
{
    m_uploadedPlanIdentity = 0;
    m_clusterUploadIdentity = 0;
    LightManager* const lights = runtime.lights;
    ClusteredLighting* const clusters = runtime.clusters;
    if (GetLightingPlan() && GetLocalShadowPlan() && GetLocalShadowAtlasPlan())
    {
        outDiagnostic.clear();
    }
    if (lights)
    {
        if (!GetLightingPlan() || !GetLocalShadowPlan() || !GetLocalShadowAtlasPlan())
        {
            if (outDiagnostic.empty())
            {
                outDiagnostic = "LightManager requires matching lighting and local-shadow plans";
            }
            ClearLightingPlan();
        }
        else if (!lights->CollectLights(*GetLightingPlan()))
        {
            outDiagnostic = "LightManager rejected the lighting plan, collection code " +
                std::to_string(static_cast<uint32>(lights->GetLightingPlanCollectionCode()));
            ClearLightingPlan();
        }
        else if (!lights->ApplyLocalShadowPlan(
                     *GetLocalShadowPlan(), *GetLocalShadowAtlasPlan()))
        {
            outDiagnostic =
                std::string("LightManager rejected the immutable local-shadow plan: ") +
                GetLocalShadowBindingCodeName(
                    lights->GetLocalShadowBindingCode());
            ClearLightingPlan();
        }
        else
        {
            const LightingGpuUploadResult uploadResult =
                lights->UpdateGPUBuffers();
            if (!uploadResult.Succeeded())
            {
                outDiagnostic =
                    std::string("LightManager GPU light upload failed: ") +
                    GetLightingGpuUploadCodeName(uploadResult.code);
                // An upload failure must not reach clustering, frozen graph
                // resources, or feature composition.  The next frame starts
                // from a fresh immutable plan and overwrites every buffer.
                ClearLightingPlan();
            }
        }
        local.frameCount++;
        local.pointLightRequestedCount =
            lights->GetPointLightRequestedCount();
        local.pointLightAdmittedCount =
            lights->GetPointLightAdmittedCount();
        local.pointLightCapacity =
            lights->GetPointLightCapacity();
        local.pointLightOverflowCount =
            lights->GetPointLightOverflowCount();
        local.spotLightRequestedCount =
            lights->GetSpotLightRequestedCount();
        local.spotLightAdmittedCount =
            lights->GetSpotLightAdmittedCount();
        local.spotLightCapacity =
            lights->GetSpotLightCapacity();
        local.spotLightOverflowCount =
            lights->GetSpotLightOverflowCount();
        local.pointLightCount = lights->GetPointLightCount();
        local.spotLightCount = lights->GetSpotLightCount();
        local.lightConstantsBufferReady = lights->GetLightConstantsBuffer() != nullptr;
        local.pointLightsBufferReady = lights->GetPointLightsBuffer() != nullptr;
        local.spotLightsBufferReady = lights->GetSpotLightsBuffer() != nullptr;
        local.pointShadowRequestCount = lights->GetPointShadowRequestCount();
        local.spotShadowRequestCount = lights->GetSpotShadowRequestCount();
        local.localShadowRequestCount = lights->GetLocalShadowRequestCount();
        local.localShadowCasterDrawCount = 0;
        const bool localShadowPlanReady =
            lights->HasLocalShadowPlan() &&
            GetLocalShadowPlan() != nullptr &&
            GetLocalShadowAtlasPlan() != nullptr;
        local.localShadowAtlasReady = false;
        local.localShadowFallbackReason =
            local.localShadowRequestCount > 0 &&
                    !localShadowPlanReady
                ? std::string("local shadow planning failed: ") +
                    GetLocalShadowBindingCodeName(
                        lights->GetLocalShadowBindingCode())
                : "";
        local.pointShadowSupported =
            local.pointShadowRequestCount == 0;
        local.pointShadowUnsupportedReason =
            local.pointShadowRequestCount > 0
                ? "point-light shadow atlas execution is pending"
                : "";
        local.spotShadowSupported =
            local.spotShadowRequestCount == 0;
        local.spotShadowUnsupportedReason =
            local.spotShadowRequestCount > 0
                ? "spot-light shadow atlas execution is pending"
                : "";
    }

    const uint64 clusteredLightingFrameCount = clustered.frameCount + 1;
    clustered = {};
    clustered.frameCount = clusteredLightingFrameCount;
    if (!clusters)
    {
        clustered.fallbackReason = "clustered lighting system is not created";
    }
    else
    {
        clustered.initialized = clusters->IsInitialized();
        clustered.clusterAABBBufferReady = clusters->GetClusterAABBBuffer() != nullptr;
        clustered.clusterBufferReady = clusters->GetClusterBuffer() != nullptr;
        clustered.lightIndexBufferReady = clusters->GetLightIndexBuffer() != nullptr;
        clustered.clusterConstantsBufferReady =
            clusters->GetClusterConstantsBuffer() != nullptr;

        if (!clustered.initialized)
        {
            clustered.fallbackReason = clusters->GetLastError();
            if (clustered.fallbackReason.empty())
            {
                clustered.fallbackReason = "clustered lighting system is not initialized";
            }
        }
        else if (!lights)
        {
            clustered.fallbackReason = "frame light manager is not available";
        }
        else if (!GetLightingPlan() || !lights->IsLightingPlanBound())
        {
            clustered.fallbackReason =
                outDiagnostic.empty()
                    ? "frame light plan is not GPU-published"
                    : outDiagnostic;
        }
        else
        {
            ClusteredLightingView clusteredView;
            clusteredView.viewMatrix = view.viewMatrix;
            clusteredView.projectionMatrix = view.projectionMatrix;
            clusteredView.inverseProjectionMatrix =
                view.inverseProjectionMatrix;
            clusteredView.nearPlane = view.nearPlane;
            clusteredView.farPlane = view.farPlane;
            clusteredView.screenWidth = view.viewportWidth;
            clusteredView.screenHeight = view.viewportHeight;
            clusteredView.coverTemporalJitter =
                IsValidRenderTemporalJitter(view.currentTemporalJitter) &&
                view.currentTemporalJitter.extent ==
                    RenderOutputExtent{view.viewportWidth, view.viewportHeight};
            // Core camera extraction is canonical [0, 1] NDC for DX12,
            // Vulkan, Metal, and the engine's OpenGL compatibility projection.
            clusteredView.ndcDepthRange = ClusterNdcDepthRange::ZeroToOne;
            clusteredView.reverseZ = runtime.pipelines &&
                runtime.pipelines->IsReverseZ();

            if (!clusters->BeginFrame(clusteredView))
            {
                clustered.fallbackReason = clusters->GetLastError();
            }
            else
            {
                clustered.frameBegun = true;
                const bool lightsAssigned =
                    clusters->AssignLights(*lights);
                const ClusteredLighting::Statistics clusteredStats =
                    clusters->GetStatistics();
                clustered.clusterCount = clusteredStats.clusterCount;
                clustered.lightIndexCount =
                    clusteredStats.lightIndexCount;
                clustered.activeClusters =
                    clusteredStats.activeClusters;
                clustered.totalLightAssignments =
                    clusteredStats.totalLightAssignments;
                clustered.maxLightsInCluster =
                    clusteredStats.maxLightsInCluster;
                clustered.overflowedClusterCount =
                    clusteredStats.overflowedClusterCount;
                clustered.overflowLightAssignmentCount =
                    clusteredStats.overflowLightAssignmentCount;
                clustered.avgLightsPerCluster =
                    clusteredStats.avgLightsPerCluster;
                if (!lightsAssigned)
                {
                    clustered.fallbackReason = clusters->GetLastError();
                }
                else
                {
                    clustered.lightsAssigned = true;
                    if (!clusters->UploadFrameData())
                    {
                        clustered.fallbackReason = clusters->GetLastError();
                    }
                    else
                    {
                        clustered.gpuBuffersUploaded = true;
                        m_clusterUploadIdentity = clusters->GetCurrentUploadIdentity();
                        m_uploadedPlanIdentity = GetLightingPlan()->GetIdentityHash();
                    }
                }
            }
        }
    }
    if (!clustered.gpuBuffersUploaded && outDiagnostic.empty())
    {
        outDiagnostic = clustered.fallbackReason.empty()
            ? "Clustered lighting upload failed"
            : clustered.fallbackReason;
    }
}

std::shared_ptr<const RenderLightingFrameResourceSnapshot>
LightingFrameOwner::FreezeLighting(
    const LightingFrameRuntime& runtime, RenderGraph& graph,
    const ViewData& view, const LightingEnvironmentViews& environment,
    std::string& outDiagnostic) const
{
    outDiagnostic.clear();
    const LightManager* const lights = runtime.lights;
    const ClusteredLighting* const clusters = runtime.clusters;
    if (!GetLightingPlan() || !GetLightingPlan()->IsValid() ||
        m_uploadedPlanIdentity == 0 ||
        m_uploadedPlanIdentity != GetLightingPlan()->GetIdentityHash() ||
        !clusters || !clusters->IsInitialized() || !runtime.pipelines ||
        m_clusterUploadIdentity == 0 ||
        clusters->GetCurrentUploadIdentity() != m_clusterUploadIdentity)
    {
        outDiagnostic = "LightingFramePlan requires a current clustered light upload and pipeline cache";
        return {};
    }
    const LightingLightCandidate* const plannedPrimaryDirectional =
        GetLightingPlan()->GetPrimaryDirectionalLight();
    const uint64 plannedPrimaryDirectionalId = plannedPrimaryDirectional
        ? plannedPrimaryDirectional->lightId : 0;
    if (!lights || !lights->IsLightingPlanBound() || !lights->HasLocalShadowPlan() ||
        lights->GetLightingPlanIdentity() !=
            GetLightingPlan()->GetIdentityHash() ||
        lights->GetPrimaryDirectionalLightId() !=
            plannedPrimaryDirectionalId ||
        lights->GetPlanLocalLightAdmittedCount() !=
            GetLightingPlan()->GetCapacityEvidence()
                .selectedLocalLightCount ||
        GetLightingPlan()->GetIBLRequest().inputsReady != (view.textureIBLEnabled != 0))
    {
        outDiagnostic = "LightingFramePlan RHI resources are incomplete or identity-mismatched";
        return {};
    }

    FrameLightResources mutableLightResources;
    mutableLightResources.lightConstantsBuffer = lights->GetLightConstantsBuffer();
    mutableLightResources.pointLightsBuffer = lights->GetPointLightsBuffer();
    mutableLightResources.spotLightsBuffer = lights->GetSpotLightsBuffer();
    mutableLightResources.clusterConstantsBuffer = clusters->GetClusterConstantsBuffer();
    mutableLightResources.clusterBuffer = clusters->GetClusterBuffer();
    mutableLightResources.clusterLightIndexBuffer = clusters->GetLightIndexBuffer();
    auto lightingResources = std::make_shared<RenderLightingFrameResourceSnapshot>();
    lightingResources->lightingPlanIdentity = m_uploadedPlanIdentity;
    if (!runtime.pipelines->FreezeFrameLightResources(
            mutableLightResources, lightingResources->frozenLightResources, clusters))
    {
        outDiagnostic = "LightingFramePlan freeze failed: " + runtime.pipelines->GetLastError();
        return {};
    }

    const FrozenFrameLightResources& frozen =
        lightingResources->frozenLightResources;
    lightingResources->lightConstants = graph.ImportBuffer(
        frozen.lightConstantsBuffer, RHIResourceState::ConstantBuffer);
    lightingResources->pointLights = graph.ImportBuffer(
        frozen.pointLightsBuffer, RHIResourceState::ShaderResource);
    lightingResources->spotLights = graph.ImportBuffer(
        frozen.spotLightsBuffer, RHIResourceState::ShaderResource);
    lightingResources->clusterConstants = graph.ImportBuffer(
        frozen.clusterConstantsBuffer, RHIResourceState::ConstantBuffer);
    lightingResources->clusterData = graph.ImportBuffer(
        frozen.clusterBuffer, RHIResourceState::ShaderResource);
    lightingResources->clusterLightIndices = graph.ImportBuffer(
        frozen.clusterLightIndexBuffer, RHIResourceState::ShaderResource);
    lightingResources->textureIBLEnabled =
        view.textureIBLEnabled != 0;
    if (lightingResources->textureIBLEnabled)
    {
        lightingResources->environmentIBLIrradianceView = environment.irradiance;
        lightingResources->environmentIBLPrefilteredView = environment.prefiltered;
        lightingResources->environmentIBLBRDFLUTView = environment.brdfLUT;
        lightingResources->environmentIBLIrradiance =
            view.environmentIrradianceTexture;
        lightingResources->environmentIBLPrefiltered =
            view.environmentPrefilteredTexture;
        lightingResources->environmentIBLBRDFLUT =
            view.environmentBRDFLUTTexture;
    }
    if (!lightingResources->IsComplete())
    {
        outDiagnostic = "LightingFramePlan RHI resources are incomplete or identity-mismatched";
        return {};
    }
    return lightingResources;
}
} // namespace RVX
