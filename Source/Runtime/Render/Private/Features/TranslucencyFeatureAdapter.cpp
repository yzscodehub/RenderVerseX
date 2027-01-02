#include "Features/TransparentDrawQueue.h"
#include "Features/TranslucencyFeatureAdapter.h"

#include "Features/DefaultRenderPassBundle.h"

#include "Render/PipelineCache.h"
#include "Render/Passes/TransparentPass.h"
#include "Render/Renderer/RenderDrawItem.h"
#include "Render/Translucency/TranslucencyRoute.h"
#include "RHI/RHIRenderPass.h"

#include <memory>
#include <utility>

namespace RVX
{
namespace
{
    [[nodiscard]] TransparentPass* FindTransparentPass(
        DefaultRenderPassBundle& bundle) noexcept
    {
        return bundle.FindPass<TransparentPass>();
    }

    [[nodiscard]] bool HasGraphicsCapability(
        RenderFeatureCapabilityMask capabilities) noexcept
    {
        return (capabilities &
                ToMask(RenderFeatureCapability::Graphics)) != 0;
    }

    [[nodiscard]] bool UsesRasterTranslucency(
        const RenderFeatureContext& context) noexcept
    {
        return IsPresentableRasterRecipe(context.pipeline.recipe) &&
               context.resolvedRecipe == context.pipeline.recipe;
    }
} // namespace

TranslucencyFeatureAdapter::TranslucencyFeatureAdapter(
    DefaultRenderPassBundle* passBundle,
    PipelineCache* pipelineCache) noexcept
    : m_passBundle(passBundle)
    , m_pipelineCache(pipelineCache)
{
}

void TranslucencyFeatureAdapter::SetRecordContext(
    RenderPassRecordContext context)
{
    m_recordContext = std::move(context);
    m_hasRecordContext = true;
    m_preparedContext = {};
    m_lastPassChainStats = {};
    m_lastReceipt = {};
    m_readiness = {};
}

RenderFeatureDescriptor TranslucencyFeatureAdapter::Describe() const
{
    RenderFeatureDescriptor descriptor;
    descriptor.featureId = BuiltinRenderFeatureIds::Translucency;
    descriptor.schemaVersion = 1;
    descriptor.name = "Translucency";
    descriptor.phase = RenderFeaturePhase::Translucency;
    descriptor.consumedResources = {
        {RenderBlackboardResourceId::SceneDepthSnapshot,
         SceneDepthSnapshot::SchemaVersion},
        {RenderBlackboardResourceId::PreTranslucencyOutputs,
         PreTranslucencyOutputs::SchemaVersion}};
    descriptor.producedResources = {
        {RenderBlackboardResourceId::TranslucencyOutputs,
         TranslucencyOutputs::SchemaVersion}};
    descriptor.requiredCapabilities =
        ToMask(RenderFeatureCapability::Graphics);
    descriptor.requiredRecipes =
        ToMask(RenderPipelineRecipe::ForwardStandard) |
        ToMask(RenderPipelineRecipe::DeferredQuality) |
        ToMask(RenderPipelineRecipe::HybridRayTracing);
    descriptor.qualityTiers = RVX_ALL_RENDER_QUALITY_TIERS;
    descriptor.fallbackPolicy = RenderFeatureFallbackPolicy::None;
    descriptor.shaderPipelineFamily = "TranslucencyComposition";
    // A frame with nothing transparent still publishes the
    // typed HDR/depth contract unchanged. The registry must distinguish that
    // legitimate data-only result from an unrecorded GPU feature.
    descriptor.allowsDataOnlyCompletion = true;
    return descriptor;
}

void TranslucencyFeatureAdapter::Prepare(
    const RenderFeatureContext& context)
{
    m_preparedContext = context;
    m_readiness = {};
    m_readiness.compiled = true;
    m_readiness.hardwareSupported =
        HasGraphicsCapability(context.hardwareCapabilities);
    m_readiness.implementationSupported = UsesRasterTranslucency(context);
    const bool hasValidLightingPlan = HasValidLightingPlan(context);
    const std::string problem = CountDraws();
    m_readiness.pipelineReady = m_passBundle != nullptr && problem.empty();
    m_readiness.inputsReady = HasMatchingRecordContext(context) &&
        hasValidLightingPlan && m_readiness.pipelineReady;
    if (!m_readiness.hardwareSupported)
    {
        m_readiness.diagnostic = "Graphics capability is unavailable";
    }
    else if (!m_readiness.implementationSupported)
    {
        m_readiness.diagnostic =
            "Translucency requires a resolved presentable raster recipe";
    }
    else if (!hasValidLightingPlan)
    {
        m_readiness.diagnostic =
            "Translucency requires the current LightingFramePlan";
    }
    else if (!m_readiness.pipelineReady)
    {
        m_readiness.diagnostic = problem.empty() ? "Translucency pass registry is unavailable" : problem;
    }
    else if (!HasMatchingRecordContext(context))
    {
        m_readiness.diagnostic =
            "Translucency record context is absent, stale, or mismatched";
    }
}

RenderFeatureReadiness TranslucencyFeatureAdapter::ResolveReadiness() const
{
    return m_readiness;
}

void TranslucencyFeatureAdapter::AddPasses(
    RenderFeatureGraphBuilder& builder,
    RenderGraphBlackboard& blackboard)
{
    const TranslucencyFeaturePassChainStats planStats =
        m_lastPassChainStats;
    m_lastPassChainStats = {};
    m_lastPassChainStats.frameSequence = planStats.frameSequence;
    m_lastPassChainStats.sortedEntryCount = planStats.sortedEntryCount;
    m_lastPassChainStats.additiveEntryCount = planStats.additiveEntryCount;
    m_lastReceipt = {};
    m_readiness.executed = false;
    if (!m_readiness.IsReadyToExecute())
    {
        return;
    }
    if (!builder.IsValid() ||
        !m_recordContext.MatchesTargetGraph(builder.GetGraph()) ||
        m_recordContext.results == nullptr)
    {
        SetCompositionFailure(
            "Translucency record context does not match the target graph or has no result owner");
        return;
    }

    RenderGraphBlackboardCode code = RenderGraphBlackboardCode::Success;
    const PreTranslucencyOutputs* const inputs =
        blackboard.Require<PreTranslucencyOutputs>(
            BuiltinRenderFeatureIds::Translucency, Describe(), &code);
    const uint64 lightingPlanIdentity =
        m_recordContext.lightingPlan != nullptr
            ? m_recordContext.lightingPlan->GetIdentityHash()
            : 0;
    if (inputs == nullptr ||
        code != RenderGraphBlackboardCode::Success ||
        inputs->frameIdentity != m_preparedContext.frameIdentity ||
        inputs->viewIdentity != m_preparedContext.viewIdentity ||
        inputs->lightingPlanIdentity != lightingPlanIdentity ||
        !inputs->hdrSceneColor.IsValid() ||
        !inputs->opaqueSceneColorPyramid.texture.IsValid() ||
        inputs->opaqueSceneColorPyramid.receipt == nullptr)
    {
        SetCompositionFailure(
            "Translucency requires the exact PreTranslucencyOutputs v3");
        return;
    }

    code = RenderGraphBlackboardCode::Success;
    const SceneDepthSnapshot* const sceneDepthSnapshot =
        blackboard.Require<SceneDepthSnapshot>(
            BuiltinRenderFeatureIds::Translucency, Describe(), &code);
    if (sceneDepthSnapshot == nullptr ||
        code != RenderGraphBlackboardCode::Success ||
        sceneDepthSnapshot->frameIdentity != m_preparedContext.frameIdentity ||
        sceneDepthSnapshot->viewIdentity != m_preparedContext.viewIdentity)
    {
        SetCompositionFailure(
            "Translucency requires the exact SceneDepthSnapshot v1 declaration");
        return;
    }

    RenderPassRecordContext context = m_recordContext;
    context.view.colorTarget = inputs->hdrSceneColor;
    context.view.depthTarget = inputs->deviceDepth;
    context.view.velocityTarget = inputs->velocity;
    context.view.reactiveMaskTarget = inputs->reactiveMask;
    context.view.exposureState = inputs->exposureState;
    context.directionalShadow =
        context.results->directionalShadowOutput;
    if (context.directionalShadow.identity != context.identity)
    {
        context.directionalShadow = {};
        context.directionalShadow.identity = context.identity;
    }
    context.rayTracedShadow = context.results->rayTracedShadowOutput;
    if (context.rayTracedShadow.identity != context.identity)
    {
        context.rayTracedShadow = {};
        context.rayTracedShadow.identity = context.identity;
    }
    context.ambientOcclusion = {};
    context.opaqueSceneColorPyramid = OpaqueSceneColorPyramidRecordInput{
        context.identity,
        inputs->opaqueSceneColorPyramid.texture,
        inputs->opaqueSceneColorPyramid.sourceExtent,
        inputs->opaqueSceneColorPyramid.baseExtent,
        inputs->opaqueSceneColorPyramid.rasterToColorUV,
        inputs->opaqueSceneColorPyramid.quality,
        inputs->opaqueSceneColorPyramid.mipCount,
        inputs->opaqueSceneColorPyramid.receipt};
    if (sceneDepthSnapshot->available)
    {
        context.sceneDepthSnapshot = SceneDepthSnapshotRecordInput{
            context.identity,
            sceneDepthSnapshot->depthSnapshot,
            sceneDepthSnapshot->depthSnapshotMetadata.extent,
            sceneDepthSnapshot->depthSnapshotMetadata.format,
            sceneDepthSnapshot->depthSnapshotMetadata.sampleCount,
            sceneDepthSnapshot->receipt};
        context.sceneDepthSnapshot.transmissionPyramid = sceneDepthSnapshot->transmissionPyramid;
        context.sceneDepthSnapshot.transmissionBaseExtent = sceneDepthSnapshot->transmissionMetadata.extent;
        context.sceneDepthSnapshot.transmissionMipCount = sceneDepthSnapshot->transmissionMipCount;
        context.sceneDepthSnapshot.transmissionReceipt = sceneDepthSnapshot->transmissionReceipt;
    }
    context.volumetricLighting = VolumetricLightingRecordInput{
        context.identity,
        inputs->volumetricPlanIdentity,
        inputs->froxelGrid,
        inputs->integratedScatteringTransmittance,
        inputs->volumetricIdentityRoute};

    m_lastPassChainStats.frameSequence = context.identity.frameSequence;
    m_lastPassChainStats.passStatuses =
        m_passBundle->GetRegistry().GetPassStatuses();
    m_lastPassChainStats.registeredPassCount =
        m_lastPassChainStats.passStatuses.size();
    const bool hasMeshes = !m_recordContext.frameSnapshot->transparentDrawItems.empty();
    TransparentPass* const transparentPass =
        FindTransparentPass(*m_passBundle);
    if (hasMeshes && transparentPass == nullptr)
    {
        SetCompositionFailure("There are transparent meshes but no TransparentPass");
        return;
    }

    const size_t firstFeatureGraphPass =
        builder.GetGraph().GetRecordedPassCount();
    TransparentPass::PreparedTranslucencyRecording meshRecording;
    if (hasMeshes)
    {
        meshRecording = transparentPass->PrepareTranslucencyRecording(context);
        if (!meshRecording.IsPrepared())
        {
            SetCompositionFailure("TransparentPass could not prepare the transparent meshes");
            return;
        }
    }

    // Keep what modules write separate from the reactivity of sorted meshes.
    // Qualified single surfaces may override only the latter.
    const bool produceTemporal = meshRecording.IsPrepared() && inputs->velocity.IsValid() &&
        !context.transparentTemporalSurface.has_value();
    RGTextureHandle meshReactive = inputs->reactiveMask;
    if (produceTemporal)
    {
        auto desc = RHITextureDesc::RenderTarget(m_preparedContext.outputExtent.width,
            m_preparedContext.outputExtent.height, RHIFormat::R8_UNORM);
        desc.usage = desc.usage | RHITextureUsage::ShaderResource;
        desc.SetOptimizedClearColor(RHIClearColor{0, 0, 0, 0});
        desc.debugName = "TransparentMeshReactive";
        meshReactive = builder.CreateTexture(desc);
        struct ClearData { RGTextureViewHandle view; RenderOutputExtent extent; };
        if (!meshReactive.IsValid() || !builder.AddPass<ClearData>("TransparentMeshReactiveClear",
            RenderGraphPassType::Graphics,
            [meshReactive, extent = m_preparedContext.outputExtent](RenderGraphBuilder& graph, ClearData& data)
            {
                RHITextureViewDesc view;
                view.format = RHIFormat::R8_UNORM;
                view.type = RHITextureViewType::RenderTarget;
                data.view = graph.Write(graph.CreateTextureView(meshReactive, view),
                    MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel));
                data.extent = extent;
            }, [](const ClearData& data, RenderGraphPassContext& passContext)
            {
                auto* view = passContext.GetTextureView(data.view);
                if (!view) { passContext.MarkExecutionFailed("Transparent mesh reactive clear unavailable"); return; }
                RHIRenderPassDesc pass;
                pass.AddColorAttachment(view, RHILoadOp::Clear, RHIStoreOp::Store, RHIClearColor{0, 0, 0, 0});
                pass.SetRenderArea(0, 0, data.extent.width, data.extent.height);
                passContext.Commands().BeginRenderPass(pass);
                passContext.Commands().EndRenderPass();
            }))
        {
            SetCompositionFailure("Transparent mesh reactive target unavailable");
            return;
        }
    }
    const RGTextureHandle activeSceneColor = inputs->hdrSceneColor;
    std::shared_ptr<TransparentDrawQueue> featureDraws;
    if (auto draws = blackboard.TakeTransparentDraws(); !draws.empty())
        featureDraws = std::make_shared<TransparentDrawQueue>(std::move(draws), inputs->reactiveMask,
                                                              m_preparedContext.outputExtent);
    if (meshRecording.IsPrepared())
    {
        bool meshDirectRecorded = false;
        if (!builder.AddGraphCallback("TransparentSortedAndAdditive", context,
                                      [&](RenderGraph& graph)
                                      {
                                          meshDirectRecorded = transparentPass->RecordDirect(
                                              graph, meshRecording, activeSceneColor, meshReactive, featureDraws);
                                      }) ||
            !meshDirectRecorded)
        {
            SetCompositionFailure(
                "TransparentPass sorted/additive recording failed");
            return;
        }
    }
    if (featureDraws && !featureDraws->WasSetUp() &&
        !AddTransparentDrawPass(builder, featureDraws, activeSceneColor, inputs->deviceDepth))
    {
        SetCompositionFailure("The transparent draws of the features could not be recorded");
        return;
    }

    if (!activeSceneColor.IsValid())
    {
        SetCompositionFailure(
            "Translucency did not preserve a valid HDR scene color");
        return;
    }

    if (produceTemporal)
    {
        TransparentTemporalCandidates candidates;
        bool recorded = false;
        if (!builder.AddGraphCallback("TransparentTemporalCandidates", context,
                [&](RenderGraph& graph)
                { recorded = transparentPass->RecordTemporalCandidates(graph, meshRecording, candidates); }) || !recorded)
        {
            SetCompositionFailure("Transparent temporal candidate recording failed");
            return;
        }
        TransparentTemporalSurfaceInputs surface;
        surface.frameIdentity = inputs->frameIdentity;
        surface.viewIdentity = inputs->viewIdentity;
        surface.extent = candidates.extent;
        surface.motionCoverageDepth = candidates.motionCoverageDepth;
        surface.flags = candidates.flags;
        surface.layerCount = candidates.layerCount;
        surface.meshReactive = meshReactive;
        surface.opaqueDeviceDepth = inputs->deviceDepth;
        surface.inverseProjectionMatrix = context.view.inverseProjectionMatrix;
        surface.rawCandidates = true;
        surface.historyAvailable = context.view.previousViewProjectionValid != 0 && !context.view.resetTemporalHistory;
        context.transparentTemporalSurface = surface;
    }
    TranslucencyOutputs outputs;
    outputs.provenance = builder.GetProvenance();
    outputs.frameIdentity = inputs->frameIdentity;
    outputs.viewIdentity = inputs->viewIdentity;
    outputs.hdrSceneColor = activeSceneColor;
    outputs.hdrSceneColorMetadata = inputs->hdrSceneColorMetadata;
    outputs.deviceDepth = inputs->deviceDepth;
    outputs.deviceDepthMetadata = inputs->deviceDepthMetadata;
    outputs.worldNormal = inputs->worldNormal;
    outputs.worldNormalMetadata = inputs->worldNormalMetadata;
    outputs.materialIdentity = inputs->materialIdentity;
    outputs.materialIdentityMetadata = inputs->materialIdentityMetadata;
    outputs.materialParameterTable = inputs->materialParameterTable;
    outputs.materialParameterTableMetadata =
        inputs->materialParameterTableMetadata;
    outputs.velocity = inputs->velocity;
    outputs.velocityMetadata = inputs->velocityMetadata;
    outputs.reactiveMask = inputs->reactiveMask;
    outputs.reactiveMaskMetadata = inputs->reactiveMaskMetadata;
    if (context.transparentTemporalSurface.has_value())
    {
        TransparentTemporalResolveOutputs temporal;
        std::string failure;
        auto surface = *context.transparentTemporalSurface;
        surface.historyAvailable = surface.historyAvailable &&
            context.view.previousViewProjectionValid != 0 && !context.view.resetTemporalHistory;
        if (m_pipelineCache == nullptr ||
            !BuildTransparentTemporalResolve(builder, *m_pipelineCache,
                inputs->frameIdentity, inputs->viewIdentity,
                inputs->velocity, inputs->reactiveMask,
                surface, temporal, failure))
        {
            SetCompositionFailure(failure.empty()
                ? "Transparent temporal resolve has no pipeline resources" : failure);
            return;
        }
        outputs.velocity = temporal.velocity;
        outputs.reactiveMask = temporal.reactive;
        outputs.temporalLinearDepth = temporal.linearDepth;
        outputs.temporalLinearDepthMetadata = SceneTextures::Metadata{
            surface.extent, RHIFormat::R32_FLOAT, RHISampleCount::Count1};
        // Motion/reactive preserve their RG16F/R8 metadata; TAA receives the
        // paired linear depth separately without changing other depth consumers.
        // Opaque velocity remains a separate read-only resource in this graph.
    }
    outputs.opaqueSceneColorPyramid =
        inputs->opaqueSceneColorPyramid;
    outputs.exposureState = inputs->exposureState;
    outputs.exposureStateMetadata = inputs->exposureStateMetadata;
    outputs.colorDomain = PostProcessColorDomain::SceneLinearHDR;
    outputs.transfer = PostProcessTransfer::None;
    const size_t endFeatureGraphPass = builder.GetGraph().GetRecordedPassCount();
    for (size_t passIndex = firstFeatureGraphPass;
         passIndex < endFeatureGraphPass; ++passIndex)
    {
        ++m_lastPassChainStats.graphPassCount;
        m_lastPassChainStats.graphPassNames.push_back(builder.GetGraph().GetRecordedPassName(passIndex));
    }
    if (blackboard.Publish(
            BuiltinRenderFeatureIds::Translucency,
            Describe(),
            std::move(outputs)) != RenderGraphBlackboardCode::Success)
    {
        SetCompositionFailure(
              "Translucency could not publish TranslucencyOutputs v7");
    }
}

RenderFeatureExecutionReceipt
TranslucencyFeatureAdapter::CollectReceipt() const
{
    RenderFeatureExecutionReceipt receipt;
    receipt.featureId = BuiltinRenderFeatureIds::Translucency;
    receipt.featureSchemaVersion = 1;
    receipt.phase = RenderFeaturePhase::Translucency;
    receipt.requirement = RenderFeatureRequirement::Required;
    receipt.selected = true;
    receipt.readiness = m_readiness;
    receipt.diagnostic = m_readiness.diagnostic;
    receipt.readiness.executed = false;
    m_lastReceipt = receipt;
    return receipt;
}

bool TranslucencyFeatureAdapter::HasMatchingRecordContext(
    const RenderFeatureContext& context) const noexcept
{
    return m_hasRecordContext && context.frameIdentity.IsValid() &&
           context.viewIdentity.IsValid() &&
           m_recordContext.featureFrameIdentity == context.frameIdentity &&
           m_recordContext.featureViewIdentity == context.viewIdentity &&
           m_recordContext.IsFrameIdentityValid() &&
           m_recordContext.identity.frameSequence ==
               context.frameIdentity.frameSequence &&
           m_recordContext.identity.viewOrdinal ==
               context.recordingViewOrdinal &&
           m_recordContext.identity.recordEpoch == context.recordEpoch;
}

bool TranslucencyFeatureAdapter::HasValidLightingPlan(
    const RenderFeatureContext& context) const noexcept
{
    return m_hasRecordContext && m_recordContext.lightingPlan != nullptr &&
           m_recordContext.lightingPlan->IsValid() &&
           m_recordContext.lightingPlan->GetIdentityHash() != 0 &&
           m_recordContext.lightingPlan->GetFrameIdentity() ==
               context.frameIdentity &&
           m_recordContext.lightingPlan->GetViewIdentity() ==
               context.viewIdentity;
}

std::string TranslucencyFeatureAdapter::CountDraws()
{
    if (!m_hasRecordContext || m_recordContext.frameSnapshot == nullptr)
    {
        return "Translucency needs the draws of the current frame";
    }
    const std::vector<RenderDrawItem>& meshes = m_recordContext.frameSnapshot->transparentDrawItems;
    if (!IsTransparentDrawListStrictlyOrdered(meshes))
    {
        return "The transparent meshes are not in their order";
    }
    m_lastPassChainStats.frameSequence = m_preparedContext.frameIdentity.frameSequence;
    m_lastPassChainStats.sortedEntryCount = 0;
    m_lastPassChainStats.additiveEntryCount = 0;
    for (const RenderDrawItem& mesh : meshes)
    {
        switch (ResolveTranslucencyRoute(mesh.packet.pipelineKey))
        {
        case TranslucencyRoute::SortedRefraction:
            ++m_lastPassChainStats.sortedEntryCount;
            break;
        case TranslucencyRoute::DirectAdditive:
            ++m_lastPassChainStats.additiveEntryCount;
            break;
        default:
            return "No pass can draw the material of a transparent mesh";
        }
    }
    return {};
}

void TranslucencyFeatureAdapter::SetCompositionFailure(
    std::string diagnostic)
{
    m_readiness.inputsReady = false;
    m_readiness.executed = false;
    m_readiness.diagnostic = std::move(diagnostic);
}
} // namespace RVX
