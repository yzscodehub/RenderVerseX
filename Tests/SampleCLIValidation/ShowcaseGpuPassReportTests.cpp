#include "Samples/ShowcaseGpuPassReport.h"

#include "Core/Diagnostics/ContentHash.h"
#include "Core/Hash/SHA256.h"
#include "RenderContracts/RenderQualityPerformance.h"

#include <gtest/gtest.h>

#include <chrono>
#include <fstream>
#include <iterator>
#include <vector>

namespace
{
    using namespace RVX;
    namespace fs = std::filesystem;

    class ShowcaseGpuPassReportValidation : public ::testing::Test
    {
    protected:
        ShowcaseGpuPassIdentity id;
        RenderQualityPerformanceEvidence evidence;
        std::vector<ShowcaseGpuPassObservation> observations;
        std::string error;

        void SetUp() override
        {
            const auto root = fs::temp_directory_path() /
                ("rvx-showcase-gpu-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
            ASSERT_TRUE(fs::create_directory(root));
            id.outputPath = root / "gpu-passes.json";
            id.runId = "diagnostic-test";
            id.sample = "bistro-showcase";
            id.view = "hero";
            id.backend = "dx12";
            id.adapterName = "Adapter \xE6\xB5\x8B\xE8\xAF\x95";
            id.driverVersion = "1.2";
            id.osBuild = "os-test";
            id.capabilityHash = std::string(64, 'a');
            id.manifestSha256 = std::string(64, 'b');
            id.pipeline = "deferred";
            id.showcaseProfile = "realtime";
            id.renderPath = "direct";
            id.width = 2560;
            id.height = 1440;
            id.seed = 2612;
            id.fixedNumerator = 1;
            id.fixedDenominator = 60;
            id.startTick = 24;

            evidence.completedWarmupSamples = 60;
            evidence.completedMeasuredSamples = 300;
            evidence.slotHighWaterMark = 3;
            evidence.hardware = {id.backend, id.capabilityHash};
            uint64 schema = Diagnostics::RVX_DIAGNOSTICS_FNV1A64_OFFSET_BASIS;
            Diagnostics::MixContentHashValue(schema, 2);
            for (uint32 i = 0; i < 2; ++i)
            {
                Diagnostics::MixContentHashValue(schema, i);
                Diagnostics::MixContentHashString(schema, "SSRHiZReduce");
            }
            evidence.passSchemaHash = schema;
            for (uint32 i = 0; i < 360; ++i)
            {
                const uint64 source = 9001u + i;
                observations.push_back({source, "Direct", "Direct", "None", i + 100, 0, 0, 501, 3, 1});
                if (i < 60)
                    continue;
                auto& sample = evidence.samples.emplace_back();
                sample.sampleIndex = i - 60;
                auto& binding = sample.binding;
                binding.frameIdentity = {source, 10, 3, 1};
                binding.viewIdentity = {17, 22, 0, ViewRole::Main};
                binding.receiptSchemaVersion = 1;
                binding.receiptDigest = Hash::ComputeSHA256(std::to_string(source));
                binding.sourceCommit = std::string(40, 'c');
                binding.preset = "win_x64_release";
                binding.backend = id.backend;
                binding.recipe = RenderPipelineRecipe::DeferredQuality;
                binding.quality = RenderQualityTier::High;
                binding.profileHash = ComputeRenderPipelineProfileHash(binding.recipe, binding.quality);
                const auto d = RenderQualityPerformanceDuration::Available(1);
                sample.cpu = {d,d,d,d,d,d,d,d,d,d,d,d};
                sample.submittedFrame = sample.completedFrame = i + 1;
                sample.completionValue = 1000 + i * 3;
                sample.timestampFrequency = 1000000;
                sample.passSchemaHash = schema;
                sample.trackedUploadCoverageMask = RVX_RENDER_QUALITY_PERFORMANCE_REQUIRED_UPLOAD_COVERAGE;
                sample.trackedEstimatedFootprint.available = true;
                sample.trackedEstimatedFootprint.coverageMask = RVX_RENDER_QUALITY_PERFORMANCE_REQUIRED_FOOTPRINT_COVERAGE;
                sample.resourceCounts.available = true;
                const uint64 start = 1000u * i;
                sample.graphicsTerminalCommandSpanStartTimestamp = start;
                sample.graphicsTerminalCommandSpanEndTimestamp = start + 500;
                sample.graphicsTerminalCommandSpanElapsedTimestampTicks = 500;
                sample.graphicsTerminalCommandSpanTimestampValidBits = 64;
                sample.graphicsTerminalCommandSpanMilliseconds = 0.5;
                sample.graphStartTimestamp = start + 50;
                sample.graphEndTimestamp = start + 250;
                sample.graphSpanMilliseconds = 0.2;
                sample.passTimings = {{0, "SSRHiZReduce", start + 50, start + 50, 0, 0.0},
                                      {1, "SSRHiZReduce", start + 100, start + 250, 150, 0.15}};
            }
            ASSERT_TRUE(evidence.IsComplete());
        }

        void TearDown() override
        {
            if (id.outputPath.empty())
                return;
            std::error_code ignored;
            fs::remove(id.outputPath, ignored);
            fs::remove(id.outputPath.parent_path(), ignored);
        }

        bool Write() { return WriteShowcaseGpuPassReport(id, evidence, observations, error); }
        std::string Read() const
        {
            std::ifstream input(id.outputPath, std::ios::binary);
            return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        }
        void Reject()
        {
            EXPECT_FALSE(Write());
            EXPECT_FALSE(error.empty());
            EXPECT_FALSE(fs::exists(id.outputPath));
        }
    };

    TEST_F(ShowcaseGpuPassReportValidation, JoinsSourceFramesAfterWarmupAndPreservesRepeatedNames)
    {
        ASSERT_TRUE(Write()) << error;
        const auto text = Read();
        EXPECT_NE(text.find("\"diagnosticOnly\":true"), std::string::npos);
        EXPECT_NE(text.find("\"queueMode\":\"GraphicsOnly\""), std::string::npos);
        EXPECT_NE(text.find(id.adapterName), std::string::npos);
        EXPECT_EQ(text.find("\"sourceFrameSequence\":9060,"), std::string::npos);
        EXPECT_NE(text.find("\"sourceFrameSequence\":9061,"), std::string::npos);
        EXPECT_NE(text.find("\"directOpaqueDraws\":160,"), std::string::npos);
        EXPECT_NE(text.find("\"sampleIndex\":0,\"submittedFrame\":61,\"completedFrame\":61"), std::string::npos);
        EXPECT_NE(text.find("\"sampleIndex\":299,\"submittedFrame\":360,\"completedFrame\":360"), std::string::npos);
        EXPECT_NE(text.find("\"executionIndex\":0,\"passName\":\"SSRHiZReduce\""), std::string::npos);
        EXPECT_NE(text.find("\"executionIndex\":1,\"passName\":\"SSRHiZReduce\""), std::string::npos);
        EXPECT_NE(text.find(Hash::FormatSHA256Digest(evidence.samples.front().binding.receiptDigest)), std::string::npos);
        EXPECT_FALSE(Write());
        EXPECT_EQ(text, Read());
    }

    TEST_F(ShowcaseGpuPassReportValidation, RejectsShiftedDuplicatedOrMissingObservations)
    {
        for (auto& frame : observations) --frame.sourceFrameSequence;
        Reject();
        for (auto& frame : observations) frame.sourceFrameSequence += 2;
        Reject();
        for (auto& frame : observations) --frame.sourceFrameSequence;
        observations[60].sourceFrameSequence = observations[59].sourceFrameSequence;
        Reject();
        observations[60].sourceFrameSequence = 9061;
        observations.pop_back();
        Reject();
    }

    TEST_F(ShowcaseGpuPassReportValidation, RejectsSameFrameReceiptOrTimingDrift)
    {
        auto& sample = evidence.samples[1];
        const auto original = sample;
        const auto reject = [&](auto mutate)
        {
            mutate(sample);
            Reject();
            sample = original;
        };
        reject([](auto& row) { ++row.binding.viewIdentity.cameraEntityPacked; });
        reject([](auto& row) { ++row.binding.frameIdentity.configurationRevision; });
        reject([](auto& row) { ++row.binding.frameIdentity.surfaceGeneration; });
        reject([](auto& row) { ++row.binding.frameIdentity.frameSequence; });
        reject([&](auto& row) { row.binding.receiptDigest = evidence.samples.front().binding.receiptDigest; });
        reject([&](auto& row) { row.completionValue = evidence.samples.front().completionValue; });
        reject([](auto& row) { ++row.completedFrame; });
        reject([](auto& row) { row.passTimings[1].passName = "Other"; });
        reject([](auto& row) { ++row.passTimings[1].durationMilliseconds; });
        reject([](auto& row) { ++row.graphEndTimestamp; });
        reject([](auto& row) { row.passTimings[0].endTimestamp += 100;
                               row.passTimings[0].elapsedTimestampTicks = 100;
                               row.passTimings[0].durationMilliseconds = 0.1; });
        evidence.completedMeasuredSamples = 299;
        Reject();
    }

    TEST_F(ShowcaseGpuPassReportValidation, RequiresExactUnmixedGpuSubmissionAndHardware)
    {
        const auto originalView = id.view;
        id.view = "walkthrough";
        Reject();
        id.view = originalView;
        id.renderPath = "gpu-driven";
        Reject();
        for (auto& frame : observations)
        {
            frame.selectedTier = frame.executedTier = "GPUResidentScene";
            frame.directOpaqueDraws = 0;
            frame.indirectOpaqueBatches = 506;
            frame.indirectSourcePackets = 2567;
        }
        auto& frame = observations[70];
        frame.selectedTier = "IndirectGrouped";
        Reject();
        frame.selectedTier = frame.executedTier;
        frame.tierFallbackReason = "PlannedFallback";
        Reject();
        frame.tierFallbackReason = "None";
        frame.indirectSourcePackets = 505;
        Reject();
        frame.indirectSourcePackets = 2567;
        id.capabilityHash = std::string(64, 'f');
        Reject();
        id.capabilityHash = evidence.hardware.capabilityReportSha256;
        id.sample = "rainfall-gorge";
        Reject();
        id.sample = "bistro-showcase";
        ASSERT_TRUE(Write()) << error;
        EXPECT_NE(Read().find("\"indirectOpaqueBatches\":506,"), std::string::npos);
    }
}
