#pragma once

#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Features/RenderGraphBlackboard.h"
#include "Render/Material/MaterialGPUData.h"
#include "Render/Passes/RenderPassRecordContext.h"

namespace RVX
{
    [[nodiscard]] inline bool MatchesSceneGIScreenSurfaces(
        const RenderFeatureGraphBuilder& builder, const RenderPassRecordContext& context,
        const LightingOutputs& lighting, const SceneTextures& surfaces) noexcept
    {
        const auto& id = context.identity;
        const RenderGraphBlackboardProvenance expected{
            id.graphIdentity, id.graphRecordingGeneration, id.frameSequence, id.viewOrdinal, id.recordEpoch};
        if (!builder.IsValid() || !context.MatchesTargetGraph(builder.GetGraph()) ||
            !expected.IsValid() || builder.GetProvenance() != expected ||
            surfaces.provenance != expected || lighting.provenance != expected ||
            !lighting.frameIdentity.IsValid() || !lighting.viewIdentity.IsValid() ||
            lighting.frameIdentity.frameSequence != id.frameSequence ||
            context.featureFrameIdentity != lighting.frameIdentity || context.featureViewIdentity != lighting.viewIdentity ||
            ValidateDeferredSceneTextures(surfaces) != DeferredSceneTexturesValidationCode::Success ||
            !AreSameGraphTextureHandle(surfaces.hdrSceneColor, lighting.hdrSceneColor) ||
            surfaces.hdrSceneColorMetadata != lighting.hdrSceneColorMetadata ||
            !AreSameGraphTextureHandle(surfaces.deviceDepth, context.view.depthTarget) ||
            !AreSameGraphTextureHandle(surfaces.gBuffer1, lighting.worldNormal) ||
            surfaces.gBuffer1Metadata != lighting.worldNormalMetadata ||
            !AreSameGraphTextureHandle(surfaces.gBuffer3, lighting.materialIdentity) ||
            surfaces.gBuffer3Metadata != lighting.materialIdentityMetadata)
            return false;

        // Emission and the lit HDR / reflection / diffuse targets can have
        // exactly the same format. Format and extent alone are insufficient.
        for (const auto handle : {lighting.hdrSceneColor, lighting.baseIndirectDiffuse,
                                  lighting.baseIndirectSpecular, lighting.diffuseResponse,
                                  lighting.specularResponse, lighting.reflectionGuide})
            if (handle.IsValid() && handle.index == surfaces.gBuffer2.index)
                return false;
        const auto& graph = builder.GetGraph();
        const auto matchesTexture = [&graph](RGTextureHandle handle, const SceneTextures::Metadata& metadata)
        {
            const auto* desc = graph.GetTextureDesc(handle);
            return desc && !handle.hasSubresourceRange && desc->width == metadata.extent.width &&
                   desc->height == metadata.extent.height && desc->sampleCount == metadata.sampleCount &&
                   desc->format == metadata.format && desc->mipLevels == 1 && desc->arraySize == 1 &&
                   HasFlag(desc->usage, RHITextureUsage::ShaderResource);
        };
        // GBuffer3 addresses the exact stable-slot table from this recording.
        const auto& table = surfaces.materialTable;
        const auto& rows = surfaces.materialTableMetadata;
        const auto* desc = graph.GetBufferDesc(table);
        return desc && !table.hasRange && !lighting.materialParameterTable.hasRange &&
               table.index == lighting.materialParameterTable.index &&
               HasCurrentGraphProvenance(lighting.materialParameterTable, id) &&
               rows == lighting.materialParameterTableMetadata && rows.stride == sizeof(MaterialGPUConstants) &&
               desc->stride == rows.stride && desc->size >= uint64{rows.slotCount} * rows.stride &&
               HasFlag(desc->usage, RHIBufferUsage::ShaderResource) &&
               matchesTexture(surfaces.deviceDepth, surfaces.deviceDepthMetadata) &&
               matchesTexture(surfaces.gBuffer0, surfaces.gBuffer0Metadata) &&
               matchesTexture(surfaces.gBuffer1, surfaces.gBuffer1Metadata) &&
               matchesTexture(surfaces.gBuffer2, surfaces.gBuffer2Metadata) &&
               matchesTexture(surfaces.gBuffer3, surfaces.gBuffer3Metadata);
    }
}
