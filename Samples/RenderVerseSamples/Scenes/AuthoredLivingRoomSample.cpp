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

bool AuthoredLivingRoomSample::Setup(SampleContext& context, std::string& error)
{
    m_failure.clear();
    const SampleShowcaseDefinition* definition = FindSampleShowcaseDefinition(GetInfo().id, error);
    if (definition == nullptr)
    {
        return false;
    }
    const SampleShowcaseStyle& style = GetSampleShowcaseStyle(*definition, context.options.showcaseProfile);
    m_roomGI = context.options.roomGI;
    m_roomGISsr = context.options.roomGISsr;
    m_localIrradiancePreferred = style.localIrradiance && !m_roomGI &&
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
    if (!context.models.RequestByAssetId(GetInfo().defaultAssetId, m_scene, error)) return false;
    SampleEnvironmentLoadOptions options;
    options.quality = context.options.quality;
    options.smoke = context.options.smoke;
    if (!context.environments.RequestByAssetId(GetInfo().defaultEnvironmentId, options, m_environment, error))
    { static_cast<void>(context.models.Cancel(m_scene)); return false; }
    m_pointBounce = context.options.roomPointBounce.has_value();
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
            static_cast<void>(context.models.Cancel(m_scene));
            static_cast<void>(context.environments.Cancel(m_environment));
            error = "Failed to create the room point-bounce reference light";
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
void AuthoredLivingRoomSample::Update(SampleContext& context, float)
{
    if (!m_failure.empty()) return;
    const auto model = context.models.UpdateReadiness(m_scene);
    if (model.IsTerminal() && !m_scene.IsCPUReady())
    { m_failure = "Authored scene model failed: " + model.diagnostic; return; }
    const auto environment = context.environments.UpdateReadiness(m_environment);
    if (environment.IsTerminal() && !m_environment.IsValid())
        m_failure = "Authored environment failed: " + environment.diagnostic;
    if (m_localIrradiancePreferred && !m_localIrradianceEnabled &&
        m_scene.IsFullyResident() && m_environment.IsValid() && environment.hasLocalIrradiance)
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
        context.renderSettings.rayTracing.enableLitReflections = m_diagnosticView == 0 && !m_roomGISsr;
        context.renderSettings.postProcess.enableSSR = m_diagnosticView == 0 && m_roomGISsr;
        context.renderSettings.rayTracing.diffuseGIDiagnosticView = context.options.roomGIView;
        context.renderSettings.rayTracing.maxRaysPerPixel = 4;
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
    if (!m_scene.IsFullyResident() || !m_environment.IsValid())
        return SampleReadiness::Pending("Waiting for complete authored scene and environment");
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
        if (m_diagnosticView == 0 && !m_roomGISsr && gi.reflectedRays == 0)
            return SampleReadiness::Pending("Waiting for incident-lit reflection ray evidence");
        m_giVerified = !m_roomGISsr || HasSampleRoomGISsrCaptureEvidence(diagnostics, gi.frameSequence);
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
    return result.IsReady();
}
void AuthoredLivingRoomSample::AppendReport(SampleFeatureReporter& reporter) const
{
    if (m_scene.IsFullyResident()) reporter.Enable("CompleteAuthoredScene");
    if (m_localIrradianceVerified)
        reporter.Enable("LocalDiffuseIrradiance");
    else if (m_localIrradiancePreferred && !m_environment.status.hasLocalIrradiance)
        reporter.Fallback("Cooked environment has no local irradiance atlas. Using global environment lighting.");
    if (m_diagnosticView != 0)
        reporter.ResourceDiagnostic("Opaque GI diagnostic display " + std::to_string(m_diagnosticView) +
            "; common presentation/tone mapping retained; SSR disabled; not a beauty qualification");
    if (m_roomGI && m_giVerified)
    {
        reporter.Enable("RayTracedDiffuseGI");
        if (m_diagnosticView == 0)
            reporter.Enable(m_roomGISsr ? "RoomGIScreenSpaceTraceExecuted" : "IncidentLitSelectedLobeReflections");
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
    static_cast<void>(context.models.Cancel(m_scene));
    static_cast<void>(context.environments.Cancel(m_environment));
}
}
