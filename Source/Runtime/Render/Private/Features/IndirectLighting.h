#pragma once

#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Features/RenderGraphBlackboard.h"
#include "Render/Passes/RenderPassRecordContext.h"

namespace RVX
{
    [[nodiscard]] inline bool MatchesIndirectLightingSource(
        const RenderFeatureGraphBuilder& builder, const RenderGraphBlackboard& blackboard,
        const RenderPassRecordContext& context, RenderPipelineRecipe recipe) noexcept
    {
        const auto& identity = context.identity;
        const RenderGraphBlackboardProvenance expected{
            identity.graphIdentity, identity.graphRecordingGeneration,
            identity.frameSequence, identity.viewOrdinal, identity.recordEpoch};
        const auto producer = recipe == RenderPipelineRecipe::ForwardStandard
            ? BuiltinRenderFeatureIds::ForwardLighting : BuiltinRenderFeatureIds::DeferredLighting;
        return builder.IsValid() && context.MatchesTargetGraph(builder.GetGraph()) &&
               builder.GetProvenance() == expected && blackboard.GetProvenance() == expected &&
               blackboard.GetProducer(LightingOutputs::ResourceId) == producer;
    }

    /** SceneRenderer freezes the opaque workload decision before composition. */
    [[nodiscard]] inline IndirectLightingReplacement ResolveIndirectLightingReplacement(
        const RenderPassRecordContext& context) noexcept
    {
        if (!context.requiresDiffuseSurfaceData)
            return IndirectLightingReplacement::None;
        if (context.diffuseGIDiagnosticView != RenderDiffuseGIDiagnosticView::Beauty)
            return IndirectLightingReplacement::Diagnostic;
        return context.litReflections ? IndirectLightingReplacement::DiffuseAndSpecular
                                      : IndirectLightingReplacement::Diffuse;
    }
}
