#include "Samples/ShowcaseGpuPassReport.h"

#include "Core/Diagnostics/ContentHash.h"
#include "Core/Hash/SHA256.h"
#include "RenderContracts/RenderQualityPerformance.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <set>
#include <string_view>
#include <utility>

namespace RVX
{
namespace
{
    namespace fs = std::filesystem;
    using Json = nlohmann::ordered_json;

    bool IsDigest(std::string_view value)
    {
        return value.size() == 64 &&
            value.find_first_not_of("0123456789abcdef") == std::string_view::npos;
    }

    bool ValidIdentity(const ShowcaseGpuPassIdentity& id,
                       const RenderQualityPerformanceHardwareIdentity& hardware)
    {
        const bool scene = id.sample == "bistro-showcase" || id.sample == "authored-living-room" ||
            id.sample == "roadside-station" || id.sample == "rainfall-gorge";
        return scene && !id.runId.empty() && !id.view.empty() &&
            id.view != "play" && id.view != "walkthrough" &&
            (id.backend == "dx12" || id.backend == "vulkan") && id.backend == hardware.backend &&
            !id.adapterName.empty() && !id.driverVersion.empty() && !id.osBuild.empty() &&
            id.capabilityHash == hardware.capabilityReportSha256 && IsDigest(id.manifestSha256) &&
            (id.pipeline == "deferred" || id.pipeline == "forward-plus") &&
            (id.showcaseProfile == "realtime" || id.showcaseProfile == "cinematic") &&
            (id.renderPath == "direct" || id.renderPath == "gpu-driven") &&
            (id.sample != "rainfall-gorge" || id.renderPath == "direct") &&
            id.width == 2560 && id.height == 1440 && id.seed && id.fixedNumerator &&
            id.fixedDenominator && id.startTick;
    }

    bool ValidLane(const ShowcaseGpuPassObservation& frame, bool direct)
    {
        if (frame.selectedTier != frame.executedTier || frame.tierFallbackReason != "None")
            return false;
        if (direct)
            return frame.selectedTier == "Direct" && frame.directOpaqueDraws > 0 &&
                !frame.indirectOpaqueBatches && !frame.indirectSourcePackets;
        return (frame.selectedTier == "IndirectGrouped" || frame.selectedTier == "GPUResidentScene") &&
            !frame.directOpaqueDraws && frame.indirectOpaqueBatches > 0 &&
            frame.indirectSourcePackets >= frame.indirectOpaqueBatches;
    }

    bool MillisecondsMatch(uint64 ticks, uint64 frequency, float64 milliseconds)
    {
        const float64 expected = static_cast<float64>(ticks) * 1000.0 / static_cast<float64>(frequency);
        return std::abs(expected - milliseconds) <= std::max(1.0, expected) * 1.0e-9;
    }

    uint64 SchemaHash(const std::vector<RenderQualityPerformancePassTiming>& passes)
    {
        uint64 hash = Diagnostics::RVX_DIAGNOSTICS_FNV1A64_OFFSET_BASIS;
        Diagnostics::MixContentHashValue(hash, passes.size());
        for (const auto& pass : passes)
        {
            Diagnostics::MixContentHashValue(hash, pass.executionIndex);
            Diagnostics::MixContentHashString(hash, pass.passName);
        }
        return hash;
    }

    // A complete sibling file is published with an exclusive link. Unlike a
    // check followed by rename, a competing producer cannot be overwritten.
    bool Publish(const fs::path& output, const Json& report, std::string& error)
    {
        const auto staging = output.parent_path() / ".gpu-passes.staging";
        const auto staged = staging / output.filename();
        if (!fs::create_directory(staging))
        {
            error = "GPU pass report staging directory already exists";
            return false;
        }
        struct Cleanup
        {
            const fs::path& file;
            const fs::path& directory;
            ~Cleanup()
            {
                std::error_code ignored;
                fs::remove(file, ignored);
                fs::remove(directory, ignored);
            }
        } cleanup{staged, staging};
        std::ofstream stream;
        stream.exceptions(std::ios::failbit | std::ios::badbit);
        stream.open(staged, std::ios::binary);
        stream << report << '\n';
        stream.close();
        fs::create_hard_link(staged, output);
        return true;
    }
}

bool WriteShowcaseGpuPassReport(const ShowcaseGpuPassIdentity& id,
                                const RenderQualityPerformanceEvidence& evidence,
                                std::span<const ShowcaseGpuPassObservation> observations,
                                std::string& outError)
{
    outError.clear();
    const auto fail = [&](std::string reason)
    {
        outError = std::move(reason);
        return false;
    };
    try
    {
        if (id.outputPath.filename() != "gpu-passes.json" ||
            !fs::is_directory(id.outputPath.parent_path()) || fs::exists(id.outputPath))
            return fail("Expected a new gpu-passes.json inside an existing report directory");
        if (!evidence.IsComplete() || !ValidIdentity(id, evidence.hardware))
            return fail("Incomplete GPU pass evidence or incompatible showcase identity");
        if (observations.size() != evidence.completedWarmupSamples + evidence.completedMeasuredSamples)
            return fail("GPU pass observations do not cover the full warmup and measurement interval");

        uint64 previousSource = 0;
        for (const auto& observation : observations)
        {
            if (!observation.sourceFrameSequence ||
                (previousSource && observation.sourceFrameSequence != previousSource + 1) ||
                !ValidLane(observation, id.renderPath == "direct"))
                return fail("Missing, duplicate or incompatible presentation at source frame " +
                            std::to_string(observation.sourceFrameSequence));
            previousSource = observation.sourceFrameSequence;
        }
        const auto& first = evidence.samples.front();
        const auto& base = first.binding;
        if (base.quality != RenderQualityTier::High ||
            id.pipeline != GetRenderPipelineRecipeName(base.recipe) ||
            SchemaHash(first.passTimings) != evidence.passSchemaHash)
            return fail("GPU pass schema or render profile mismatch");

        Json report = {
            {"schema", "RVX.ShowcaseGpuPassReport"}, {"schemaVersion", 1},
            {"diagnosticOnly", true}, {"queueMode", "GraphicsOnly"},
            {"runId", id.runId}, {"sample", id.sample}, {"view", id.view}, {"backend", id.backend},
            {"adapterName", id.adapterName}, {"driverVersion", id.driverVersion}, {"osBuild", id.osBuild},
            {"capabilityHash", id.capabilityHash}, {"manifestSha256", id.manifestSha256},
            {"pipeline", id.pipeline}, {"showcaseProfile", id.showcaseProfile}, {"renderPath", id.renderPath},
            {"width", id.width}, {"height", id.height}, {"seed", id.seed},
            {"fixedNumerator", id.fixedNumerator}, {"fixedDenominator", id.fixedDenominator},
            {"startTick", id.startTick}, {"sourceCommit", base.sourceCommit}, {"preset", base.preset},
            {"quality", "high"}, {"warmupFrames", evidence.completedWarmupSamples},
            {"measuredFrames", evidence.completedMeasuredSamples}, {"passSchemaHash", evidence.passSchemaHash},
            {"frames", Json::array()}};
        auto& frames = report.at("frames");
        std::set<Hash::SHA256Digest> receipts;
        uint64 lastCompletion = 0;
        uint64 lastTerminalEnd = 0;
        for (const auto& sample : evidence.samples)
        {
            const auto& binding = sample.binding;
            const uint64 source = binding.frameIdentity.frameSequence;
            const auto ordinal = evidence.completedWarmupSamples + sample.sampleIndex;
            // Contiguity above permits a constant-time join. Both the receipt's
            // native frame identity and the independent session ordinal must agree.
            const auto& observed = observations[ordinal];
            if (observed.sourceFrameSequence != source || sample.submittedFrame != ordinal + 1u ||
                sample.completedFrame != sample.submittedFrame || sample.completionValue <= lastCompletion ||
                observed.executedTier != observations[evidence.completedWarmupSamples].executedTier ||
                binding.viewIdentity != base.viewIdentity || binding.sourceCommit != base.sourceCommit ||
                binding.preset != base.preset || binding.receiptSchemaVersion != base.receiptSchemaVersion ||
                binding.recipe != base.recipe || binding.quality != base.quality || binding.profileHash != base.profileHash ||
                binding.frameIdentity.surfaceGeneration != base.frameIdentity.surfaceGeneration ||
                binding.frameIdentity.configurationRevision != base.frameIdentity.configurationRevision ||
                !receipts.insert(binding.receiptDigest).second)
                return fail("GPU pass receipt or presentation mismatch at sample " + std::to_string(sample.sampleIndex));

            const auto terminalStart = sample.graphicsTerminalCommandSpanStartTimestamp;
            const auto terminalEnd = sample.graphicsTerminalCommandSpanEndTimestamp;
            if (sample.timestampFrequency != first.timestampFrequency ||
                sample.graphicsTerminalCommandSpanTimestampValidBits != 64 ||
                terminalStart < lastTerminalEnd || terminalStart > sample.graphStartTimestamp ||
                sample.graphEndTimestamp > terminalEnd || sample.passTimings.size() != first.passTimings.size() ||
                sample.graphStartTimestamp != sample.passTimings.front().startTimestamp ||
                sample.graphEndTimestamp != sample.passTimings.back().endTimestamp ||
                !MillisecondsMatch(sample.graphEndTimestamp - sample.graphStartTimestamp,
                                   sample.timestampFrequency, sample.graphSpanMilliseconds))
            {
                return fail("Inconsistent Graphics timeline at source frame " + std::to_string(source) +
                    " previousEnd=" + std::to_string(lastTerminalEnd) +
                    " terminal=[" + std::to_string(terminalStart) + "," + std::to_string(terminalEnd) +
                    "] graph=[" + std::to_string(sample.graphStartTimestamp) + "," +
                    std::to_string(sample.graphEndTimestamp) + "] passRange=[" +
                    std::to_string(sample.passTimings.front().startTimestamp) + "," +
                    std::to_string(sample.passTimings.back().endTimestamp) + "] count=" +
                    std::to_string(sample.passTimings.size()) + " hz=" +
                    std::to_string(sample.timestampFrequency) + " bits=" +
                    std::to_string(sample.graphicsTerminalCommandSpanTimestampValidBits));
            }
            lastTerminalEnd = terminalEnd;
            lastCompletion = sample.completionValue;
            Json passes = Json::array();
            uint64 previousEnd = sample.graphStartTimestamp;
            for (const auto& pass : sample.passTimings)
            {
                if (pass.passName != first.passTimings[pass.executionIndex].passName ||
                    pass.startTimestamp < previousEnd ||
                    !MillisecondsMatch(pass.elapsedTimestampTicks, sample.timestampFrequency, pass.durationMilliseconds))
                {
                    return fail("Invalid pass order or duration at source frame " + std::to_string(source) +
                        " pass=" + pass.passName + " index=" + std::to_string(pass.executionIndex) +
                        " previousEnd=" + std::to_string(previousEnd) +
                        " range=[" + std::to_string(pass.startTimestamp) + "," +
                        std::to_string(pass.endTimestamp) + "]");
                }
                previousEnd = pass.endTimestamp;
                passes.push_back({{"executionIndex", pass.executionIndex}, {"passName", pass.passName},
                    {"startTimestamp", pass.startTimestamp}, {"endTimestamp", pass.endTimestamp},
                    {"elapsedTimestampTicks", pass.elapsedTimestampTicks}, {"durationMs", pass.durationMilliseconds}});
            }
            frames.push_back({{"sourceFrameSequence", source}, {"selectedTier", observed.selectedTier},
                {"executedTier", observed.executedTier}, {"tierFallbackReason", observed.tierFallbackReason},
                {"directOpaqueDraws", observed.directOpaqueDraws}, {"indirectOpaqueBatches", observed.indirectOpaqueBatches},
                {"indirectSourcePackets", observed.indirectSourcePackets}, {"visibleObjects", observed.visibleObjects},
                {"directionalShadowDraws", observed.directionalShadowDraws}, {"localShadowDraws", observed.localShadowDraws},
                {"sampleIndex", sample.sampleIndex}, {"submittedFrame", sample.submittedFrame},
                {"completedFrame", sample.completedFrame}, {"completionValue", sample.completionValue},
                {"timestampFrequency", sample.timestampFrequency},
                {"timestampValidBits", sample.graphicsTerminalCommandSpanTimestampValidBits},
                {"receiptSha256", Hash::FormatSHA256Digest(binding.receiptDigest)},
                {"terminalStart", terminalStart}, {"terminalEnd", terminalEnd},
                {"terminalMs", sample.graphicsTerminalCommandSpanMilliseconds},
                {"graphStart", sample.graphStartTimestamp}, {"graphEnd", sample.graphEndTimestamp},
                {"graphMs", sample.graphSpanMilliseconds}, {"passes", std::move(passes)}});
        }
        return Publish(id.outputPath, report, outError);
    }
    catch (const std::exception& error)
    {
        return fail(std::string("GPU pass report publication failed: ") + error.what());
    }
}
} // namespace RVX
