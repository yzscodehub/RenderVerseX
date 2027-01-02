#include "Features/DiffuseGIFeatureAdapter.h"

#include "Features/DiffuseGIHistory.h"
#include "Render/Lighting/LightingFramePlan.h"

#include <utility>

namespace RVX
{
    DiffuseGIFeatureAdapter::DiffuseGIFeatureAdapter(
        DiffuseGI* transport, DiffuseGIHistory* history) noexcept
        : m_recorder(transport, history)
        , m_hasOwners(transport && history)
    {
    }

    void DiffuseGIFeatureAdapter::SetRecordContext(RenderPassRecordContext context)
    {
        m_recordContext = std::move(context);
        m_preparedContext = {};
        m_readiness = {};
        m_outputPublished = false;
        m_recordedPassCount = 0;
        m_recorder.BeginRecording();
    }

    RenderFeatureDescriptor DiffuseGIFeatureAdapter::Describe() const
    {
        RenderFeatureDescriptor descriptor;
        descriptor.featureId = BuiltinRenderFeatureIds::DiffuseGI;
        descriptor.schemaVersion = 1;
        descriptor.name = "DiffuseGI";
        descriptor.phase = RenderFeaturePhase::Lighting;
        descriptor.consumedResources = {
            {LightingOutputs::ResourceId, LightingOutputs::SchemaVersion},
            {SceneTextures::ResourceId, SceneTextures::SchemaVersion}};
        descriptor.producedResources = {
            {IndirectLightingOutputs::ResourceId, IndirectLightingOutputs::SchemaVersion}};
        descriptor.requiredCapabilities = ToMask(RenderFeatureCapability::Graphics);
        descriptor.requiredRecipes = ToMask(RenderPipelineRecipe::ForwardStandard) |
            ToMask(RenderPipelineRecipe::DeferredQuality) |
            ToMask(RenderPipelineRecipe::HybridRayTracing);
        descriptor.qualityTiers = RVX_ALL_RENDER_QUALITY_TIERS;
        descriptor.fallbackPolicy = RenderFeatureFallbackPolicy::None;
        descriptor.shaderPipelineFamily = "DiffuseGI";
        descriptor.allowsDataOnlyCompletion = true;
        descriptor.requiresAllRecordedPasses = true;
        return descriptor;
    }

    void DiffuseGIFeatureAdapter::Prepare(const RenderFeatureContext& context)
    {
        m_preparedContext = context;
        m_outputPublished = false;
        m_recordedPassCount = 0;
        m_recorder.BeginRecording();
        const bool enabled = m_recordContext.requiresDiffuseSurfaceData;
        const bool sceneGI = m_recordContext.enableSceneGI;
        const bool samplingValid = m_recordContext.HasValidSceneGISampling();
        const bool sceneModeValid = enabled && !m_recordContext.enablePointLightDiffuseGI &&
            !m_recordContext.enableSplitPointLightGIHistory && !m_recordContext.pointBounceProbe &&
            m_recordContext.diffuseGISamplesPerPixel > 0 && m_recordContext.diffuseGISamplesPerPixel <= 8 &&
            (!m_recordContext.litReflections ||
             m_recordContext.diffuseGIDiagnosticView == RenderDiffuseGIDiagnosticView::Beauty);
        const auto& plan = m_recordContext.lightingPlan;
        const auto& identity = m_recordContext.identity;
        m_readiness = {};
        m_readiness.compiled = true;
        m_readiness.hardwareSupported =
            (context.hardwareCapabilities & ToMask(RenderFeatureCapability::Graphics)) != 0 &&
            (!sceneGI || ((context.hardwareCapabilities & ToMask(RenderFeatureCapability::RayTracing)) != 0 &&
                          (context.backend == RHIBackendType::DX12 || context.backend == RHIBackendType::Vulkan)));
        m_readiness.implementationSupported =
            context.pipeline.recipe == context.resolvedRecipe &&
            IsPresentableRasterRecipe(context.resolvedRecipe) &&
            (!enabled || context.resolvedRecipe == RenderPipelineRecipe::DeferredQuality) &&
            samplingValid && (!sceneGI || sceneModeValid);
        m_readiness.pipelineReady = !enabled || m_hasOwners;
        m_readiness.inputsReady = context.frameIdentity.IsValid() && context.viewIdentity.IsValid() &&
            m_recordContext.IsFrameIdentityValid() &&
            identity.frameSequence == context.frameIdentity.frameSequence &&
            identity.viewOrdinal == context.recordingViewOrdinal &&
            identity.recordEpoch == context.recordEpoch &&
            m_recordContext.featureFrameIdentity == context.frameIdentity &&
            m_recordContext.featureViewIdentity == context.viewIdentity &&
            (!sceneGI || (SceneGISamplingIdentity::SameFrameInputs(m_recordContext.effectTime, context.effectTime) &&
                          m_recordContext.rayTracingScene.required &&
                          m_recordContext.rayTracingScene.IsCompatibleWith(identity))) &&
            plan && plan->IsValid() && plan->GetIdentityHash() != 0 &&
            plan->GetFrameIdentity() == context.frameIdentity &&
            plan->GetViewIdentity() == context.viewIdentity;
        if (sceneGI && !m_readiness.hardwareSupported)
            m_readiness.diagnostic = "Scene GI requires hardware ray tracing on DX12 or Vulkan";
        else if (!samplingValid)
            m_readiness.diagnostic = "Scene GI sampling requires an active one-sample diffuse beauty pass";
        else if (sceneGI && !sceneModeValid)
            m_readiness.diagnostic = "Scene GI requires receiver work and an exclusive scene transport mode";
        else if (!m_readiness.hardwareSupported)
            m_readiness.diagnostic = "Diffuse GI requires graphics capability";
        else if (!m_readiness.implementationSupported)
            m_readiness.diagnostic = "Active diffuse GI requires DeferredQuality";
        else if (!m_readiness.pipelineReady)
            m_readiness.diagnostic = "Active diffuse GI requires transport and history owners";
        else if (!m_readiness.inputsReady)
            m_readiness.diagnostic = "Diffuse GI requires the exact frame, view and lighting plan";
    }

    RenderFeatureReadiness DiffuseGIFeatureAdapter::ResolveReadiness() const
    {
        return m_readiness;
    }

    void DiffuseGIFeatureAdapter::AddPasses(
        RenderFeatureGraphBuilder& builder, RenderGraphBlackboard& blackboard)
    {
        if (!m_readiness.IsReadyToExecute())
            return;
        if (m_outputPublished ||
            !MatchesIndirectLightingSource(builder, blackboard, m_recordContext,
                                            m_preparedContext.resolvedRecipe))
        {
            SetCompositionFailure("Diffuse GI requires one current graph recording");
            return;
        }

        const auto descriptor = Describe();
        const auto* lighting = blackboard.Require<LightingOutputs>(descriptor.featureId, descriptor);
        // The sealed descriptor applies to every recipe. Only screen tracing
        // consumes the deferred attachments as physical graph reads.
        const auto* surfaces = blackboard.Require<SceneTextures>(descriptor.featureId, descriptor);
        if (!lighting ||
            lighting->frameIdentity != m_preparedContext.frameIdentity ||
            lighting->viewIdentity != m_preparedContext.viewIdentity ||
            lighting->hdrSceneColorMetadata.extent != m_preparedContext.outputExtent ||
            !lighting->IsCompatibleWithLightingPlan(m_recordContext.lightingPlan->GetIdentityHash()))
        {
            SetCompositionFailure("Diffuse GI requires the exact typed LightingOutputs v7");
            return;
        }

        const bool screen = m_recordContext.sceneGISampling.screenTrace;
        if (!surfaces || (screen &&
            (m_preparedContext.resolvedRecipe != RenderPipelineRecipe::DeferredQuality ||
             !m_recordContext.enableSceneGI || !m_recordContext.requiresDiffuseSurfaceData ||
             blackboard.GetProducer(SceneTextures::ResourceId) != BuiltinRenderFeatureIds::DeferredGeometry)))
        {
            SetCompositionFailure("Diffuse GI requires current SceneTextures v5 and deferred geometry for screen tracing");
            return;
        }

        auto output = IndirectLightingOutputs::Passthrough(*lighting);
        const auto replacement = ResolveIndirectLightingReplacement(m_recordContext);
        if (replacement != IndirectLightingReplacement::None)
        {
            std::string failure;
            const auto first = builder.GetGraph().GetRecordedPassCount();
            if (!m_recorder.Record(builder, m_recordContext, m_preparedContext.resolvedRecipe,
                                   *lighting, output.resolvedSceneColor, failure, screen ? surfaces : nullptr))
            {
                SetCompositionFailure(failure.empty() ? "Diffuse GI recording failed" : std::move(failure));
                return;
            }
            m_recordedPassCount = builder.GetGraph().GetRecordedPassCount() - first;
            output.replacement = replacement;
        }
        if (!output.IsCompatibleWith(*lighting) ||
            blackboard.Publish(descriptor.featureId, descriptor, std::move(output)) !=
                RenderGraphBlackboardCode::Success)
        {
            SetCompositionFailure("Diffuse GI could not publish IndirectLightingOutputs v1");
            return;
        }
        m_outputPublished = true;
    }

    void DiffuseGIFeatureAdapter::OnGraphExecutionFinalized(
        const RenderFeatureGraphExecutionEvidence& evidence)
    {
        const auto& identity = m_recordContext.identity;
        const bool matches = m_outputPublished &&
            evidence.featureId == BuiltinRenderFeatureIds::DiffuseGI &&
            evidence.graphIdentity == identity.graphIdentity &&
            evidence.recordingGeneration == identity.graphRecordingGeneration &&
            evidence.frameIdentity == m_preparedContext.frameIdentity &&
            evidence.viewIdentity == m_preparedContext.viewIdentity;
        const bool complete = m_recordContext.requiresDiffuseSurfaceData
            ? evidence.HasExactExecution() && !evidence.contractCompletedWithoutGraphWork &&
              evidence.graphPassCount == m_recordedPassCount
            : evidence.contractCompletedWithoutGraphWork && evidence.graphPassCount == 0 &&
              evidence.executedGraphPassCount == 0 && evidence.diagnostic.empty();
        if (!matches || !complete)
        {
            m_recorder.FinalizeGraphExecution({});
            SetCompositionFailure("Diffuse GI did not receive exact graph completion evidence");
            return;
        }
        m_recorder.FinalizeGraphExecution(evidence);
    }

    RenderFeatureExecutionReceipt DiffuseGIFeatureAdapter::CollectReceipt() const
    {
        RenderFeatureExecutionReceipt receipt;
        receipt.featureId = BuiltinRenderFeatureIds::DiffuseGI;
        receipt.featureSchemaVersion = 1;
        receipt.phase = RenderFeaturePhase::Lighting;
        receipt.requirement = RenderFeatureRequirement::Required;
        receipt.selected = true;
        receipt.readiness = m_readiness;
        receipt.diagnostic = m_readiness.diagnostic;
        return receipt;
    }

    void DiffuseGIFeatureAdapter::SetCompositionFailure(std::string diagnostic)
    {
        m_outputPublished = false;
        m_readiness.inputsReady = false;
        m_readiness.diagnostic = std::move(diagnostic);
    }
}
