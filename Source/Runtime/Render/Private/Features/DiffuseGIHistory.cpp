#include "Features/DiffuseGIHistory.h"
#include "RayTracing/IrradianceRecovery.h"
#include "Render/Features/RenderGraphBlackboard.h"
#include "Render/Lighting/LightingFramePlan.h"
#include "Render/RayTracing/DiffuseGI.h"
#include "RenderContracts/TemporalJitter.h"

#include <algorithm>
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

    [[nodiscard]] bool MatchesSceneReceipt(const DiffuseGIHistoryFrame& frame) noexcept
    {
        const auto& receipt = frame.sceneReceipt;
        const auto& previousFrame = frame.identity.previousFrame;
        // The receipt is staged during graph construction. Its values only
        // become the next baseline when this history owner commits on Present.
        return receipt.IsStructurallyValid() &&
               receipt.completedPresentedFrameSequence == previousFrame.frameSequence &&
               receipt.requiredSceneRevision == previousFrame.sceneRevision &&
               receipt.appliedSceneRevision == previousFrame.sceneRevision;
    }

    [[nodiscard]] bool HasFixedReceivers(const RenderPassRecordContext& context) noexcept
    {
        if (!context.renderScene || !context.frameSnapshot ||
            context.frameSnapshot->identity != context.identity ||
            context.renderScene->GetAcceptedHeader().sequence != context.identity.frameSequence ||
            context.view.exposureStateMode != RenderExposureMode::ManualEV100 ||
            context.view.exposureStateConfigurationHash == 0 ||
            (context.deformationResources && context.deformationResources->GetMatrixCount() != 0))
            return false;

        const auto& features = context.renderScene->GetFeatures();
        if (!features.metadata.complete || features.metadata.skippedProviderCount != 0 ||
            !features.particles.items.empty() || !features.water.items.empty() ||
            !features.terrain.items.empty() || !features.landscape.empty() ||
            !features.vegetation.empty() || !features.rivers.empty())
            return false;
        const auto& objects = context.frameSnapshot->scene.GetObjects();
        // Legacy wind weights can animate ordinary masked mesh components
        // even when there is no vegetation feature provider for the view.
        const bool windReceiver = context.view.HasVegetationWind() &&
            std::any_of(context.frameSnapshot->maskedDrawItems.begin(),
                        context.frameSnapshot->maskedDrawItems.end(),
                [](const RenderDrawItem& item) { return item.packet.pipelineKey.requiresUV1; });
        return !windReceiver &&
               std::none_of(objects.begin(), objects.end(),
                   [](const RenderObject& object) { return object.HasSkinningData(); });
    }

    [[nodiscard]] bool SameEnvironmentRange(const RHISubresourceRange& a,
                                            const RHISubresourceRange& b) noexcept
    {
        return a.baseMipLevel == b.baseMipLevel && a.mipLevelCount == b.mipLevelCount &&
               a.baseArrayLayer == b.baseArrayLayer && a.arrayLayerCount == b.arrayLayerCount &&
               a.aspect == b.aspect;
    }

    [[nodiscard]] bool HasSceneGIIdentity(const DiffuseGIHistoryFrame& frame) noexcept
    {
        for (uint32 axis = 0; axis < 4; ++axis)
            if (!std::isfinite(frame.depthProjection[axis]) ||
                (axis < 3 && !std::isfinite(frame.cameraPosition[axis])))
                return false;
        const auto& sampling = frame.sceneSampling;
        return frame.sceneGI && frame.sceneLights.contentKey != 0 && frame.sceneStructureHash != 0 &&
               sampling.version == RenderSceneGISamplingSettings::VersionForFlags(sampling.flags) &&
               RenderSceneGISamplingSettings::ValidCacheModes(sampling.flags, sampling.surfaceMode,
                                                             sampling.radianceMode, sampling.adaptiveMode) &&
               sampling.samples >= 1u && sampling.samples <= 8u &&
               (!sampling.flags || (!frame.materialized && sampling.samples == 1u)) &&
               !frame.splitPointLight && !frame.pointLights.enabled && !frame.pointLight.lightId &&
               MatchesSceneReceipt(frame) && frame.resourceRevision != 0 &&
               frame.iblRevision != 0 && std::isfinite(frame.iblIntensity) && frame.iblIntensity >= 0.0f &&
               frame.environmentTexture.IsValid() && frame.environmentRange.mipLevelCount &&
               frame.environmentRange.arrayLayerCount && frame.exposureConfigurationHash != 0 &&
               IsValidRenderExposureMode(frame.exposureMode) &&
               IsFiniteMatrix(frame.viewProjection) && IsFiniteMatrix(frame.jitteredViewProjection);
    }

    [[nodiscard]] bool SameSceneGIInputs(const DiffuseGIHistoryFrame& committed,
                                         const DiffuseGIHistoryFrame& candidate,
                                         const PostProcessFrameInputs& inputs) noexcept
    {
        // Frame-local graph handles, lighting plan IDs and TLAS preparation
        // generations change even when the incident-light field is unchanged.
        // Compare the selected values and retained content instead. TAA handles
        // the exposure ratio, so the exposure producer's value can also change.
        return committed.qualifiedPresentation && HasSceneGIIdentity(committed) && HasSceneGIIdentity(candidate) &&
               candidate.sceneLights == committed.sceneLights &&
               candidate.sceneSampling == committed.sceneSampling &&
               candidate.resourceRevision == committed.resourceRevision &&
               candidate.sceneStructureHash == committed.sceneStructureHash &&
               candidate.sceneReceipt.databaseInstanceId == committed.sceneReceipt.databaseInstanceId &&
               candidate.sceneReceipt.baseSceneRevision == committed.sceneReceipt.appliedSceneRevision &&
               candidate.sceneReceipt.databaseTransition == RenderSceneDatabaseTransition::None &&
               (!candidate.materialized || candidate.cameraPosition == committed.cameraPosition) &&
               candidate.environmentTexture == committed.environmentTexture &&
               SameEnvironmentRange(candidate.environmentRange, committed.environmentRange) &&
               candidate.exposureConfigurationHash == committed.exposureConfigurationHash &&
               candidate.exposureMode == committed.exposureMode &&
               inputs.previousViewProjectionValid && inputs.previousViewProjection == committed.jitteredViewProjection;
    }

    [[nodiscard]] bool ChangedOnlyPointPositions(const PointLightGI::Snapshot& a,
                                                 const PointLightGI::Snapshot& b) noexcept
    {
        if (!a.enabled || !b.enabled || a.count == 0 || a.count != b.count ||
            a.count > PointLightGI::RVX_MAX_LIGHTS || a.ids != b.ids ||
            a.colorCandela != b.colorCandela)
            return false;
        bool moved = false;
        for (uint32 i = 0; i < a.count; ++i)
        {
            if (a.positionRange[i].w != b.positionRange[i].w)
                return false;
            moved = moved || a.positionRange[i] != b.positionRange[i];
        }
        return moved;
    }
}

bool MatchesSceneGIExposure(const RenderPassRecordContext& context, const LightingOutputs& lighting) noexcept
{
    const auto& view = context.view;
    const auto& state = lighting.exposureState;
    const auto& metadata = lighting.exposureStateMetadata;
    return state.IsValid() && view.exposureState.IsValid() && state.index == view.exposureState.index &&
           !state.hasRange && !view.exposureState.hasRange && context.identity.graphIdentity != 0 &&
           context.identity.graphRecordingGeneration != 0 && HasCurrentGraphProvenance(state, context.identity) &&
           HasCurrentGraphProvenance(view.exposureState, context.identity) && metadata.IsValid() &&
           metadata.schemaVersion == view.exposureStateSchemaVersion && metadata.stride == view.exposureStateStride &&
           metadata.mode == view.exposureStateMode && metadata.configurationHash == view.exposureStateConfigurationHash &&
           lighting.exposureStateContentHash != 0 && lighting.exposureStateContentHash == view.exposureStateContentHash;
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
        committed.splitPointLight || candidate.splitPointLight ||
        committed.sceneGI != candidate.sceneGI ||
        (candidate.sceneGI && !SameSceneGIInputs(committed, candidate, inputs)) ||
        committed.materialized != candidate.materialized ||
        committed.pointLight != candidate.pointLight ||
        committed.pointLights != candidate.pointLights ||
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
    // With a close near plane, cancellation in the float inverse and
    // product can move linearized depth past the rejection threshold for
    // an entire room. Form the relative transform once per moving view
    // from the original matrices, then narrow only the final GPU constant.
    if (!IsFiniteMatrix(inverseCurrentJitteredViewProjection) ||
        !IsFiniteMatrix(candidate.jitteredViewProjection) ||
        !IsFiniteMatrix(committed.jitteredViewProjection))
        return {};
    const glm::dmat4 current(candidate.jitteredViewProjection);
    const double determinant = glm::determinant(current);
    if (!std::isfinite(determinant) || determinant == 0.0)
        return {};
    const Mat4 currentToPreviousClip =
        Mat4(glm::dmat4(committed.jitteredViewProjection) * glm::inverse(current));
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

SplitDiffuseGIReprojection SelectSplitDiffuseGIReprojection(
    const DiffuseGIHistoryFrame& committed,
    const DiffuseGIHistoryFrame& candidate,
    const PostProcessFrameInputs& inputs) noexcept
{
    const auto& previous = committed.identity.previousFrame;
    const auto& current = candidate.identity.previousFrame;
    auto compatible = committed.identity;
    compatible.previousFrame = current;
    if (!inputs.HasHistory() || candidate.identity != inputs.historyIdentity ||
        !committed.identity.IsValid() || compatible != candidate.identity ||
        current.frameSequence <= previous.frameSequence ||
        current.frameSequence - previous.frameSequence != 1 ||
        current.configurationRevision != previous.configurationRevision ||
        committed.sceneGI || candidate.sceneGI || !committed.splitPointLight || !candidate.splitPointLight ||
        !committed.pointLights.enabled || !candidate.pointLights.enabled ||
        committed.materialized || candidate.materialized ||
        !committed.fixedReceiverInputs || !candidate.fixedReceiverInputs ||
        !MatchesSceneReceipt(committed) || !MatchesSceneReceipt(candidate) ||
        candidate.sceneReceipt.databaseInstanceId != committed.sceneReceipt.databaseInstanceId ||
        candidate.sceneReceipt.baseSceneRevision != committed.sceneReceipt.appliedSceneRevision ||
        candidate.sceneReceipt.realizationMode == RenderSceneRealizationMode::FullRebuild ||
        candidate.resourceRevision == 0 || candidate.resourceRevision != committed.resourceRevision ||
        candidate.iblRevision == 0 || candidate.iblRevision != committed.iblRevision ||
        !std::isfinite(candidate.iblIntensity) || candidate.iblIntensity != committed.iblIntensity ||
        !candidate.environmentTexture.IsValid() || candidate.environmentTexture != committed.environmentTexture ||
        !SameEnvironmentRange(candidate.environmentRange, committed.environmentRange) ||
        candidate.exposureConfigurationHash == 0 ||
        candidate.exposureConfigurationHash != committed.exposureConfigurationHash ||
        !IsFiniteMatrix(candidate.viewProjection) || candidate.viewProjection != committed.viewProjection ||
        candidate.depthProjection != committed.depthProjection ||
        candidate.cameraPosition != committed.cameraPosition ||
        !inputs.previousViewProjectionValid || inputs.previousViewProjection != committed.jitteredViewProjection)
        return {};
    for (uint32 axis = 0; axis < 4; ++axis)
        if (!std::isfinite(candidate.depthProjection[axis]) ||
            (axis < 3 && !std::isfinite(candidate.cameraPosition[axis])))
            return {};

    const DiffuseGIReprojection stationary{.mode = DiffuseGIReprojection::Mode::StaticGrid};
    if (candidate.sceneReceipt.databaseTransition == RenderSceneDatabaseTransition::None)
    {
        return committed.pointLights == candidate.pointLights
            ? SplitDiffuseGIReprojection{stationary, stationary}
            : SplitDiffuseGIReprojection{};
    }
    auto otherChanges = candidate.sceneReceipt.mutations;
    const auto lightChanges = otherChanges.lights;
    otherChanges.lights = {};
    if (candidate.sceneReceipt.databaseTransition != RenderSceneDatabaseTransition::Incremental ||
        lightChanges.upsertCount == 0 || lightChanges.removeCount != 0 || !otherChanges.Empty() ||
        !ChangedOnlyPointPositions(committed.pointLights, candidate.pointLights))
        return {};
    return {.environment = stationary};
}

DiffuseGIHistory::DiffuseGIHistory()
{
    PostProcessSettings settings;
    settings.antiAliasingMode = RenderAntiAliasingMode::TAA;
    m_resolve.Configure(settings);
    m_environmentResolve.Configure(settings);
    TAAConfig config;
    config.sharpen = false;
    m_resolve.SetConfig(config);
    m_environmentResolve.SetConfig(config);
}

void DiffuseGIHistory::SetResources(PipelineCache* cache, ResourceViewCache* views)
{
    m_resolve.SetResources(cache, views);
    m_environmentResolve.SetResources(cache, views);
}

void DiffuseGIHistory::Prepare(RenderFrameIdentity frame, RenderViewIdentity view,
                                     const PostProcessFrameInputs& inputs)
{
    Abandon();
    m_frame = frame;
    m_view = view;
    m_inputs = inputs;
    m_recordAttempted = false;
    m_recorded = false;
    m_committedRecording = false;
    // Keep both diagnostics on the last successful Present until the pair
    // commits. A new recording may still fail or be abandoned.
}

bool DiffuseGIHistory::MatchesPreparedExposure(const RenderPassRecordContext& context) const noexcept
{
    const auto& source = m_inputs.exposureState;
    const auto& target = context.view.exposureState;
    return source.IsValid() && target.IsValid() && source.index == target.index &&
        !source.hasRange && !target.hasRange &&
        HasCurrentGraphProvenance(source, context.identity) &&
        HasCurrentGraphProvenance(target, context.identity) &&
        m_inputs.exposureStateContentHash != 0 &&
        m_inputs.exposureStateContentHash == context.view.exposureStateContentHash;
}

uint64 DiffuseGIHistory::SurfaceSourceSequence(const RenderPassRecordContext& context) const noexcept
{
    // An adaptive guide is only useful for the immediately preceding resolve.
    // The guide owner additionally matches current light and geometry contents.
    if (context.sceneGISampling.adaptiveMode != RenderSceneGIAdaptiveMode::Disabled &&
        (!m_resolve.HasValidHistory() || !m_transport ||
         m_transport->GetResourceContentRevision() != m_committed.resourceRevision))
        return 0;
    return PreparedSourceSequence(context);
}

uint64 DiffuseGIHistory::PreparedSourceSequence(const RenderPassRecordContext& context) const noexcept
{
    // Called between Prepare and Record. Only a prior successful history
    // commit can anchor the chain. The transport separately checks completion,
    // generation and the exact geometry of the table available at record time.
    using Mode = RenderSceneGICacheMode;
    const auto& sampling = context.sceneGISampling;
    const auto mode = sampling.CacheMode();
    const bool adaptive = sampling.adaptiveMode != RenderSceneGIAdaptiveMode::Disabled;
    const auto& current = m_inputs.historyIdentity;
    const auto& prior = m_committed.identity;
    const auto& previous = prior.previousFrame;
    const auto& view = context.view;
    if (m_recordAttempted || m_recorded || m_committedRecording ||
        !sampling.HasValidCacheModes() || (!adaptive && mode == Mode::Disabled) ||
        mode == Mode::Source || !context.HasValidSceneGISampling() ||
        !m_inputs.HasHistory() || !prior.IsValid() || !m_committed.qualifiedPresentation ||
        !HasSceneGIIdentity(m_committed) || m_committed.sceneSampling != SceneGISamplingIdentity::From(context) ||
        !m_presentedStats.executed || !m_presentedStats.historyCommitted || m_presentedStats.historyAbandoned ||
        m_presentedStats.historyIdentity != prior)
        return 0;

    auto expected = prior;
    expected.previousFrame = m_frame;
    if (current != expected || current.view != m_view ||
        previous.frameSequence >= m_frame.frameSequence || m_frame.frameSequence - previous.frameSequence > 8u ||
        previous.configurationRevision != m_frame.configurationRevision ||
        context.featureFrameIdentity != m_frame || context.featureViewIdentity != m_view ||
        context.identity.frameSequence != m_frame.frameSequence || !context.identity.IsValid() ||
        !context.identity.Matches(*context.identity.graph) ||
        m_inputs.frameIndex != m_frame.frameSequence || view.frameNumber != m_frame.frameSequence ||
        current.extent != RenderOutputExtent{view.viewportWidth, view.viewportHeight} ||
        view.resetTemporalHistory || !view.previousViewProjectionValid ||
        !m_inputs.currentViewProjectionValid || !m_inputs.previousViewProjectionValid ||
        m_inputs.currentViewProjection != view.jitteredViewProjectionMatrix ||
        m_inputs.previousViewProjection != view.previousJitteredViewProjectionMatrix ||
        m_inputs.previousViewProjection != m_committed.jitteredViewProjection ||
        !IsFiniteMatrix(m_inputs.currentViewProjection) || !MatchesPreparedExposure(context))
        return 0;
    if (adaptive)
    {
        if (m_frame.frameSequence - previous.frameSequence != 1u ||
            previous.sceneRevision != m_frame.sceneRevision ||
            m_committed.sceneStructureHash != context.rayTracingScene.structuralHash ||
            m_committed.exposureConfigurationHash != view.exposureStateConfigurationHash ||
            m_committed.exposureMode != view.exposureStateMode ||
            !IsValidRenderTemporalJitter(view.currentTemporalJitter) ||
            !IsValidRenderTemporalJitter(view.previousTemporalJitter) ||
            view.currentTemporalJitter.extent != current.extent ||
            view.previousTemporalJitter.extent != prior.extent ||
            !IsFiniteMatrix(view.inverseJitteredViewProjectionMatrix))
            return 0;
        const glm::dmat4 projection(view.jitteredViewProjectionMatrix);
        const double determinant = glm::determinant(projection);
        if (!std::isfinite(determinant) || determinant == 0.0 ||
            !IsFiniteMatrix(Mat4(glm::dmat4(m_committed.jitteredViewProjection) * glm::inverse(projection))))
            return 0;
    }
    return previous.frameSequence;
}

bool DiffuseGIHistory::Record(RenderFeatureGraphBuilder& builder,
                                    const RenderPassRecordContext& context,
                                    RenderFrameIdentity frame, RenderViewIdentity view,
                                    RGTextureHandle& output, std::string& failure,
                                    RGTextureHandle pointInput, RGTextureHandle* pointOutput,
                                    uint64 resourceRevision)
{
    output = {};
    if (pointOutput)
        *pointOutput = {};
    const bool split = context.enableSplitPointLightGIHistory;
    const bool duplicate = m_recordAttempted || m_recorded;
    m_recordAttempted = true;
    m_recorded = false;
    m_committedRecording = false;
    m_graphExecutionAccepted = false;
    if (duplicate || frame != m_frame || view != m_view ||
        !frame.IsValid() || !view.IsValid() || !m_inputs.historyIdentity.IsValid() ||
        m_inputs.historyIdentity.previousFrame != frame ||
        m_inputs.historyIdentity.view != view)
    {
        failure = "Diffuse irradiance history requires unique matching frozen frame/view inputs";
        return false;
    }
    if (!context.HasValidSceneGISampling() || !context.sceneGISampling.HasValidCacheModes())
    {
        failure = "Scene GI history cannot consume sampling settings from another transport domain";
        return false;
    }
    if ((split || context.enableSceneGI) && !MatchesPreparedExposure(context))
    {
        failure = "GI cannot replace a mismatched prepared exposure";
        return false;
    }
    if (split != pointInput.IsValid() || split != (pointOutput != nullptr) ||
        (split && (pointOutput == &output || pointInput.index == context.view.colorTarget.index ||
                   context.litReflections || context.pointBounceProbe)))
    {
        failure = "Diffuse irradiance history requires distinct paired inputs and outputs";
        return false;
    }
    const RHITextureDesc* source = builder.GetGraph().GetTextureDesc(context.view.colorTarget);
    const auto* pointSource = split ? builder.GetGraph().GetTextureDesc(pointInput) : nullptr;
    if (!source || (split && (!pointSource || pointSource->width != source->width ||
                              pointSource->height != source->height)))
    {
        failure = "Diffuse irradiance history has no current graph color source";
        return false;
    }
    // Creating graph textures can grow its resource table.
    const auto width = source->width;
    const auto height = source->height;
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
    if (!PointLightGI::Select(context, m_candidate.pointLights))
    {
        failure = "Missing or incompatible point light set for diffuse GI history";
        return false;
    }
    if (split)
    {
        if (!m_candidate.pointLights.enabled)
        {
            failure = "Split diffuse irradiance history requires admitted point-light transport";
            return false;
        }
        m_candidate.splitPointLight = true;
        m_candidate.fixedReceiverInputs = HasFixedReceivers(context);
    }
    if (split || context.enableSceneGI)
    {
        m_candidate.resourceRevision = resourceRevision;
        m_candidate.cameraPosition = context.view.cameraPosition;
        m_candidate.exposureConfigurationHash = context.view.exposureStateConfigurationHash;
        if (context.renderScene)
            m_candidate.sceneReceipt = context.renderScene->GetPendingPresentedSceneReceipt();
        if (context.lightingResources)
        {
            const auto& environment = context.lightingResources->environmentIBLPrefilteredView;
            if (environment && environment->GetTexture())
            {
                m_candidate.environmentTexture = environment->GetTexture()->GetResourceInstanceId();
                m_candidate.environmentRange = environment->GetSubresourceRange();
            }
        }
    }
    if (context.enableSceneGI)
    {
        m_candidate.sceneGI = true;
        m_candidate.sceneSampling = SceneGISamplingIdentity::From(context);
        m_candidate.sceneStructureHash = context.rayTracingScene.structuralHash;
        m_candidate.exposureMode = context.view.exposureStateMode;
        if (!SceneGILights::Select(context, m_candidate.sceneLights, failure))
            return false;
        if (context.featureFrameIdentity != frame || context.featureViewIdentity != view ||
            !context.rayTracingScene.IsCompatibleWith(context.identity) ||
            !HasSceneGIIdentity(m_candidate))
        {
            failure = "Scene GI history requires current scene, geometry, resource, exposure and environment evidence";
            return false;
        }
    }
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
    const auto recordResolve = [&](TAA& resolve, PostProcessFrameInputs resolveInputs,
                                   DiffuseGIReprojection reprojection, bool environment,
                                   RGTextureHandle& resolved)
    {
        if (reprojection.mode == DiffuseGIReprojection::Mode::Disabled || !resolve.HasValidHistory())
        {
            reprojection = {};
            resolveInputs.historyAvailable = false;
            resolveInputs.historyResetReasons |= RenderHistoryResetReason::HistoryUnavailable;
        }
        RHITextureDesc desc = RHITextureDesc::RenderTarget(
            width, height, RHIFormat::RGBA16_FLOAT);
        desc.usage = desc.usage | RHITextureUsage::ShaderResource;
        desc.debugName = environment ? "DiffuseGIEnvironmentColor" : "DiffuseGITemporalColor";
        const auto target = builder.CreateTexture(desc, RenderWorkClass::Lighting);
        if (!target.IsValid() ||
            !builder.AddGraphCallback(environment ? "DiffuseGIEnvironmentResolve" : "DiffuseGITemporalResolve",
                context, [&resolve, resolveInputs, target, reprojection, environment](RenderGraph& graph)
                { resolve.AddDiffuseGIToGraph(graph, resolveInputs, target, reprojection, environment); }) ||
            !resolve.GetLastResolveStats().inputsReady)
        {
            failure = "Diffuse irradiance temporal resolve: " + resolve.GetLastResolveStats().fallbackReason;
            return false;
        }
        resolved = target;
        return true;
    };
    RGTextureHandle resolved;
    if (split)
    {
        const auto reprojection = SelectSplitDiffuseGIReprojection(m_committed, m_candidate, inputs);
        auto pointInputs = inputs;
        pointInputs.sceneColor = pointInput;
        RGTextureHandle point;
        if (!recordResolve(m_environmentResolve, inputs, reprojection.environment, true, resolved) ||
            !recordResolve(m_resolve, pointInputs, reprojection.pointLight, false, point))
            return false;
        *pointOutput = point;
    }
    else
    {
        const auto reprojection = SelectDiffuseGIReprojection(m_committed, m_candidate, inputs,
                                                             context.view.inverseJitteredViewProjectionMatrix);
        if (!recordResolve(m_resolve, inputs, reprojection, false, resolved))
            return false;
    }
    // The resolve has already decided whether the submitted history is
    // usable, including format and depth domain. Commit advances this age
    // only after the matching graph, view and presentation all succeed.
    m_candidate.irradianceAge = IrradianceRecovery::NextAge(
        m_committed.irradianceAge, m_resolve.GetLastResolveStats().historyAvailableBefore);
    output = resolved;
    m_recorded = true;
    return true;
}

bool DiffuseGIHistory::RequiresCommit() const noexcept
{
    // A failed attempt also participates in the view preflight. Until it
    // is abandoned it must block siblings from publishing their histories.
    return (m_recordAttempted || m_recorded) && !m_committedRecording;
}
bool DiffuseGIHistory::CanCommit(const RenderViewHistoryIdentity& identity) const noexcept
{
    return !RequiresCommit() ||
        (m_graphExecutionAccepted && WasExecuted() &&
         (!m_candidate.sceneGI || (m_candidate.identity == identity && HasSceneGIIdentity(m_candidate))) &&
         m_resolve.CanCommitHistoryAfterPresent(identity) &&
         (!m_candidate.splitPointLight || m_environmentResolve.CanCommitHistoryAfterPresent(identity)));
}
bool DiffuseGIHistory::Commit(const RenderViewHistoryIdentity& identity) noexcept
{
    if (!RequiresCommit()) return true;
    if (!CanCommit(identity)) return false;
    // Both candidates have passed a side-effect-free preflight on this owner
    // thread. Promotion cannot invalidate the other resolver's candidate.
    if (!m_resolve.CommitHistoryAfterPresent(identity) ||
        (m_candidate.splitPointLight && !m_environmentResolve.CommitHistoryAfterPresent(identity)))
        return false;
    m_committed = m_candidate;
    m_committed.qualifiedPresentation = true;
    m_committedRecording = true;
    m_presentedStats = m_resolve.GetLastResolveStats();
    m_presentedEnvironmentStats = m_candidate.splitPointLight
        ? m_environmentResolve.GetLastResolveStats() : TAAResolveStats{};
    if(m_transport) m_transport->NotifyPresented(identity.previousFrame.frameSequence);
    return true;
}
void DiffuseGIHistory::Abandon() noexcept
{
    m_graphExecutionAccepted = false;
    if (m_transport && m_frame.IsValid() && !m_committedRecording)
        m_transport->AbandonPresentedCandidate(m_frame.frameSequence);
    m_resolve.AbandonPendingHistory();
    m_environmentResolve.AbandonPendingHistory();
    m_recordAttempted = false;
    m_recorded = false;
    m_committedRecording = false;
    m_frame = {};
    m_view = {};
    m_inputs = {};
    m_candidate = {};
}
void DiffuseGIHistory::Shutdown()
{
    m_recoverIrradiance = false;
    ReleaseResources();
}

void DiffuseGIHistory::ReleaseResources()
{
    m_resolve.Shutdown();
    m_environmentResolve.Shutdown();
    m_recordAttempted = false;
    m_recorded = false;
    m_committedRecording = false;
    m_graphExecutionAccepted = false;
    m_inputs = {};
    m_candidate = {};
    m_committed = {};
    m_presentedStats = {};
    m_presentedEnvironmentStats = {};
}
}
