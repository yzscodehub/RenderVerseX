#include "Scenes/AuthoredLivingRoomSample.h"

#include "Samples/SampleContext.h"
#include "Samples/SampleRenderPathPolicy.h"
#include "Samples/SampleRenderQualityDiagnostics.h"
#include "Samples/SampleShowcase.h"

namespace RVX
{
const SampleInfo& AuthoredLivingRoomSample::GetInfo() const noexcept
{
    static const SampleInfo info = []
    {
        SampleInfo value{"authored-living-room", "The Grey & White Room",
            "Complete scene by Wig42, CC-BY-3.0; original layout and camera, raster/IBL evaluation",
            "grey-white-room-v1", SampleAssetPolicy::Fixed,
            "grey-white-room-environment-v1", SampleEnvironmentPolicy::Required, true,
            SampleRenderPath::Auto};
        value.requiredCookedAssetIds = {value.defaultAssetId, value.defaultEnvironmentId};
        return value;
    }();
    return info;
}

bool AuthoredLivingRoomSample::PrepareLoading(std::string& error)
{
    if (m_scene.request.IsValid())
    {
        error = "Model request output already owns a live ECS request reference.";
        return false;
    }
    if (m_environment.request.IsValid())
    {
        error = "Environment request output already owns a live ECS request reference.";
        return false;
    }
    if (m_loadPhase != LoadPhase::Inactive)
    {
        error = "The authored living room must be shut down before setup can run again.";
        return false;
    }
    m_failure.clear();
    return true;
}

bool AuthoredLivingRoomSample::RequestEnvironment(
    ECS::SceneRuntimeId sceneId, SampleEnvironmentLoader& environments,
    const SampleEnvironmentLoadOptions& options, std::string& error)
{
    if (!sceneId.IsValid())
    {
        error = "The target ECS Scene has no valid runtime identity.";
        return false;
    }
    if (!environments.RequestByAssetId(GetInfo().defaultEnvironmentId, options, m_environment, error))
        return false;
    m_loadPhase = LoadPhase::WaitingForEnvironment;
    return true;
}

bool AuthoredLivingRoomSample::Setup(SampleContext& context, std::string& error)
{
    if (!PrepareLoading(error)) return false;
    const SampleShowcaseDefinition* definition = FindSampleShowcaseDefinition(GetInfo().id, error);
    if (definition == nullptr)
    {
        return false;
    }
    const SampleShowcaseStyle& style = GetSampleShowcaseStyle(*definition, context.options.showcaseProfile);
    m_roomGI = context.options.roomGI;
    m_roomGISsr = context.options.roomGISsr;
    m_jumpAtCapture = context.options.roomGILights == "jump";
    // The diffuse-only GI composite removes the whole raster diffuse
    // baseline. It still needs the room's sky visibility for the specular
    // and clearcoat fallback, including pixels without a usable SSR hit.
    const bool indoorSpecular = m_roomGI && (m_roomGISsr || context.options.roomGILayers) &&
        context.options.roomGIView == RenderDiffuseGIDiagnosticView::Beauty;
    m_localIrradiancePreferred = ((style.localIrradiance && !m_roomGI) || indoorSpecular) &&
        context.options.pipelineRecipe == SamplePipelineRecipe::DeferredQuality &&
        !context.options.roomGlobalIBL;
    m_localIrradianceEnabled = false;
    m_localIrradianceVerified = false;
    context.renderSettings.enableLocalIrradiance = false;
    m_diagnosticView = static_cast<uint32>(context.options.roomGIView);
    m_giEnabled = false;
    m_giVerified = false;
    m_renderPath = context.options.renderPath;
    if (!ApplySampleRenderPathPolicy(m_renderPath, context.renderSettings.gpuCulling, error)) return false;
    SampleEnvironmentLoadOptions options;
    options.quality = context.options.quality;
    options.smoke = context.options.smoke;
    if (!RequestEnvironment(context.scene.GetSceneRuntimeId(), context.environments, options, error))
        return false;
    m_pointBounce = context.options.roomPointBounce.has_value();
    m_pointLightCount.reset();
    m_layerSamples = context.options.roomGILayers ? context.options.roomGISamples : 0u;
    m_blueLight = {};
    m_motionActive = false;
    m_motionTick = m_lightUpdates = 0;
    if (m_pointBounce)
    {
        const auto& mode = *context.options.roomPointBounce;
        SampleShowcaseLight light;
        light.kind = SampleShowcaseLightKind::Point;
        light.position = Vec3(mode.positionX, 2.32f, -3.45f);
        light.color = Vec3(1.0f);
        light.intensity = mode.candela;
        light.range = 0.34f;
        light.castsShadows = false;
        if (!CreateSampleShowcaseLight(context, light).IsValid())
        {
            StopLoading(context.environments, context.models);
            error = "Failed to create the room point-bounce reference light";
            return false;
        }
    }
    if (context.options.roomGILights)
    {
        const auto& mode = *context.options.roomGILights;
        m_pointLightCount = 0u;
        const auto createLight = [&](float32 x, const Vec3& color)
        {
            SampleShowcaseLight light;
            light.kind = SampleShowcaseLightKind::Point;
            light.position = Vec3(x, 2.32f, -3.45f);
            light.color = color;
            light.intensity = 20.0f;
            light.range = 0.65f;
            light.castsShadows = false;
            const auto entity = CreateSampleShowcaseLight(context, light);
            if (!entity.IsValid())
                return false;
            if (color.z > 0.0f)
                m_blueLight = entity;
            ++*m_pointLightCount;
            return true;
        };
        const bool pair = mode == "both" || mode == "moved" || mode == "jump" || mode == "sweep" || mode == "settle";
        const bool red = mode == "red" || pair;
        const bool blue = mode == "blue" || pair;
        if ((red && !createLight(1.05f, Vec3(1.0f, 0.0f, 0.0f))) ||
            (blue && !createLight(mode == "moved" ? 2.05f : 1.45f, Vec3(0.0f, 0.0f, 1.0f))))
        {
            StopLoading(context.environments, context.models);
            error = "Failed to create the room GI point lights";
            return false;
        }
    }
    // The room's original illumination comes from its environment.
    ApplySampleShowcaseStyle(context, style);
    auto& post = context.renderSettings.postProcess;
    if (context.options.roomGIView != RenderDiffuseGIDiagnosticView::Beauty)
    {
        post.enableSSR = false;
    }
    post.exposureSettings.manualEV100 = context.options.roomExposureEV100.value_or(style.exposureEV100);
    return true;
}
bool AuthoredLivingRoomSample::BeginDeterministicEpoch(SampleContext& context, std::string& error)
{
    m_motionTick = m_lightUpdates = 0;
    m_motionActive = context.options.roomGILights == "jump" || context.options.roomGILights == "sweep" ||
        context.options.roomGILights == "settle";
    if (m_motionActive && !m_blueLight.IsValid())
    {
        error = "No blue point light for the deterministic GI motion";
        return false;
    }
    return true;
}

bool AuthoredLivingRoomSample::PollLoading(
    ECS::SceneRuntimeId sceneId, SampleEnvironmentLoader& environments, SampleModelLoader& models)
{
    if (m_loadPhase == LoadPhase::Inactive || !m_failure.empty()) return false;
    const auto environment = environments.UpdateReadiness(m_environment);
    if (environment.IsTerminal())
    { m_failure = "Authored environment failed: " + environment.diagnostic; return false; }
    if (m_loadPhase == LoadPhase::WaitingForEnvironment)
    {
        // Let the skybox acquire its ECS identity in a presented revision before
        // the model can claim any entity IDs, regardless of worker completion order.
        if (environment.state != ResourceSceneAdapters::EcsEnvironmentLoadState::FullyResident)
            return false;
        if (!m_environment.IsValid() || environment.sceneRuntimeId != sceneId ||
            !environment.skyboxEntity.IsValid() || environment.presentedFrozenSourceSnapshotRevision == 0 ||
            environment.presentedRenderSceneRevision == 0 || environment.presentedFrameSequence == 0)
        {
            m_failure = "Authored environment failed: invalid skybox presentation proof";
            return false;
        }
        m_loadPhase = LoadPhase::ModelRequested;
        std::string requestError;
        if (!models.RequestByAssetId(GetInfo().defaultAssetId, m_scene, requestError))
        {
            m_failure = requestError.empty() ? "Authored scene model request failed" : requestError;
            static_cast<void>(environments.Cancel(m_environment));
            return false;
        }
    }
    const auto model = models.UpdateReadiness(m_scene);
    if (model.IsTerminal() && !m_scene.IsCPUReady())
    { m_failure = "Authored scene model failed: " + model.diagnostic; return false; }
    return true;
}

void AuthoredLivingRoomSample::Update(SampleContext& context, float)
{
    if (m_loadPhase == LoadPhase::Inactive) return;
    if (!m_failure.empty()) return;
    if (m_motionActive)
    {
        ++m_motionTick;
        const bool jump = context.options.roomGILights == "jump";
        const uint32 start = context.options.roomGILights == "settle" ? 20u : 60u;
        if (jump ? m_motionTick == 120 : (m_motionTick > start && m_motionTick <= start + 40u))
        {
            const float progress = jump ? 1.0f : static_cast<float>(m_motionTick - start) / 40.0f;
            SceneECS::LocalTransform transform{};
            transform.translation = Vec3(progress == 1.0f ? 2.05f : 1.45f + 0.6f*progress, 2.32f, -3.45f);
            if (m_blueLight.sceneRuntimeId != context.scene.GetSceneRuntimeId() ||
                !context.scene.SetLocalTransform(m_blueLight.entity, transform))
            {
                m_failure = "Could not update GI point-light transform";
                return;
            }
            ++m_lightUpdates;
        }
    }
    if (!PollLoading(context.scene.GetSceneRuntimeId(), context.environments, context.models)) return;
    if (m_localIrradiancePreferred && !m_localIrradianceEnabled &&
        m_scene.IsFullyResident() && m_environment.IsValid() && m_environment.status.hasLocalIrradiance)
    {
        context.renderSettings.enableLocalIrradiance = true;
        context.renderSettings.temporal.resetHistory = true;
        context.renderSettingsDirty = true;
        m_localIrradianceEnabled = true;
    }
    if (m_roomGI && !m_giEnabled && m_scene.IsFullyResident() && m_environment.IsValid())
    {
        context.renderSettings.rayTracing.enabled = true;
        context.renderSettings.rayTracing.enableDiffuseGI = true;
        context.renderSettings.rayTracing.enablePointLightDiffuseGI = m_pointLightCount.has_value();
        context.renderSettings.rayTracing.enableSplitPointLightGIHistory = context.options.roomGILayers;
        context.renderSettings.rayTracing.enableLitReflections =
            m_diagnosticView == 0 && !m_roomGISsr && !context.options.roomGILayers;
        context.renderSettings.postProcess.enableSSR = m_diagnosticView == 0 && m_roomGISsr;
        context.renderSettings.rayTracing.diffuseGIDiagnosticView = context.options.roomGIView;
        context.renderSettings.rayTracing.maxRaysPerPixel = m_layerSamples == 0u ? 4u : m_layerSamples;
        if (m_pointBounce)
        {
            auto& rt = context.renderSettings.rayTracing;
            rt.enableShadows = false;
            rt.enableReflections = false;
            rt.pointBounceProbe = RenderPointBounceProbe{
                .center = {1.05f, 2.879f, -3.03f},
                .halfExtent = {0.06f, 0.003f, 0.06f},
                .normal = {0.0f, -1.0f, 0.0f}};
            rt.pointBounceProbe->sampleLightCone = context.options.roomPointBounce->sampleLightCone;
        }
        context.renderSettings.temporal.resetHistory = true;
        context.renderSettingsDirty = true;
        m_giEnabled = true;
    }
}
SampleReadiness AuthoredLivingRoomSample::GetReadiness(const SampleRenderDiagnostics& diagnostics) const
{
    m_localIrradianceVerified = false;
    if (!m_failure.empty()) return SampleReadiness::Failed(m_failure);
    if (m_loadPhase == LoadPhase::WaitingForEnvironment)
        return SampleReadiness::Pending("Waiting for authored environment presentation");
    if (m_loadPhase != LoadPhase::ModelRequested || !m_scene.IsFullyResident())
        return SampleReadiness::Pending("Waiting for full authored-scene model residency");
    if (!m_environment.IsValid())
        return SampleReadiness::Pending("Waiting for authored environment presentation");
    if (!HasSampleRenderQualityPresentedScene(diagnostics, 1) ||
        !IsSampleRenderPathExecutionQualified(m_renderPath, diagnostics))
        return SampleReadiness::Pending("Waiting for authored-scene raster presentation");
    if (m_localIrradianceEnabled)
    {
        m_localIrradianceVerified = HasSamplePresentedLocalIrradiance(diagnostics);
        if (!m_localIrradianceVerified)
            return SampleReadiness::Pending("Waiting for presented local irradiance on the current deferred view");
    }
    if (m_roomGI)
    {
        const auto gi = ProjectSampleDiffuseGIEvidence(diagnostics);
        if (gi.invalidSamples != 0)
            return SampleReadiness::Failed("GPU diffuse GI transport reported invalid material or lighting samples");
        if (!gi.requested || !gi.completed || gi.rays == 0)
            return SampleReadiness::Pending("Waiting for completed diffuse GI ray-count evidence");
        if (m_roomGISsr && !HasSampleRoomGISsrWarmupEvidence(diagnostics))
            return SampleReadiness::Pending("Waiting for completed GI and a presented SSR trace");
        if (m_diagnosticView == 0 && !m_roomGISsr && !m_pointLightCount && gi.reflectedRays == 0)
            return SampleReadiness::Pending("Waiting for incident-lit reflection ray evidence");
        m_giVerified = !m_roomGISsr || (m_pointLightCount
            ? HasSampleRoomLayeredSsrCaptureEvidence(
                diagnostics, gi.frameSequence, *m_pointLightCount, m_jumpAtCapture)
            : HasSampleRoomGISsrCaptureEvidence(diagnostics, gi.frameSequence));
        m_giFrame = gi.frameSequence;
        m_giRays = gi.rays;
    }
    return SampleReadiness::Ready();
}
bool AuthoredLivingRoomSample::ValidateResult(const SampleRenderDiagnostics& diagnostics, std::string& error) const
{
    const auto result = GetReadiness(diagnostics);
    error = result.reason;
    if (result.IsReady() && m_roomGISsr && !m_giVerified)
    {
        error = "Missing presented GI history and SSR trace for the final frame";
        return false;
    }
    if (result.IsReady() && m_pointLightCount &&
        !HasSamplePointLightGIEvidence(diagnostics, *m_pointLightCount))
    {
        error = "Room GI point-light counters do not match the requested fixture";
        return false;
    }
    return result.IsReady();
}
void AuthoredLivingRoomSample::AppendReport(SampleFeatureReporter& reporter) const
{
    if (m_motionActive)
        reporter.ResourceDiagnostic("GI motion tick=" + std::to_string(m_motionTick) +
            " blue light updates=" + std::to_string(m_lightUpdates));
    if (m_scene.IsFullyResident()) reporter.Enable("CompleteAuthoredScene");
    if (m_localIrradianceVerified)
        reporter.Enable(m_roomGI ? "RoomLocalSpecularOcclusion" : "LocalDiffuseIrradiance");
    else if (m_localIrradiancePreferred && !m_environment.status.hasLocalIrradiance)
        reporter.Fallback("Cooked environment has no local irradiance atlas. Using global environment lighting.");
    if (m_layerSamples != 0u)
        reporter.ResourceDiagnostic("Separate point GI samples per pixel=" + std::to_string(m_layerSamples));
    if (m_diagnosticView != 0)
        reporter.ResourceDiagnostic("Opaque GI diagnostic display " + std::to_string(m_diagnosticView) +
            "; common presentation/tone mapping retained; SSR disabled; not a beauty qualification");
    if (m_roomGI && m_giVerified)
    {
        reporter.Enable("RayTracedDiffuseGI");
        if (m_diagnosticView == 0 && m_roomGISsr)
            reporter.Enable("RoomGIScreenSpaceTraceExecuted");
        else if (m_diagnosticView == 0 && !m_pointLightCount)
            reporter.Enable("IncidentLitSelectedLobeReflections");
        reporter.ResourceDiagnostic("Completed GI frame " + std::to_string(m_giFrame) +
            ": " + std::to_string(m_giRays) + " rays; two diffuse bounces, thin straight-through transmission, no caustics");
    }
    reporter.ResourceDiagnostic("The Grey & White Room by Wig42, CC-BY-3.0; glTF adaptation by ErfanMo77");
    if (m_pointBounce)
    {
        reporter.ResourceDiagnostic("Controlled room package and camera; one point light, raw diffuse reference");
        if (!m_failure.empty()) reporter.Fallback(m_failure);
        return;
    }
    reporter.ResourceDiagnostic("Original geometry/layout preserved; authored camera selected from manifest");
    reporter.ResourceDiagnostic("PBRT equal-area environment reprojected with authored transform; raster IBL/SSR is not path-traced reference equivalence");
    if (!m_failure.empty()) reporter.Fallback(m_failure);
}
void AuthoredLivingRoomSample::Shutdown(SampleContext& context)
{
    StopLoading(context.environments, context.models);
}

void AuthoredLivingRoomSample::StopLoading(SampleEnvironmentLoader& environments, SampleModelLoader& models)
{
    m_loadPhase = LoadPhase::Inactive;
    m_motionActive = false;
    if (m_scene.request.IsValid())
        static_cast<void>(models.Cancel(m_scene));
    if (m_environment.request.IsValid())
        static_cast<void>(environments.Cancel(m_environment));
}
}
