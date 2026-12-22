#include "Features/DiffuseGIHistory.h"
#include "Render/Lighting/LightingFramePlan.h"
#include "Render/RayTracing/DiffuseGI.h"

#include <cmath>

namespace RVX
{
namespace
{
    [[nodiscard]] bool IsFiniteMatrix(const Mat4& matrix) noexcept
    {
        for (uint32 column = 0; column < 4; ++column)
            for (uint32 row = 0; row < 4; ++row)
                if (!std::isfinite(matrix[column][row]))
                    return false;
        return true;
    }
}

DiffuseGIReprojection SelectDiffuseGIReprojection(
    const DiffuseGIHistoryFrame& committed,
    const DiffuseGIHistoryFrame& candidate,
    const PostProcessFrameInputs& inputs,
    const Mat4& inverseCurrentJitteredViewProjection) noexcept
{
    const RenderFrameIdentity earlier = committed.identity.previousFrame;
    const RenderFrameIdentity later = candidate.identity.previousFrame;
    RenderViewHistoryIdentity compatible = committed.identity;
    compatible.previousFrame = later;
    if (!inputs.HasHistory() || !committed.identity.IsValid() ||
        candidate.identity != inputs.historyIdentity || compatible != candidate.identity ||
        earlier.frameSequence != later.frameSequence - 1 ||
        earlier.sceneRevision != later.sceneRevision ||
        earlier.configurationRevision != later.configurationRevision ||
        committed.materialized != candidate.materialized ||
        committed.pointLight != candidate.pointLight ||
        committed.iblRevision != candidate.iblRevision ||
        committed.iblIntensity != candidate.iblIntensity)
    {
        return {};
    }
    if (candidate.viewProjection == committed.viewProjection)
    {
        return {.mode = DiffuseGIReprojection::Mode::StaticGrid};
    }

    // A camera-only change can safely reproject irradiance. Materialized
    // indirect radiance also contains a view-dependent specular estimate.
    if (candidate.materialized || !inputs.previousViewProjectionValid ||
        inputs.previousViewProjection != committed.jitteredViewProjection)
    {
        return {};
    }
    const Mat4 currentToPreviousClip =
        committed.jitteredViewProjection * inverseCurrentJitteredViewProjection;
    if (!IsFiniteMatrix(currentToPreviousClip))
    {
        return {};
    }
    return {
        .mode = DiffuseGIReprojection::Mode::CameraMotion,
        .currentClipToPreviousClip = currentToPreviousClip,
        .previousDepthProjection = committed.depthProjection,
    };
}

DiffuseGIHistory::DiffuseGIHistory()
{
    PostProcessSettings settings;
    settings.antiAliasingMode = RenderAntiAliasingMode::TAA;
    m_resolve.Configure(settings);
    TAAConfig config;
    config.sharpen = false;
    m_resolve.SetConfig(config);
}

void DiffuseGIHistory::SetResources(PipelineCache* cache, ResourceViewCache* views)
{
    m_resolve.SetResources(cache, views);
}

void DiffuseGIHistory::Prepare(RenderFrameIdentity frame, RenderViewIdentity view,
                                     const PostProcessFrameInputs& inputs)
{
    Abandon();
    m_frame = frame;
    m_view = view;
    m_inputs = inputs;
    m_recorded = false;
}

bool DiffuseGIHistory::Record(RenderFeatureGraphBuilder& builder,
                                    const RenderPassRecordContext& context,
                                    RenderFrameIdentity frame, RenderViewIdentity view,
                                    RGTextureHandle& output, std::string& failure)
{
    output = {};
    if (m_recorded || frame != m_frame || view != m_view ||
        !frame.IsValid() || !view.IsValid() || !m_inputs.historyIdentity.IsValid() ||
        m_inputs.historyIdentity.previousFrame != frame ||
        m_inputs.historyIdentity.view != view)
    {
        failure = "Diffuse irradiance history requires unique matching frozen frame/view inputs";
        return false;
    }
    const RHITextureDesc* source = builder.GetGraph().GetTextureDesc(context.view.colorTarget);
    if (!source)
    {
        failure = "Diffuse irradiance history has no current graph color source";
        return false;
    }
    PostProcessFrameInputs inputs = m_inputs;
    const Mat4& projection = context.view.projectionMatrix;
    m_candidate = {
        .identity = inputs.historyIdentity,
        .viewProjection = context.view.viewProjectionMatrix,
        .jitteredViewProjection = context.view.jitteredViewProjectionMatrix,
        .depthProjection = Vec4(projection[2][2], projection[3][2],
                                projection[2][3], projection[3][3]),
        .iblRevision = context.lightingPlan
            ? context.lightingPlan->GetIBLRequest().resourceRevision : 0,
        .iblIntensity = context.view.textureIBLIntensity,
        .materialized = context.litReflections,
    };
    if (context.pointBounceProbe)
    {
        m_candidate.pointLight = PointBounce::SelectLight(context);
        if (m_candidate.pointLight.lightId == 0)
        {
            failure = "Missing admitted light for the diffuse GI history";
            return false;
        }
    }
    inputs.sceneColor = context.view.colorTarget;
    inputs.depth = context.view.depthTarget;
    inputs.temporalLinearDepth = {};
    inputs.velocity = context.view.velocityTarget;
    inputs.reactiveMask = context.view.reactiveMaskTarget;
    // This is the prior-presented producer state, not the later histogram
    // candidate. Referencing the latter would introduce a graph cycle.
    inputs.exposureState = context.view.exposureState;
    inputs.exposureStateContentHash = context.view.exposureStateContentHash;
    inputs.deviceDepthProjection = m_candidate.depthProjection;
    const DiffuseGIReprojection reprojection = m_resolve.HasValidHistory()
        ? SelectDiffuseGIReprojection(m_committed, m_candidate, inputs,
                                     context.view.inverseJitteredViewProjectionMatrix)
        : DiffuseGIReprojection{};
    if (reprojection.mode == DiffuseGIReprojection::Mode::Disabled)
    {
        inputs.historyAvailable = false;
        inputs.historyResetReasons |= RenderHistoryResetReason::HistoryUnavailable;
    }
    RHITextureDesc desc = RHITextureDesc::RenderTarget(
        source->width, source->height, RHIFormat::RGBA16_FLOAT);
    desc.usage = desc.usage | RHITextureUsage::ShaderResource;
    desc.debugName = "DiffuseGITemporalColor";
    output = builder.CreateTexture(desc);
    if (!output.IsValid() ||
        !builder.AddGraphCallback("DiffuseGITemporalResolve", context,
            [this, inputs, output, reprojection](RenderGraph& graph)
            { m_resolve.AddDiffuseGIToGraph(graph, inputs, output, reprojection); }) ||
        !m_resolve.GetLastResolveStats().inputsReady)
    {
        failure = "Diffuse irradiance temporal resolve: " +
            m_resolve.GetLastResolveStats().fallbackReason;
        return false;
    }
    m_recorded = true;
    return true;
}

bool DiffuseGIHistory::RequiresCommit() const noexcept
{
    const auto& stats = m_resolve.GetLastResolveStats();
    return m_recorded && stats.historyCandidatePrepared && !stats.historyCommitted;
}
bool DiffuseGIHistory::CanCommit(const RenderViewHistoryIdentity& identity) const noexcept
{
    return !RequiresCommit() ||
        (m_graphExecutionAccepted && m_resolve.CanCommitHistoryAfterPresent(identity));
}
bool DiffuseGIHistory::Commit(const RenderViewHistoryIdentity& identity) noexcept
{
    if (!RequiresCommit()) return true;
    if (!CanCommit(identity) || !m_resolve.CommitHistoryAfterPresent(identity)) return false;
    m_committed = m_candidate;
    m_presentedStats = m_resolve.GetLastResolveStats();
    if(m_transport) m_transport->NotifyPresented(identity.previousFrame.frameSequence);
    return true;
}
void DiffuseGIHistory::Abandon() noexcept
{
    m_graphExecutionAccepted = false;
    if(m_transport) m_transport->AbandonPresentedCandidate(m_frame.frameSequence);
    m_resolve.AbandonPendingHistory();
}
void DiffuseGIHistory::Shutdown()
{
    m_resolve.Shutdown();
    m_recorded = false;
    m_graphExecutionAccepted = false;
    m_inputs = {};
    m_candidate = {};
    m_committed = {};
    m_presentedStats = {};
}
}
