#include "Samples/ShowcaseGpuPassReport.h"

#include "Core/Diagnostics/ContentHash.h"
#include "Core/Hash/SHA256.h"
#include "RenderContracts/RenderQualityPerformance.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <string_view>
#include <utility>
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

        void SetTimeline(const std::vector<std::string>& names)
        {
            ASSERT_FALSE(names.empty());
            uint64 schema = Diagnostics::RVX_DIAGNOSTICS_FNV1A64_OFFSET_BASIS;
            Diagnostics::MixContentHashValue(schema, names.size());
            for (size_t i = 0; i < names.size(); ++i)
            {
                Diagnostics::MixContentHashValue(schema, i);
                Diagnostics::MixContentHashString(schema, names[i]);
            }
            evidence.passSchemaHash = schema;
            for (auto& sample : evidence.samples)
            {
                sample.passSchemaHash = schema;
                sample.passTimings.clear();
                const auto start = sample.graphStartTimestamp;
                const auto duration = sample.graphEndTimestamp - start;
                for (size_t i = 0; i < names.size(); ++i)
                {
                    const uint64 begin = start + i * duration / names.size();
                    const uint64 end = start + (i + 1) * duration / names.size();
                    sample.passTimings.push_back({static_cast<uint32>(i), names[i], begin, end,
                                                  end - begin, static_cast<double>(end - begin) / 1000.0});
                }
            }
            ASSERT_TRUE(evidence.IsComplete());
        }

        std::vector<std::string> SceneTimeline(uint32 flags)
        {
            id.sceneGI = "diffuse";
            id.sceneGISamples = 1;
            id.sceneGISamplingFlags = flags;
            for (auto& frame : observations)
                frame.sceneGIExecuted = true;
            std::vector<std::string> names{"DiffuseGICounterClear", "GBufferPass", "RayTracingSceneBuild"};
            if (flags & 2u)
                names.emplace_back("DiffuseGIProbeSelection");
            if (flags & 64u)
                names.emplace_back("DiffuseGIProbePlan8");
            names.emplace_back("RayTracedDiffuseGI");
            if (flags & 64u)
                names.emplace_back("DiffuseGIProbeGather8");
            names.insert(names.end(), {"DiffuseGISpatial1", "SSRHiZReduce",
                                       "SSRHiZReduce", "DiffuseGISpatial2", "DiffuseGITemporalResolve",
                                       "DiffuseGIReplacement", "DiffuseGIDiagnosticReadback"});
            return names;
        }

        void CheckSceneReport(uint32 flags, RenderSceneGICacheMode mode = RenderSceneGICacheMode::Disabled,
                              RenderSceneGIAdaptiveMode adaptive = RenderSceneGIAdaptiveMode::Disabled)
        {
            auto names = SceneTimeline(flags);
            id.sceneGIAdaptiveMode = adaptive;
            if (flags & 256u)
                id.sceneGIRadianceMode = mode;
            else
                id.sceneGISurfaceMode = mode;
            if (flags == 1u)
                names.erase(names.begin() + 2); // An AS build need not be present.
            if (flags == 3u)
                std::swap(names[0], names[3]); // Independent predecessors may swap.
            if (flags == 65u)
                std::swap(names[2], names[3]); // An AS build may follow planning, but must precede RT.
            SetTimeline(names);
            evidence.samples.back().binding.frameIdentity.sceneRevision = 11;
            ASSERT_TRUE(Write()) << error;
            const auto text = Read();
            EXPECT_NE(text.find("\"sceneGI\":\"diffuse\""), std::string::npos);
            EXPECT_NE(text.find("\"sceneGISamples\":1,"), std::string::npos);
            EXPECT_NE(text.find("\"sceneGISamplingFlags\":" + std::to_string(flags)), std::string::npos);
            const auto count = [&](std::string_view marker)
            {
                size_t total = 0;
                for (auto pos = text.find(marker); pos != std::string::npos; pos = text.find(marker, pos + marker.size()))
                    ++total;
                return total;
            };
            EXPECT_EQ(count("\"sceneGIExecuted\":true"), 300u);
            EXPECT_EQ(count("\"sceneGISurfaceMode\""), (flags & 128u) ? 1u : 0u);
            EXPECT_EQ(count("\"sceneGIRadianceMode\""), (flags & 256u) ? 1u : 0u);
            EXPECT_EQ(count("\"sceneGIAdaptiveMode\""), (flags & 512u) ? 1u : 0u);
            if (flags & 512u)
                EXPECT_NE(text.find(std::string("\"sceneGIAdaptiveMode\":\"") + GetRenderSceneGIAdaptiveModeName(adaptive) + "\""),
                          std::string::npos);
            if (flags & 128u)
                EXPECT_NE(text.find(std::string("\"sceneGISurfaceMode\":\"") + GetRenderSceneGISurfaceModeName(mode) + "\""),
                          std::string::npos);
            if (flags & 256u)
                EXPECT_NE(text.find(std::string("\"sceneGIRadianceMode\":\"") + GetRenderSceneGIRadianceModeName(mode) + "\""),
                          std::string::npos);
            EXPECT_EQ(count("\"surfaceCache\""), 0u);
            EXPECT_EQ(count("\"radianceCache\""), 0u);
            EXPECT_EQ(count("\"adaptive\""), 0u);
            EXPECT_EQ(count("\"transmissionSegments\""), 0u);
            EXPECT_EQ(count("\"diffuseGITransmissionSegments\""), 0u);
            EXPECT_EQ(count("\"surfaceGeneration\":3,"), 300u);
            EXPECT_EQ(count("\"sceneRevision\":10,"), 299u);
            EXPECT_EQ(count("\"sceneRevision\":11,"), 1u);
            EXPECT_EQ(count("\"configurationRevision\":1"), 300u);
            EXPECT_EQ(count("\"passName\":\"DiffuseGIProbeSelection\""), (flags & 2u) ? 300u : 0u);
            EXPECT_EQ(count("\"passName\":\"DiffuseGIProbePlan8\""), (flags & 64u) ? 300u : 0u);
            EXPECT_EQ(count("\"passName\":\"DiffuseGIProbeGather8\""), (flags & 64u) ? 300u : 0u);
            EXPECT_EQ(count("\"gather\""), 0u);
        }
    };

    TEST_F(ShowcaseGpuPassReportValidation, JoinsSourceFramesAfterWarmupAndPreservesRepeatedNames)
    {
        ASSERT_TRUE(Write()) << error;
        const auto text = Read();
        EXPECT_NE(text.find("\"diagnosticOnly\":true"), std::string::npos);
        EXPECT_NE(text.find("\"queueMode\":\"GraphicsOnly\""), std::string::npos);
        for (const auto* key : {"\"sceneGI", "\"surfaceGeneration\"", "\"configurationRevision\"", "\"sceneRevision\""})
            EXPECT_EQ(text.find(key), std::string::npos);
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

    TEST_F(ShowcaseGpuPassReportValidation, SceneFullDensityIncludesZeroFlags) { CheckSceneReport(0u); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneOpacityOnlyWithoutASBuild) { CheckSceneReport(1u); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneReceiverSelection) { CheckSceneReport(2u); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneBothWithIndependentPredecessors) { CheckSceneReport(3u); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneScreenTraceUsesPhysicalGITimeline) { CheckSceneReport(16u); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneScreenTraceWithMaskAndProbes) { CheckSceneReport(19u); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneGatherUsesPlanAndResolve) { CheckSceneReport(64u); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneGatherWithAlpha) { CheckSceneReport(65u); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneSurfaceSource) { CheckSceneReport(192u, RenderSceneGISurfaceMode::Source); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneSurfaceFill) { CheckSceneReport(193u, RenderSceneGISurfaceMode::Fill); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneSurfaceVerify) { CheckSceneReport(192u, RenderSceneGISurfaceMode::Verify); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneSurfaceReuse) { CheckSceneReport(193u, RenderSceneGISurfaceMode::Reuse); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneRadianceSource) { CheckSceneReport(320u, RenderSceneGIRadianceMode::Source); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneRadianceFill) { CheckSceneReport(321u, RenderSceneGIRadianceMode::Fill); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneRadianceVerify) { CheckSceneReport(320u, RenderSceneGIRadianceMode::Verify); }
    TEST_F(ShowcaseGpuPassReportValidation, SceneRadianceReuse) { CheckSceneReport(321u, RenderSceneGIRadianceMode::Reuse); }

    TEST_F(ShowcaseGpuPassReportValidation, SceneAdaptiveObserve)
    {
        CheckSceneReport(576u, RenderSceneGICacheMode::Disabled, RenderSceneGIAdaptiveMode::Observe);
    }

    TEST_F(ShowcaseGpuPassReportValidation, SceneAdaptiveReuseWithAlpha)
    {
        CheckSceneReport(577u, RenderSceneGICacheMode::Disabled, RenderSceneGIAdaptiveMode::Reuse);
    }

    TEST_F(ShowcaseGpuPassReportValidation, RejectsUnrequestedOrMislabeledAdaptiveProfiles)
    {
        SetTimeline(SceneTimeline(577u));
        Reject();
        id.sceneGIAdaptiveMode = static_cast<RenderSceneGIAdaptiveMode>(3);
        Reject();
        id.sceneGIAdaptiveMode = RenderSceneGIAdaptiveMode::Observe;
        id.sceneGISurfaceMode = RenderSceneGISurfaceMode::Fill;
        Reject();
        id.sceneGISurfaceMode = RenderSceneGISurfaceMode::Disabled;
        id.sceneGIRadianceMode = RenderSceneGIRadianceMode::Verify;
        Reject();
        id.sceneGIRadianceMode = RenderSceneGIRadianceMode::Disabled;
        for (const auto flags : {64u, 65u, 192u, 321u, 512u, 578u, 580u, 592u, 704u, 832u, 1024u})
        {
            id.sceneGISamplingFlags = flags;
            Reject();
        }
        SetTimeline(SceneTimeline(1u));
        id.sceneGISamplingFlags = 577;
        Reject(); // No plan or gather in this measured timeline.
    }

    TEST_F(ShowcaseGpuPassReportValidation, RejectsNarrowedOrMislabeledRadianceProfiles)
    {
        using Mode = RenderSceneGIRadianceMode;
        SetTimeline(SceneTimeline(321u));
        Reject();
        id.sceneGIRadianceMode = static_cast<Mode>(5);
        Reject();
        id.sceneGIRadianceMode = Mode::Verify;
        id.sceneGISurfaceMode = Mode::Verify;
        Reject();
        id.sceneGISurfaceMode = Mode::Disabled;
        for (const auto flags : {64u, 65u, 192u, 193u, 256u, 322u, 324u, 336u, 448u, 512u})
        {
            id.sceneGISamplingFlags = flags;
            Reject();
        }
    }

    TEST_F(ShowcaseGpuPassReportValidation, RejectsMissingExtraOrUnknownSurfaceModes)
    {
        SetTimeline(SceneTimeline(192u));
        Reject();
        id.sceneGISurfaceMode = static_cast<RenderSceneGISurfaceMode>(5);
        Reject();
        id.sceneGISurfaceMode = RenderSceneGISurfaceMode::Reuse;
        for (const auto flags : {64u, 65u, 128u, 194u, 196u, 208u, 256u})
        {
            id.sceneGISamplingFlags = flags;
            Reject();
        }
        SetTimeline(SceneTimeline(0u));
        Reject();
    }

    TEST_F(ShowcaseGpuPassReportValidation, RejectsResealedGatherStagesAndIncompatibleFlags)
    {
        const auto valid = SceneTimeline(64u);
        for (const auto index : {3u, 5u})
        {
            auto changed = valid;
            changed[index] = "OtherPass";
            SetTimeline(changed);
            Reject();
            changed[index] = "DiffuseGIProbeSelection";
            SetTimeline(changed);
            Reject();
            changed = valid;
            changed.push_back(valid[index]);
            SetTimeline(changed);
            Reject();
        }
        for (const auto& pair : {std::pair{0, 3}, std::pair{3, 4}, std::pair{4, 5}, std::pair{5, 6}})
        {
            auto changed = valid;
            std::swap(changed[pair.first], changed[pair.second]);
            SetTimeline(changed);
            Reject();
        }
        SetTimeline(valid);
        for (const auto flags : {0u, 1u, 2u, 16u, 66u, 68u, 80u, 128u})
        {
            id.sceneGISamplingFlags = flags;
            Reject();
        }
        id.sceneGI.clear();
        id.sceneGISamples = id.sceneGISamplingFlags = 0;
        for (auto& frame : observations)
            frame.sceneGIExecuted = false;
        Reject();
    }

    TEST_F(ShowcaseGpuPassReportValidation, RejectsOrphanUnsupportedAndUnverifiedSceneRequests)
    {
        id.sceneGISamples = 1;
        Reject();
        id.sceneGISamples = 0;
        id.sceneGISamplingFlags = 1;
        Reject();
        id.sceneGISamplingFlags = 0;
        observations.front().sceneGIExecuted = true;
        Reject();
        const auto names = SceneTimeline(0);
        Reject(); // A claimed dispatch cannot turn an SSR-only graph into GI.
        SetTimeline(names);
        const auto valid = id;
        const auto reject = [&](auto mutate)
        {
            mutate(id);
            Reject();
            id = valid;
        };
        reject([](auto& identity) { identity.sceneGI = "lit"; });
        reject([](auto& identity) { identity.sceneGISamples = 0; });
        reject([](auto& identity) { identity.sceneGISamples = 2; });
        reject([](auto& identity) { identity.sceneGISamplingFlags = 4; });
        reject([](auto& identity) { identity.sceneGISamplingFlags = 8; });
        reject([](auto& identity) { identity.sceneGISamplingFlags = 20; });
        reject([](auto& identity) { identity.sceneGISamplingFlags = 32; });
        reject([](auto& identity) { identity.sceneGISamplingFlags = 48; });
        reject([](auto& identity) { identity.sceneGISamplingFlags = 0x80000000u; });
        reject([](auto& identity) { identity.showcaseProfile = "cinematic"; });
        reject([](auto& identity) { identity.renderPath = "gpu-driven"; });
        reject([](auto& identity) { identity.pipeline = "forward-plus"; });
        for (const auto index : {0u, 59u, 60u, 359u})
        {
            observations[index].sceneGIExecuted = false;
            Reject();
            observations[index].sceneGIExecuted = true;
        }
        ++observations.back().sourceFrameSequence;
        Reject();
        --observations.back().sourceFrameSequence;
        ++evidence.samples.back().binding.frameIdentity.frameSequence;
        Reject();
    }

    TEST_F(ShowcaseGpuPassReportValidation, RejectsResealedMissingRepeatedOrOutOfOrderSceneStages)
    {
        const auto valid = SceneTimeline(3u);
        for (size_t i = 0; i < valid.size(); ++i)
        {
            if (valid[i] == "SSRHiZReduce" || valid[i] == "GBufferPass")
                continue;
            SCOPED_TRACE(valid[i]);
            auto changed = valid;
            if (valid[i] != "RayTracingSceneBuild")
            {
                changed[i] = "OtherPass";
                SetTimeline(changed);
                Reject();
            }
            changed = valid;
            changed.push_back(valid[i]);
            SetTimeline(changed);
            Reject();
        }
        for (const auto index : {0u, 2u, 3u, 5u, 8u, 9u, 10u, 11u})
        {
            auto changed = valid;
            std::swap(changed[4], changed[index]);
            SetTimeline(changed);
            Reject();
        }
        auto changed = valid;
        std::swap(changed[10], changed[11]);
        SetTimeline(changed);
        Reject();
        std::swap(changed[10], changed[11]);
        std::swap(changed[5], changed[8]);
        SetTimeline(changed);
        Reject();
        SetTimeline(valid);
        id.sceneGISamplingFlags = 1u;
        Reject();
        id.sceneGISamplingFlags = 3u;
        evidence.samples.back().passTimings[4].passName = "RayTracedDiffuseGIFallback";
        Reject();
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
