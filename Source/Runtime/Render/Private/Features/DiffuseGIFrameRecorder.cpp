#include "Features/DiffuseGIFrameRecorder.h"

#include "Features/DiffuseGIHistory.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Features/RenderGraphBlackboard.h"
#include "Render/RayTracing/DiffuseGI.h"

namespace RVX
{
    bool DiffuseGIFrameRecording::MatchesExecution(
        const RenderFeatureGraphExecutionEvidence& evidence) const noexcept
    {
        return recordedPassCount != 0 &&
            evidence.featureId == BuiltinRenderFeatureIds::ReflectionResolve &&
            evidence.graphIdentity == graphIdentity &&
            evidence.recordingGeneration == recordingGeneration &&
            evidence.frameIdentity == frameIdentity &&
            evidence.viewIdentity == viewIdentity &&
            evidence.executedGraphPassCount >= recordedPassCount &&
            evidence.HasExactExecution();
    }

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
                                       std::string& failure)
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
        const size_t firstPass = builder.GetGraph().GetRecordedPassCount();
        if (!m_transport->Record(builder, context, lighting, irradiance, failure) ||
            !m_transport->Filter(builder, context, lighting, irradiance, spatial, failure))
        {
            return false;
        }

        RenderPassRecordContext historyContext = context;
        historyContext.view.colorTarget = spatial;
        if (!m_history->Record(builder, historyContext, lighting.frameIdentity,
                               lighting.viewIdentity, filtered, failure))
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
        if (!m_transport->Composite(builder, context, lighting, compositeInput, composite, failure))
        {
            return false;
        }
        const size_t lastPass = builder.GetGraph().GetRecordedPassCount();
        if (!composite.IsValid() || lastPass <= firstPass)
        {
            failure = "Diffuse GI did not produce an HDR output and graph work";
            return false;
        }
        m_recording = {builder.GetGraphIdentity(), builder.GetRecordingGeneration(),
                       lighting.frameIdentity, lighting.viewIdentity, lastPass - firstPass};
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
