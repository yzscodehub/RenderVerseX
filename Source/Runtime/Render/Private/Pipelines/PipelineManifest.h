#pragma once

#include "Core/Types.h"

#include <filesystem>

namespace RVX
{
    // Set-1 now contains two structured skin palette bindings in addition to
    // the object constants and instance stream; old manifests cannot describe
    // this pipeline-layout ABI.
    // Exposure introduces a new cooked-program readiness requirement and
    // descriptor ABI for HDR producers; never reuse a manifest built before it.
    // GTAO extends both the raster frame set and deferred compute set, so its
    // exact R8 visibility ABI must invalidate all previous manifests.
    // GFX24A2 changes the TAA resolve MRT ABI, Bloom descriptor ABI, WBOIT
    // attachment-load composite ABI, and adds the opaque-scene pyramid.
    // Any manifest predating those combined layout and shader contracts must
    // never be reused.
    inline constexpr uint32 RVX_PIPELINE_MANIFEST_VERSION = 29;

    struct PipelineCacheManifest
    {
        uint32 version = RVX_PIPELINE_MANIFEST_VERSION;
        uint32 backend = 0;
        uint64 vertexShaderHash = 0;
        uint64 pixelShaderHash = 0;
        uint64 weightedBlendedOITAccumulationPixelShaderHash = 0;
        uint64 weightedBlendedOITCompositeVertexShaderHash = 0;
        uint64 weightedBlendedOITCompositePixelShaderHash = 0;
        uint64 toneMappingVertexShaderHash = 0;
        uint64 toneMappingPixelShaderHash = 0;
        uint64 screenSpaceOutlinePixelShaderHash = 0;
        uint64 screenSpaceOutlineVerifierPixelShaderHash = 0;
        uint64 bloomVertexShaderHash = 0;
        uint64 bloomPixelShaderHash = 0;
        uint64 opaqueSceneColorPyramidVertexShaderHash = 0;
        uint64 opaqueSceneColorPyramidPixelShaderHash = 0;
        uint64 gtaoSurfacePixelShaderHash = 0;
        uint64 gtaoHorizonPixelShaderHash = 0;
        uint64 gtaoBilateralHorizontalPixelShaderHash = 0;
        uint64 gtaoBilateralVerticalPixelShaderHash = 0;
        uint64 gtaoTemporalPixelShaderHash = 0;
        uint64 ssrHiZBasePixelShaderHash = 0;
        uint64 ssrHiZReducePixelShaderHash = 0;
        uint64 ssrTracePixelShaderHash = 0;
        uint64 ssrResolvePixelShaderHash = 0;
        uint64 colorGradingVertexShaderHash = 0;
        uint64 colorGradingPixelShaderHash = 0;
        uint64 chromaticAberrationVertexShaderHash = 0;
        uint64 chromaticAberrationPixelShaderHash = 0;
        uint64 filmGrainVertexShaderHash = 0;
        uint64 filmGrainPixelShaderHash = 0;
        uint64 fxaaVertexShaderHash = 0;
        uint64 fxaaPixelShaderHash = 0;
        uint64 taaVertexShaderHash = 0;
        uint64 taaResolvePixelShaderHash = 0;
        uint64 vignetteVertexShaderHash = 0;
        uint64 vignettePixelShaderHash = 0;
        uint64 skyboxVertexShaderHash = 0;
        uint64 skyboxPixelShaderHash = 0;
        uint64 uiVertexShaderHash = 0;
        uint64 uiPixelShaderHash = 0;
        uint32 renderTargetFormat = 0;
        uint32 postProcessIntermediateFormat = 0;
        uint32 toneMappingOutputFormat = 0;
        uint32 depthStencilFormat = 0;
        uint32 reverseZ = 0;
        uint64 opaquePipelineHash = 0;
        uint64 maskedPipelineHash = 0;
        uint64 transparentPipelineHash = 0;
        uint64 skyboxPipelineHash = 0;
        uint64 toneMappingPipelineHash = 0;
        uint64 screenSpaceOutlinePipelineHash = 0;
        uint64 screenSpaceOutlineVerifierPipelineHash = 0;
        uint64 bloomPipelineHash = 0;
        uint64 opaqueSceneColorPyramidPipelineHash = 0;
        uint64 gtaoSurfacePipelineHash = 0;
        uint64 gtaoHorizonPipelineHash = 0;
        uint64 gtaoBilateralHorizontalPipelineHash = 0;
        uint64 gtaoBilateralVerticalPipelineHash = 0;
        uint64 gtaoTemporalPipelineHash = 0;
        uint64 ssrHiZBasePipelineHash = 0;
        uint64 ssrHiZReducePipelineHash = 0;
        uint64 ssrTracePipelineHash = 0;
        uint64 ssrResolvePipelineHash = 0;
        uint64 colorGradingPipelineHash = 0;
        uint64 chromaticAberrationPipelineHash = 0;
        uint64 filmGrainPipelineHash = 0;
        uint64 fxaaPipelineHash = 0;
        uint64 taaResolvePipelineHash = 0;
        uint64 vignettePipelineHash = 0;
        uint64 uiPipelineHash = 0;
    };

    [[nodiscard]] bool ReadPipelineManifest(
        const std::filesystem::path& path, PipelineCacheManifest& manifest);

    [[nodiscard]] bool WritePipelineManifest(
        const std::filesystem::path& path, const PipelineCacheManifest& manifest);

    [[nodiscard]] bool ManifestsMatch(
        const PipelineCacheManifest& a, const PipelineCacheManifest& b);
} // namespace RVX
