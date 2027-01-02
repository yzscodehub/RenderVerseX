#include "Features/DiffuseGIFrameRecorder.h"

#include "Features/DiffuseGIHistory.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Features/RenderGraphBlackboard.h"
#include "Render/RayTracing/DiffuseGI.h"

#include <array>
#include <string_view>

namespace RVX
{
    DiffuseGIFrameRecorder::DiffuseGIFrameRecorder(
        DiffuseGI* transport, DiffuseGIHistory* history) noexcept
        : m_transport(transport), m_history(history)
    {
    }

    void DiffuseGIFrameRecorder::BeginRecording() noexcept
    {
        m_recording = {};
    }

    bool DiffuseGIFrameRecorder::Record(RenderFeatureGraphBuilder& builder,
                                       const RenderPassRecordContext& context,
                                       RenderPipelineRecipe recipe,
                                       const LightingOutputs& lighting,
                                       RGTextureHandle& resolvedColor,
                                       std::string& failure,
                                       const SceneTextures* screenSurfaces)
    {
        resolvedColor = {};
        failure.clear();
        if (m_transport == nullptr || m_history == nullptr ||
            recipe != RenderPipelineRecipe::DeferredQuality)
        {
            failure = "Required diffuse GI composition is unavailable for this recipe";
            return false;
        }
        if (m_recording.recordedPassCount != 0 || !builder.IsValid() ||
            !context.MatchesTargetGraph(builder.GetGraph()) ||
            context.featureFrameIdentity != lighting.frameIdentity ||
            context.featureViewIdentity != lighting.viewIdentity)
        {
            failure = "Diffuse GI requires one recording with matching graph, frame and view inputs";
            return false;
        }

        RGTextureHandle irradiance;
        RGTextureHandle spatial;
        RGTextureHandle filtered;
        RGTextureHandle composite;
        const bool split = context.enableSplitPointLightGIHistory;
        if (!context.HasValidSceneGISampling())
        {
            failure = "Scene GI sampling requires an active one-sample diffuse beauty pass";
            return false;
        }
        if (context.sceneGISampling.screenTrace != (screenSurfaces != nullptr) ||
            (screenSurfaces && !MatchesSceneGIScreenSurfaces(builder, context, lighting, *screenSurfaces)))
        {
            failure = "Scene GI screen tracing requires matching deferred geometry and material slots";
            return false;
        }
        if (context.enableSceneGI &&
            (!MatchesSceneGIExposure(context, lighting) || !m_history->MatchesPreparedExposure(context)))
        {
            failure = "Scene GI requires the same frozen exposure producer for lighting and history";
            return false;
        }
        if (split && (!MatchesIncidentExposure(context, lighting) || !m_history->MatchesPreparedExposure(context)))
        {
            failure = "Separate GI requires identical graph exposure and producer metadata for both histories";
            return false;
        }
        RGTextureHandle pointIrradiance, pointSpatial, pointFiltered;
        const size_t firstPass = builder.GetGraph().GetRecordedPassCount();
        if (!m_transport->Record(builder, context, lighting, irradiance, failure,
                                 split ? &pointIrradiance : nullptr, screenSurfaces,
                                 m_history->SurfaceSourceSequence(context)) ||
            !m_transport->Filter(builder, context, lighting, irradiance, spatial, failure) ||
            (split && !m_transport->Filter(builder, context, lighting, pointIrradiance, pointSpatial, failure, true)))
        {
            return false;
        }

        RenderPassRecordContext historyContext = context;
        historyContext.view.colorTarget = spatial;
        if (!m_history->Record(builder, historyContext, lighting.frameIdentity,
                               lighting.viewIdentity, filtered, failure, pointSpatial,
                               split ? &pointFiltered : nullptr,
                               (split || context.enableSceneGI) ? m_transport->GetResourceContentRevision() : 0))
        {
            return false;
        }

        RGTextureHandle compositeInput = filtered;
        if (context.diffuseGIDiagnosticView == RenderDiffuseGIDiagnosticView::RawDiffuse)
        {
            compositeInput = irradiance;
        }
        else if (context.diffuseGIDiagnosticView == RenderDiffuseGIDiagnosticView::SpatialDiffuse)
        {
            compositeInput = spatial;
        }
        else if (m_history->IrradianceRecoveryEnabled() &&
                 !m_transport->FilterForDisplay(builder, context, lighting, filtered, m_history->CandidateAge(),
                                                compositeInput, failure))
        {
            return false;
        }
        if (!m_transport->Composite(builder, context, lighting, compositeInput, composite, failure, pointFiltered))
        {
            return false;
        }
        const size_t lastPass = builder.GetGraph().GetRecordedPassCount();
        if (context.sceneGISampling.shareReceivers &&
            (lastPass < firstPass + 3 || builder.GetGraph().GetRecordedPassName(firstPass) != "DiffuseGICounterClear" ||
             builder.GetGraph().GetRecordedPassName(firstPass + 1) != "DiffuseGIProbeSelection" ||
             builder.GetGraph().GetRecordedPassName(firstPass + 2) != "RayTracedDiffuseGI"))
        {
            failure = "Scene GI receiver sharing requires probe selection before tracing";
            return false;
        }
        if (context.sceneGISampling.gatherProbes)
        {
            constexpr std::array<std::string_view, 9> expected{
                "DiffuseGICounterClear", "DiffuseGIProbePlan8", "RayTracedDiffuseGI",
                "DiffuseGIProbeGather8", "DiffuseGISpatial1", "DiffuseGISpatial2",
                "DiffuseGITemporalResolve", "DiffuseGIReplacement", "DiffuseGIDiagnosticReadback"};
            if (lastPass != firstPass + expected.size())
            {
                failure = "Scene GI probe gathering requires exactly nine passes";
                return false;
            }
            for (size_t i = 0; i < expected.size(); ++i)
            {
                if (builder.GetGraph().GetRecordedPassName(firstPass + i) != expected[i])
                {
                    failure = "Scene GI probe gathering expected " + std::string(expected[i]) +
                              " at pass " + std::to_string(i);
                    return false;
                }
            }
        }
        if (!composite.IsValid() || lastPass <= firstPass)
        {
            failure = "Diffuse GI did not produce an HDR output and graph work";
            return false;
        }
        m_recording = {builder.GetGraphIdentity(), builder.GetRecordingGeneration(),
                       lighting.frameIdentity, lighting.viewIdentity, lastPass - firstPass,
                       BuiltinRenderFeatureIds::DiffuseGI};
        resolvedColor = composite;
        return true;
    }

    void DiffuseGIFrameRecorder::FinalizeGraphExecution(
        const RenderFeatureGraphExecutionEvidence& evidence) noexcept
    {
        if (m_history != nullptr && m_recording.recordedPassCount != 0)
        {
            m_history->FinalizeGraphExecution(m_recording.MatchesExecution(evidence));
        }
    }
}
