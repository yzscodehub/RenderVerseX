#include "Features/CoatReflections.h"

#include "RayTracing/CoatTrace.h"
#include "Render/Lighting/LightingFramePlan.h"
#include "Render/PostProcess/PostProcessStack.h"
#include "Render/PostProcess/SSR.h"
#include "Render/RayTracing/DiffuseGI.h"

#include <utility>

namespace RVX
{
    CoatReflections::CoatReflections(const DiffuseGI& scene, IRayTracingPipelineProvider& provider,
                                     CoatSettings settings, std::shared_ptr<IIncidentObserver> observer)
        : m_scene(scene), m_provider(provider), m_settings(settings), m_observer(std::move(observer))
    {
    }

    void CoatReflections::Prepare(const PostProcessFrameInputs& inputs)
    {
        Abandon();
        m_identity = inputs.historyIdentity;
        m_exposure = inputs.exposureState;
        m_exposureHash = inputs.exposureStateContentHash;
        m_offered = inputs.HasHistory() && inputs.previousViewProjectionValid;
        m_previousJittered = inputs.previousViewProjection;
    }

    bool CoatReflections::Record(RenderFeatureGraphBuilder& builder, const RenderPassRecordContext& context,
                                 const LightingOutputs& lighting, const SSROutput& ssr,
                                 RGTextureHandle& resolved, std::string& error)
    {
        resolved = {};
        const auto fail = [&error](const char* why) { error = why; return false; };
        // Even an early rejection must remain visible to the presentation
        // coordinator. A duplicate attempt also invalidates prior evidence.
        const bool duplicate = m_attempted;
        m_attempted = true;
        m_recording = {};
        m_accepted = false;
        if (!builder.IsValid() || !context.MatchesTargetGraph(builder.GetGraph()) ||
            !m_settings.IsValid() || !m_identity.IsValid() || duplicate ||
            m_identity.previousFrame != lighting.frameIdentity || m_identity.view != lighting.viewIdentity ||
            m_identity.extent != lighting.hdrSceneColorMetadata.extent ||
            context.enableSceneGI || context.litReflections || context.enablePointLightDiffuseGI || context.pointBounceProbe ||
            context.enableSplitPointLightGIHistory || !context.requiresDiffuseSurfaceData ||
            context.diffuseGIDiagnosticView != RenderDiffuseGIDiagnosticView::Beauty ||
            !context.lightingPlan || context.lightingPlan->GetPrimaryDirectionalLight() ||
            !context.lightingPlan->GetLocalLights().empty() ||
            !ssr.IsValid() || !ssr.screenSpaceScheduled || !ssr.routeMask.IsValid() ||
            ssr.resolvedExtent != m_identity.extent || ssr.lightingPlanIdentity != lighting.lightingPlanIdentity)
            return fail("Coat reconstruction needs matching single-layer incident lighting and screen resolve");

        const auto& table = lighting.materialParameterTableMetadata;
        if (!table.IsValid() || table.sourceExtent != m_identity.extent || !lighting.materialIdentity.IsValid() ||
            !MatchesIncidentExposure(context, lighting) || !m_exposure.IsValid() || m_exposure.hasRange ||
            !HasCurrentGraphProvenance(m_exposure, context.identity) ||
            m_exposure.index != lighting.exposureState.index || m_exposureHash != lighting.exposureStateContentHash)
            return fail("Coat reconstruction requires matching receiver table and producer exposure");

        CoatPipelines programs;
        auto* device = m_provider.GetDevice();
        if (!device || !m_provider.GetCoatPipelines(programs))
            return fail("Coat reconstruction programs are unavailable");
        const auto first = builder.GetGraph().GetRecordedPassCount();
        CoatTraceOutput raw;
        if (!RecordCoatTrace(builder, m_scene, {context,lighting,programs,*device,m_settings,ssr.routeMask,m_observer},raw))
            return fail("Coat trace could not bind the frozen incident scene");

        const auto& view = context.view;
        const auto& p = view.projectionMatrix;
        CoatFilterInputs in;
        in.device = device;
        in.pipeline = programs.filter;
        in.layout = programs.filterLayout;
        in.dependencies = programs.filterDependencies;
        in.recording = context.identity;
        in.frame.identity = m_identity;
        in.frame.jittered = view.jitteredViewProjectionMatrix;
        in.frame.eye = view.cameraPosition;
        in.frame.depthProjection = Vec4(p[2][2],p[3][2],p[2][3],p[3][3]);
        in.frame.environment = context.lightingPlan->GetIBLRequest().resourceRevision;
        in.frame.environmentScale = view.textureIBLIntensity;
        in.frame.materials = table.contentHash;
        in.frame.resources = m_scene.GetResourceContentRevision();
        in.frame.exposureConfiguration = view.exposureStateConfigurationHash;
        in.frame.policy = m_settings.Key();
        in.previousOffered = m_offered;
        in.previousJittered = m_previousJittered;
        in.inverseFocalLength = Vec2(1.0f/std::abs(p[0][0]), 1.0f/std::abs(p[1][1]));
        in.raw = raw.raw;
        in.counters = raw.counters;
        in.depth = view.depthTarget;
        in.guide = lighting.reflectionGuide;
        in.material = lighting.materialIdentity;
        in.materialCount = table.slotCount;
        in.response = lighting.specularResponse;
        in.route = ssr.routeMask;
        in.scene = ssr.resolvedSceneColor;
        in.baseline = lighting.baseIndirectSpecular;
        in.exposure = lighting.exposureState;
        in.settings = m_settings;
        in.observer = m_observer;
        RGTextureHandle output;
        if (!m_filter.Record(builder, in, output))
            return fail("Could not register the independent coat filter");
        if (m_observer && !m_observer->Register(builder, context, raw.counters))
            return fail("Coat measurement registration failed");

        const auto last = builder.GetGraph().GetRecordedPassCount();
        if (last <= first || !output.IsValid())
            return fail("Missing coat graph work");
        m_recording = {builder.GetGraphIdentity(), builder.GetRecordingGeneration(),
                       lighting.frameIdentity, lighting.viewIdentity, last-first};
        resolved = output;
        error.clear();
        return true;
    }

    void CoatReflections::Finalize(const RenderFeatureGraphExecutionEvidence& evidence, bool published) noexcept
    {
        m_accepted = published && m_recording.MatchesExecution(evidence);
    }

    bool CoatReflections::CanCommit(const RenderViewHistoryIdentity& identity) const noexcept
    {
        return !m_attempted || (m_recording.recordedPassCount != 0 && m_accepted &&
                                m_identity == identity && m_filter.CanCommit(identity));
    }

    bool CoatReflections::Commit(const RenderViewHistoryIdentity& identity) noexcept
    {
        if (!RequiresCommit() || !CanCommit(identity))
            return false;
        m_filter.Commit(identity);
        if (m_observer)
            m_observer->Presented(identity);
        m_attempted = false;
        m_recording = {};
        m_accepted = false;
        return true;
    }

    void CoatReflections::Abandon() noexcept
    {
        if (m_attempted && m_observer)
            m_observer->Abandoned(m_identity.previousFrame.frameSequence);
        m_filter.Abandon();
        m_attempted = false;
        m_recording = {};
        m_accepted = false;
        m_identity = {};
        m_exposure = {};
        m_exposureHash = 0;
        m_offered = false;
    }

    void CoatReflections::Shutdown() noexcept
    {
        Abandon();
        m_filter.Shutdown();
    }
}
