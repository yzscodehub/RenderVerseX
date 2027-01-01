#pragma once

#include "Core/Types.h"
#include "RenderContracts/RenderFrameTypes.h"

#include <array>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

namespace RVX
{
    struct RenderQualityPerformanceEvidence;

    inline constexpr std::array<std::string_view, 9> RVX_SAMPLE_SCENE_GI_GATHER_PASSES{
        "DiffuseGICounterClear", "DiffuseGIProbePlan8", "RayTracedDiffuseGI", "DiffuseGIProbeGather8",
        "DiffuseGISpatial1", "DiffuseGISpatial2", "DiffuseGITemporalResolve", "DiffuseGIReplacement",
        "DiffuseGIDiagnosticReadback"};

    /** The standalone Graphics-only probe never qualifies normal queue scheduling. */
    struct ShowcaseGpuPassIdentity
    {
        std::filesystem::path outputPath;
        std::string runId;
        std::string sample;
        std::string view;
        std::string backend;
        std::string adapterName;
        std::string driverVersion;
        std::string osBuild;
        std::string capabilityHash;
        std::string manifestSha256;
        std::string pipeline;
        std::string showcaseProfile;
        std::string renderPath;
        uint32 width = 0;
        uint32 height = 0;
        uint32 seed = 0;
        uint32 fixedNumerator = 0;
        uint32 fixedDenominator = 0;
        uint64 startTick = 0;
        std::string sceneGI{};
        uint32 sceneGISamples = 0;
        uint32 sceneGISamplingFlags = 0;
        RenderSceneGISurfaceMode sceneGISurfaceMode = RenderSceneGISurfaceMode::Disabled;
        RenderSceneGIRadianceMode sceneGIRadianceMode = RenderSceneGIRadianceMode::Disabled;
        RenderSceneGIAdaptiveMode sceneGIAdaptiveMode = RenderSceneGIAdaptiveMode::Disabled;
    };

    /** Presented work is joined by source frame, never by last observed timing. */
    struct ShowcaseGpuPassObservation
    {
        uint64 sourceFrameSequence = 0;
        std::string selectedTier;
        std::string executedTier;
        std::string tierFallbackReason;
        uint32 directOpaqueDraws = 0;
        uint32 indirectOpaqueBatches = 0;
        uint32 indirectSourcePackets = 0;
        uint32 visibleObjects = 0;
        uint32 directionalShadowDraws = 0;
        uint32 localShadowDraws = 0;
        bool sceneGIExecuted = false;
    };

    [[nodiscard]] bool WriteShowcaseGpuPassReport(
        const ShowcaseGpuPassIdentity& identity,
        const RenderQualityPerformanceEvidence& evidence,
        std::span<const ShowcaseGpuPassObservation> observations,
        std::string& outError);
}
