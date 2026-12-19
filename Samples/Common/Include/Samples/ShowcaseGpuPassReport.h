#pragma once

#include "Core/Types.h"

#include <filesystem>
#include <span>
#include <string>

namespace RVX
{
    struct RenderQualityPerformanceEvidence;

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
    };

    [[nodiscard]] bool WriteShowcaseGpuPassReport(
        const ShowcaseGpuPassIdentity& identity,
        const RenderQualityPerformanceEvidence& evidence,
        std::span<const ShowcaseGpuPassObservation> observations,
        std::string& outError);
}
