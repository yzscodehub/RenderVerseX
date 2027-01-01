#include "Features/DiffuseGIFeatureAdapter.h"
#include "Features/DiffuseGIHistory.h"
#include "Render/Features/RenderGraphBlackboard.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/RayTracing/DiffuseGI.h"
#include "RenderContracts/TemporalJitter.h"

#include <gtest/gtest.h>

#include <limits>

namespace RVX
{
    struct DiffuseGISurfaceHistoryTestAccess
    {
        static void Present(DiffuseGIHistory& history, const DiffuseGIHistoryFrame& prior)
        {
            history.m_committed = prior;
            history.m_presentedStats.executed = true;
            history.m_presentedStats.historyCommitted = true;
            history.m_presentedStats.historyAbandoned = false;
            history.m_presentedStats.historyIdentity = prior.identity;
        }

        static TAAResolveStats& Stats(DiffuseGIHistory& history) { return history.m_presentedStats; }
        static void StartRecord(DiffuseGIHistory& history) { history.m_recordAttempted = true; }
        static uint64 Prepared(const DiffuseGIHistory& history, const RenderPassRecordContext& context)
        {
            return history.PreparedSourceSequence(context);
        }
    };
}

namespace
{
    using namespace RVX;
    using Mode = DiffuseGIReprojection::Mode;

    class SceneGIHistoryValidation : public testing::Test
    {
    protected:
        void SetUp() override
        {
            previous.identity = {
                .previousFrame = {101, 7, 3, 2},
                .view = {5, 1},
                .extent = {2560, 1440},
                .familyId = 1,
                .worldRevision = 1,
                .temporalEpoch = 1,
                .formatRevision = 1,
                .surfaceGeneration = 3,
                .cameraCutRevision = 1,
            };
            previous.sceneGI = true;
            previous.qualifiedPresentation = true;
            previous.sceneLights.contentKey = 0x1234567800000001ull;
            previous.sceneLights.directionalCount = 1;
            previous.sceneLights.pointCount = 14;
            previous.sceneLights.spotCount = 3;
            previous.sceneLights.spotMask[0] = 7;
            previous.depthProjection = Vec4(0.8f, -0.2f, -1.0f, 0.0f);
            previous.sceneStructureHash = 53;
            previous.resourceRevision = 41;
            previous.iblRevision = 35;
            previous.iblIntensity = 1.2f;
            previous.environmentTexture = RHIResourceInstanceId{133};
            previous.environmentRange.mipLevelCount = 6;
            previous.environmentRange.arrayLayerCount = 6;
            previous.exposureConfigurationHash = 73;
            previous.exposureMode = RenderExposureMode::HistogramAuto;
            auto& scene = previous.sceneReceipt;
            scene.databaseInstanceId = 66;
            scene.completedPresentedFrameSequence = 101;
            scene.requiredSceneRevision = 7;
            scene.baseSceneRevision = 7;
            scene.appliedSceneRevision = 7;
            scene.canonicalMutationDigest = 21;
            current = previous;
            current.qualifiedPresentation = false;
            ++current.identity.previousFrame.frameSequence;
            ++current.sceneReceipt.completedPresentedFrameSequence;
            inputs.historyIdentity = current.identity;
            inputs.historyAvailable = true;
            inputs.historyResetReasons = RenderHistoryResetReason::None;
            inputs.previousViewProjectionValid = true;
            inputs.previousViewProjection = previous.jitteredViewProjection;
            inputs.exposureStateContentHash = 99;
            ASSERT_EQ(Select(), Mode::StaticGrid);
        }

        Mode Select() const
        {
            return SelectDiffuseGIReprojection(previous, current, inputs, Mat4Identity()).mode;
        }

        template<class Edit>
        void Reject(Edit edit) const
        {
            auto changed = current;
            edit(changed);
            auto nextInputs = inputs;
            nextInputs.historyIdentity = changed.identity;
            EXPECT_EQ(SelectDiffuseGIReprojection(previous, changed, nextInputs, Mat4Identity()).mode,
                      Mode::Disabled);
        }

        DiffuseGIHistoryFrame previous{}, current{};
        PostProcessFrameInputs inputs{};
    };

    TEST_F(SceneGIHistoryValidation, DomainSeparatesLegacyEmptySceneAndMaterializedRadiance)
    {
        current.sceneGI = false;
        EXPECT_EQ(Select(), Mode::Disabled);
        previous.sceneGI = false;
        EXPECT_EQ(Select(), Mode::StaticGrid);
        current.sceneGI = true;
        EXPECT_EQ(Select(), Mode::Disabled);
        previous.sceneGI = true;
        previous.sceneLights = current.sceneLights = {};
        EXPECT_EQ(Select(), Mode::Disabled);
        previous.sceneLights.contentKey = current.sceneLights.contentKey = 9;
        EXPECT_EQ(Select(), Mode::StaticGrid);
        current.materialized = true;
        EXPECT_EQ(Select(), Mode::Disabled);
        previous.materialized = true;
        EXPECT_EQ(Select(), Mode::StaticGrid);
        current.cameraPosition.x = 0.1f;
        EXPECT_EQ(Select(), Mode::Disabled);
    }

    TEST_F(SceneGIHistoryValidation, CameraMotionAndAdaptiveExposurePreserveOnlyCompatibleIrradiance)
    {
        // The frame sequence and exposure producer value may advance. Only
        // the producer configuration needs to remain stable across frames.
        ++inputs.exposureStateContentHash;
        current.jitteredViewProjection[3][1] = 0.0002f;
        EXPECT_EQ(Select(), Mode::StaticGrid);
        current.cameraPosition.x += 0.25f;
        current.viewProjection[3][0] = 0.25f;
        current.jitteredViewProjection[3][0] = 0.25f;
        Mat4 inverse = Mat4Identity();
        inverse[3][0] = -0.25f;
        inverse[3][1] = -0.0002f;
        const auto moving = SelectDiffuseGIReprojection(previous, current, inputs, inverse);
        ASSERT_EQ(moving.mode, Mode::CameraMotion);
        EXPECT_FLOAT_EQ(moving.currentClipToPreviousClip[3][0], -0.25f);
        EXPECT_EQ(moving.previousDepthProjection, previous.depthProjection);
        previous.materialized = current.materialized = true;
        EXPECT_EQ(Select(), Mode::Disabled);
        previous.materialized = current.materialized = false;
        inputs.previousViewProjectionValid = false;
        EXPECT_EQ(Select(), Mode::Disabled);
        inputs.previousViewProjectionValid = true;
        inputs.previousViewProjection[0][0] = 2.0f;
        EXPECT_EQ(Select(), Mode::Disabled);
    }

    TEST_F(SceneGIHistoryValidation, SamplingSequenceAdvancesWithoutBorrowingAnotherEstimator)
    {
        RenderPassRecordContext context;
        context.enableSceneGI = context.requiresDiffuseSurfaceData = true;
        context.effectTime.deterministicSeed = 2713;
        context.effectTime.simulationTick = 353;
        context.sceneGISampling.shareReceivers = true;
        previous.sceneSampling = SceneGISamplingIdentity::From(context);
        ++context.effectTime.simulationTick;
        current.jitteredViewProjection[3][1] = 0.0002f;
        current.sceneSampling = SceneGISamplingIdentity::From(context);
        EXPECT_EQ(Select(), Mode::StaticGrid);
        Reject([](auto& frame) { ++frame.sceneSampling.deterministicSeed; });
        Reject([](auto& frame) { ++frame.sceneSampling.version; });
        Reject([](auto& frame) { frame.sceneSampling.flags = 0; });
        Reject([](auto& frame) { frame.sceneSampling.flags |= RenderSceneGISamplingSettings::RVX_OPACITY_ONLY; });
        Reject([](auto& frame) { frame.sceneSampling.flags |= RenderSceneGISamplingSettings::RVX_AUDIT_MASKS; });
        context.sceneGISampling.opacityOnly = true;
        current.sceneSampling = SceneGISamplingIdentity::From(context);
        EXPECT_EQ(Select(), Mode::Disabled);
        previous.sceneSampling = current.sceneSampling;
        EXPECT_EQ(Select(), Mode::StaticGrid);
        previous.sceneSampling.samples = current.sceneSampling.samples = 2;
        EXPECT_EQ(Select(), Mode::Disabled);
        previous.sceneSampling.flags = current.sceneSampling.flags = 0;
        EXPECT_EQ(Select(), Mode::StaticGrid);
        Reject([](auto& frame) { frame.sceneSampling.samples = 1; });
        previous.sceneSampling.samples = current.sceneSampling.samples = 1;
        previous.sceneSampling.flags = current.sceneSampling.flags = RenderSceneGISamplingSettings::RVX_COMPARE_OPACITY;
        EXPECT_EQ(Select(), Mode::Disabled);
    }

    TEST_F(SceneGIHistoryValidation, ScreenReuseVerificationAndHardwareHaveSeparateHistories)
    {
        RenderPassRecordContext context;
        context.enableSceneGI = context.requiresDiffuseSurfaceData = true;
        context.diffuseGISamplesPerPixel = 1;
        context.effectTime.deterministicSeed = 2713;
        for (const bool shared : {false, true})
        {
            context.sceneGISampling = {.shareReceivers = shared};
            previous.sceneSampling = SceneGISamplingIdentity::From(context);
            for (const auto mode : {16u, 48u, 16u, 0u})
            {
                context.sceneGISampling.screenTrace = mode != 0u;
                context.sceneGISampling.verifyScreen = mode == 48u;
                current.sceneSampling = SceneGISamplingIdentity::From(context);
                EXPECT_EQ(Select(), Mode::Disabled);
                previous.sceneSampling = current.sceneSampling;
                ++context.effectTime.simulationTick;
                current.sceneSampling = SceneGISamplingIdentity::From(context);
                EXPECT_EQ(Select(), Mode::StaticGrid);
            }
        }
        for (const auto mode : {20u, 29u, 32u, 52u, 66u})
        {
            previous.sceneSampling.flags = current.sceneSampling.flags = mode;
            EXPECT_EQ(Select(), Mode::Disabled);
        }
    }

    TEST_F(SceneGIHistoryValidation, GatherHistoryRequiresTheSameVersionAndSamplingDomain)
    {
        RenderPassRecordContext context;
        context.enableSceneGI = context.requiresDiffuseSurfaceData = true;
        context.diffuseGISamplesPerPixel = 1;
        context.effectTime.deterministicSeed = 2713;
        context.sceneGISampling.gatherProbes = true;
        previous.sceneSampling = SceneGISamplingIdentity::From(context);
        EXPECT_EQ(previous.sceneSampling.version, 2u);
        ++context.effectTime.simulationTick;
        current.sceneSampling = SceneGISamplingIdentity::From(context);
        ASSERT_EQ(Select(), Mode::StaticGrid);
        Reject([](auto& f) { ++f.sceneSampling.deterministicSeed; });
        Reject([](auto& f) { f.sceneSampling.version = 1; });
        for (const auto mode : {0u, 1u, 2u, 3u, 16u, 19u, 48u, 51u, 65u})
        {
            SCOPED_TRACE(mode);
            current.sceneSampling.flags = mode;
            current.sceneSampling.version = RenderSceneGISamplingSettings::VersionForFlags(mode);
            EXPECT_EQ(Select(), Mode::Disabled);
        }
        previous.sceneSampling = current.sceneSampling;
        ASSERT_EQ(Select(), Mode::StaticGrid);
        previous.sceneSampling.version = current.sceneSampling.version = 1;
        EXPECT_EQ(Select(), Mode::Disabled);
        previous.sceneSampling.flags = current.sceneSampling.flags = 2;
        previous.sceneSampling.version = current.sceneSampling.version = 2;
        EXPECT_EQ(Select(), Mode::Disabled);
    }

    TEST_F(SceneGIHistoryValidation, SurfaceHistorySeparatesModesEvenWhenBothFlagsAndSeedMatch)
    {
        using Surface = RenderSceneGISurfaceMode;
        RenderPassRecordContext context;
        context.diffuseGISamplesPerPixel = 1;
        context.sceneGISampling.gatherProbes = true;
        context.effectTime.deterministicSeed = 2713;
        for (auto from : {Surface::Source, Surface::Fill, Surface::Verify, Surface::Reuse})
        {
            context.sceneGISampling.surfaceMode = from;
            previous.sceneSampling = SceneGISamplingIdentity::From(context);
            ASSERT_EQ(previous.sceneSampling.version, 3u);
            for (auto to : {Surface::Disabled, Surface::Source, Surface::Fill, Surface::Verify, Surface::Reuse})
            {
                context.sceneGISampling.surfaceMode = to;
                current.sceneSampling = SceneGISamplingIdentity::From(context);
                EXPECT_EQ(Select(), from == to ? Mode::StaticGrid : Mode::Disabled);
            }
        }
        current.sceneSampling = previous.sceneSampling;
        for (auto invalid : {Surface::Disabled, static_cast<Surface>(255)})
        {
            current.sceneSampling.surfaceMode = previous.sceneSampling.surfaceMode = invalid;
            EXPECT_EQ(Select(), Mode::Disabled);
        }
        previous.sceneSampling = current.sceneSampling = {};
        previous.sceneSampling.surfaceMode = current.sceneSampling.surfaceMode = Surface::Reuse;
        EXPECT_EQ(Select(), Mode::Disabled);
    }

    TEST_F(SceneGIHistoryValidation, RadianceHistoryCannotConsumeSurfaceOrAnotherTailMode)
    {
        using Cache = RenderSceneGICacheMode;
        RenderPassRecordContext context;
        context.diffuseGISamplesPerPixel = 1;
        context.effectTime.deterministicSeed = 2713;
        for (bool alpha : {false, true})
        {
            for (const auto mode : {Cache::Source, Cache::Fill, Cache::Verify, Cache::Reuse})
            {
                context.sceneGISampling = {.opacityOnly = alpha, .gatherProbes = true, .radianceMode = mode};
                previous.sceneSampling = SceneGISamplingIdentity::From(context);
                EXPECT_EQ(previous.sceneSampling.version, 4u);
                ++context.effectTime.simulationTick;
                current.sceneSampling = SceneGISamplingIdentity::From(context);
                ASSERT_EQ(Select(), Mode::StaticGrid);
                Reject([](auto& frame) { ++frame.sceneSampling.deterministicSeed; });
                Reject([](auto& frame) { frame.sceneSampling.flags ^= 1u; });
                for (auto other : {Cache::Disabled, Cache::Source, Cache::Fill, Cache::Verify, Cache::Reuse})
                {
                    context.sceneGISampling.radianceMode = other;
                    current.sceneSampling = SceneGISamplingIdentity::From(context);
                    EXPECT_EQ(Select(), other == mode ? Mode::StaticGrid : Mode::Disabled);
                }
                context.sceneGISampling = {.opacityOnly = alpha, .gatherProbes = true, .surfaceMode = mode};
                current.sceneSampling = SceneGISamplingIdentity::From(context);
                EXPECT_EQ(Select(), Mode::Disabled);
            }
        }
        // Even two matching but malformed records cannot establish continuity.
        current.sceneSampling = previous.sceneSampling;
        current.sceneSampling.surfaceMode = previous.sceneSampling.surfaceMode = Cache::Reuse;
        EXPECT_EQ(Select(), Mode::Disabled);
        current.sceneSampling.surfaceMode = previous.sceneSampling.surfaceMode = Cache::Disabled;
        current.sceneSampling.radianceMode = previous.sceneSampling.radianceMode = Cache::Disabled;
        EXPECT_EQ(Select(), Mode::Disabled);
        current.sceneSampling.radianceMode = previous.sceneSampling.radianceMode = static_cast<Cache>(255);
        EXPECT_EQ(Select(), Mode::Disabled);
    }

    TEST_F(SceneGIHistoryValidation, AdaptiveHistoryIsolatedFromGatherCachesAndOtherModes)
    {
        using Adaptive = RenderSceneGIAdaptiveMode;
        RenderPassRecordContext context;
        context.diffuseGISamplesPerPixel = 1;
        context.effectTime.deterministicSeed = 2713;
        for (auto mode : {Adaptive::Observe, Adaptive::Reuse})
        {
            context.sceneGISampling = {.gatherProbes = true, .adaptiveMode = mode};
            previous.sceneSampling = SceneGISamplingIdentity::From(context);
            ++context.effectTime.simulationTick;
            current.sceneSampling = SceneGISamplingIdentity::From(context);
            EXPECT_EQ(current.sceneSampling.version, 5u);
            ASSERT_EQ(Select(), Mode::StaticGrid);
            Reject([](auto& frame) { ++frame.sceneSampling.deterministicSeed; });
            Reject([](auto& frame) { frame.sceneSampling.flags ^= 1u; });
            Reject([](auto& frame) { ++frame.sceneLights.contentKey; });
            Reject([](auto& frame) { ++frame.resourceRevision; });
            Reject([](auto& frame) { ++frame.sceneStructureHash; });
            Reject([](auto& frame) { ++frame.exposureConfigurationHash; });
            Reject([](auto& frame) { ++frame.identity.temporalEpoch; });
            Reject([](auto& frame) { ++frame.identity.worldRevision; });
            Reject([](auto& frame) { ++frame.identity.cameraCutRevision; });
            for (auto next : {Adaptive::Disabled, Adaptive::Observe, Adaptive::Reuse})
            {
                context.sceneGISampling.adaptiveMode = next;
                current.sceneSampling = SceneGISamplingIdentity::From(context);
                EXPECT_EQ(Select(), next == mode ? Mode::StaticGrid : Mode::Disabled);
            }
            context.sceneGISampling = {.gatherProbes = true, .radianceMode = RenderSceneGIRadianceMode::Reuse};
            current.sceneSampling = SceneGISamplingIdentity::From(context);
            EXPECT_EQ(Select(), Mode::Disabled);
            context.sceneGISampling = {.gatherProbes = true, .surfaceMode = RenderSceneGISurfaceMode::Reuse};
            current.sceneSampling = SceneGISamplingIdentity::From(context);
            EXPECT_EQ(Select(), Mode::Disabled);
        }
        current.sceneSampling = previous.sceneSampling;
        current.sceneSampling.adaptiveMode = previous.sceneSampling.adaptiveMode = Adaptive::Disabled;
        EXPECT_EQ(Select(), Mode::Disabled);
        current.sceneSampling.adaptiveMode = previous.sceneSampling.adaptiveMode = static_cast<Adaptive>(255);
        EXPECT_EQ(Select(), Mode::Disabled);
    }

    TEST_F(SceneGIHistoryValidation, AdaptiveSourceRequiresAdjacentGeometryAndAValidResolve)
    {
        using Access = DiffuseGISurfaceHistoryTestAccess;
        using Adaptive = RenderSceneGIAdaptiveMode;
        RenderGraph graph;
        RenderPassRecordContext context;
        context.identity = {&graph, graph.GetGraphIdentity(), graph.GetRecordingGeneration(), 102, 0, 1};
        context.featureFrameIdentity = current.identity.previousFrame;
        context.featureViewIdentity = current.identity.view;
        context.enableSceneGI = context.requiresDiffuseSurfaceData = true;
        context.diffuseGISamplesPerPixel = 1;
        context.sceneGISampling = {.opacityOnly = true, .gatherProbes = true, .adaptiveMode = Adaptive::Observe};
        context.rayTracingScene.structuralHash = previous.sceneStructureHash;
        auto& view = context.view;
        view.frameNumber = 102;
        view.viewportWidth = 2560;
        view.viewportHeight = 1440;
        view.previousViewProjectionValid = 1;
        view.exposureState = {.index = 13, .graphIdentity = graph.GetGraphIdentity(),
                              .recordingGeneration = graph.GetRecordingGeneration()};
        view.exposureStateContentHash = inputs.exposureStateContentHash;
        view.exposureStateConfigurationHash = previous.exposureConfigurationHash;
        view.exposureStateMode = previous.exposureMode;
        view.previousTemporalJitter = MakeRenderTemporalJitterForPhase(0, previous.identity.extent);
        view.currentTemporalJitter = MakeRenderTemporalJitterForPhase(1, current.identity.extent);
        inputs.exposureState = view.exposureState;
        inputs.frameIndex = 102;
        inputs.currentViewProjectionValid = true;
        previous.sceneSampling = SceneGISamplingIdentity::From(context);
        DiffuseGIHistory history;
        DiffuseGI transport;
        history.SetTransport(&transport);
        const auto prepare = [&]()
        {
            history.Prepare(context.featureFrameIdentity, context.featureViewIdentity, inputs);
        };
        const auto prepared = [&]() { return Access::Prepared(history, context); };
        prepare();
        EXPECT_EQ(prepared(), 0u);
        Access::Present(history, previous);
        ASSERT_EQ(prepared(), 101u);
        // A synthetic receipt cannot make a cold TAA owner or an unbound
        // resource registry valid. Production always uses this full gate.
        EXPECT_EQ(history.SurfaceSourceSequence(context), 0u);
        auto older = previous;
        --older.identity.previousFrame.frameSequence;
        --older.sceneReceipt.completedPresentedFrameSequence;
        Access::Present(history, older);
        EXPECT_EQ(prepared(), 0u);
        Access::Present(history, previous);
        ++inputs.historyIdentity.previousFrame.sceneRevision;
        ++context.featureFrameIdentity.sceneRevision;
        prepare();
        EXPECT_EQ(prepared(), 0u);
        --inputs.historyIdentity.previousFrame.sceneRevision;
        --context.featureFrameIdentity.sceneRevision;
        prepare();
        ASSERT_EQ(prepared(), 101u);
        ++context.rayTracingScene.structuralHash;
        EXPECT_EQ(prepared(), 0u);
        --context.rayTracingScene.structuralHash;
        ++view.exposureStateConfigurationHash;
        EXPECT_EQ(prepared(), 0u);
        --view.exposureStateConfigurationHash;
        view.previousTemporalJitter = {};
        EXPECT_EQ(prepared(), 0u);
        view.previousTemporalJitter = MakeRenderTemporalJitterForPhase(0, previous.identity.extent);
        context.sceneGISampling.adaptiveMode = Adaptive::Reuse;
        EXPECT_EQ(prepared(), 0u);
        previous.sceneSampling = SceneGISamplingIdentity::From(context);
        Access::Present(history, previous);
        ASSERT_EQ(prepared(), 101u);
        view.jitteredViewProjectionMatrix = inputs.currentViewProjection = Mat4(0.0f);
        prepare();
        EXPECT_EQ(prepared(), 0u);
        view.jitteredViewProjectionMatrix = inputs.currentViewProjection = Mat4Identity();
        prepare();
        ASSERT_EQ(prepared(), 101u);
        history.SetTransport(nullptr);
        EXPECT_EQ(prepared(), 0u);
    }

    TEST_F(SceneGIHistoryValidation, SurfaceSourceRequiresPreparedInputsAndAPriorPresentedCommit)
    {
        using Access = DiffuseGISurfaceHistoryTestAccess;
        using Surface = RenderSceneGISurfaceMode;
        RenderGraph graph;
        RenderPassRecordContext context;
        context.identity = {&graph, graph.GetGraphIdentity(), graph.GetRecordingGeneration(), 102, 0, 1};
        context.featureFrameIdentity = current.identity.previousFrame;
        context.featureViewIdentity = current.identity.view;
        context.enableSceneGI = context.requiresDiffuseSurfaceData = true;
        context.diffuseGISamplesPerPixel = 1;
        context.sceneGISampling = {.gatherProbes = true, .surfaceMode = Surface::Reuse};
        context.effectTime.deterministicSeed = 7;
        context.view.frameNumber = 102;
        context.view.viewportWidth = 2560;
        context.view.viewportHeight = 1440;
        context.view.previousViewProjectionValid = 1;
        context.view.exposureState = {.index = 13, .graphIdentity = graph.GetGraphIdentity(),
                                      .recordingGeneration = graph.GetRecordingGeneration()};
        context.view.exposureStateContentHash = inputs.exposureStateContentHash;
        inputs.exposureState = context.view.exposureState;
        inputs.frameIndex = 102;
        inputs.currentViewProjectionValid = true;
        previous.sceneSampling = SceneGISamplingIdentity::From(context);
        DiffuseGI transport;
        DiffuseGIHistory history;
        history.SetTransport(&transport);
        const auto prepare = [&]()
        {
            history.Prepare(context.featureFrameIdentity, context.featureViewIdentity, inputs);
        };
        const auto read = [&]() { return history.SurfaceSourceSequence(context); };
        prepare();
        EXPECT_EQ(read(), 0u);
        Access::Present(history, previous);
        // Prepare clears the pending candidate. Only the previous commit is usable.
        prepare();
        ASSERT_EQ(read(), 101u);
        ASSERT_TRUE(context.HasValidSceneGISampling());
        context.sceneGISampling.surfaceMode = static_cast<Surface>(255);
        EXPECT_FALSE(context.HasValidSceneGISampling());
        EXPECT_EQ(read(), 0u);
        context.sceneGISampling.surfaceMode = Surface::Reuse;
        const auto reject = [&](auto edit)
        {
            auto bad = inputs;
            edit(bad);
            history.Prepare(context.featureFrameIdentity, context.featureViewIdentity, bad);
            EXPECT_EQ(read(), 0u);
        };
        reject([](auto& in) { in.historyAvailable = false; });
        reject([](auto& in) { in.resetTemporalHistory = true; });
        reject([](auto& in) { in.historyResetReasons = RenderHistoryResetReason::CameraCut; });
        reject([](auto& in) { ++in.historyIdentity.cameraCutRevision; });
        reject([](auto& in) { ++in.historyIdentity.temporalEpoch; });
        reject([](auto& in) { ++in.historyIdentity.worldRevision; });
        reject([](auto& in) { ++in.historyIdentity.formatRevision; });
        reject([](auto& in) { ++in.historyIdentity.familyId; });
        reject([](auto& in) { ++in.historyIdentity.view.sceneRuntimeId; });
        reject([](auto& in) { ++in.historyIdentity.view.cameraEntityPacked; });
        reject([](auto& in) { ++in.historyIdentity.extent.height; });
        reject([](auto& in) { ++in.historyIdentity.previousFrame.configurationRevision; });
        reject([](auto& in) { ++in.historyIdentity.previousFrame.frameSequence; });
        reject([](auto& in) { ++in.frameIndex; });
        reject([](auto& in) { in.previousViewProjectionValid = false; });
        reject([](auto& in) { in.previousViewProjection[0][0] = 2.0f; });
        reject([](auto& in) { ++in.exposureStateContentHash; });
        prepare();
        ASSERT_EQ(read(), 101u);
        for (const auto mode : {Surface::Disabled, Surface::Source, Surface::Fill, Surface::Verify})
        {
            context.sceneGISampling.surfaceMode = mode;
            EXPECT_EQ(read(), 0u);
        }
        context.sceneGISampling.surfaceMode = Surface::Reuse;
        ++context.effectTime.deterministicSeed;
        EXPECT_EQ(read(), 0u);
        --context.effectTime.deterministicSeed;
        ++context.view.viewportWidth;
        EXPECT_EQ(read(), 0u);
        --context.view.viewportWidth;
        ++context.identity.frameSequence;
        EXPECT_EQ(read(), 0u);
        --context.identity.frameSequence;
        ++context.featureViewIdentity.cameraEntityPacked;
        EXPECT_EQ(read(), 0u);
        --context.featureViewIdentity.cameraEntityPacked;
        Access::Stats(history).historyCommitted = false;
        EXPECT_EQ(read(), 0u);
        Access::Stats(history).historyCommitted = true;
        Access::Stats(history).historyAbandoned = true;
        EXPECT_EQ(read(), 0u);
        Access::Stats(history).historyAbandoned = false;
        Access::StartRecord(history);
        EXPECT_EQ(read(), 0u);
        prepare();
        ASSERT_EQ(read(), 101u);
        history.Abandon();
        EXPECT_EQ(read(), 0u);
        prepare();
        auto prior = previous;
        prior.qualifiedPresentation = false;
        Access::Present(history, prior);
        EXPECT_EQ(read(), 0u);
        prior = previous;
        ++prior.identity.previousFrame.configurationRevision;
        Access::Present(history, prior);
        EXPECT_EQ(read(), 0u);
        prior = previous;
        for (const uint64 sequence : {93u, 94u, 102u, 103u})
        {
            prior.identity.previousFrame.frameSequence = prior.sceneReceipt.completedPresentedFrameSequence = sequence;
            Access::Present(history, prior);
            EXPECT_EQ(read(), sequence == 94u ? sequence : 0u);
        }
        Access::Present(history, previous);
        ASSERT_EQ(read(), 101u);
        history.SetTransport(nullptr);
        history.SetTransport(&transport);
        EXPECT_EQ(read(), 0u);
        Access::Present(history, previous);
        context.sceneGISampling = {.gatherProbes = true, .radianceMode = RenderSceneGIRadianceMode::Reuse};
        EXPECT_EQ(read(), 0u); // Same numeric mode, different cache domain.
        previous.sceneSampling = SceneGISamplingIdentity::From(context);
        Access::Present(history, previous);
        ASSERT_EQ(read(), 101u);
        context.sceneGISampling.surfaceMode = Surface::Fill;
        EXPECT_EQ(read(), 0u);
        context.sceneGISampling.surfaceMode = Surface::Disabled;
        context.sceneGISampling.radianceMode = RenderSceneGIRadianceMode::Verify;
        EXPECT_EQ(read(), 0u);
        previous.sceneSampling = SceneGISamplingIdentity::From(context);
        Access::Present(history, previous);
        ASSERT_EQ(read(), 101u);
        reject([](auto& in) { ++in.historyIdentity.temporalEpoch; });
        prepare();
        history.SetTransport(nullptr);
        history.SetTransport(&transport);
        EXPECT_EQ(read(), 0u);
        Access::Present(history, previous);
        context.sceneGISampling.radianceMode = RenderSceneGIRadianceMode::Source;
        previous.sceneSampling = SceneGISamplingIdentity::From(context);
        Access::Present(history, previous);
        EXPECT_EQ(read(), 0u);
        context.sceneGISampling.radianceMode = RenderSceneGIRadianceMode::Reuse;
        previous.sceneSampling = SceneGISamplingIdentity::From(context);
        Access::Present(history, previous);
        ASSERT_EQ(read(), 101u);
        history.ReleaseResources();
        prepare();
        EXPECT_EQ(read(), 0u);
    }

    TEST_F(SceneGIHistoryValidation, CurrentProbePlanMustNotUseThePreviousFrameSequence)
    {
        EffectFrameTime clock{};
        clock.deterministicSeed = 19;
        clock.simulationTick = 900;
        auto other = clock;
        EXPECT_TRUE(SceneGISamplingIdentity::SameFrameInputs(clock, other));
        --other.simulationTick;
        EXPECT_FALSE(SceneGISamplingIdentity::SameFrameInputs(clock, other));
        other = clock;
        ++other.deterministicSeed;
        EXPECT_FALSE(SceneGISamplingIdentity::SameFrameInputs(clock, other));
    }

    TEST_F(SceneGIHistoryValidation, ActiveSamplingCannotSilentlyBecomeAnEmptyOrIncompatiblePass)
    {
        DiffuseGIFeatureAdapter adapter;
        RenderFeatureContext feature;
        feature.pipeline.recipe = feature.resolvedRecipe = RenderPipelineRecipe::DeferredQuality;
        feature.backend = RHIBackendType::DX12;
        feature.hardwareCapabilities = ToMask(RenderFeatureCapability::Graphics) |
                                       ToMask(RenderFeatureCapability::RayTracing);
        RenderPassRecordContext context;
        const auto readiness = [&]
        {
            adapter.SetRecordContext(context);
            adapter.Prepare(feature);
            return adapter.ResolveReadiness();
        };
        EXPECT_EQ(context.sceneGISampling.Flags(), 0u);
        context.enableSceneGI = context.requiresDiffuseSurfaceData = true;
        context.sceneGISampling.shareReceivers = true;
        EXPECT_TRUE(readiness().implementationSupported);
        context.diffuseGISamplesPerPixel = 2;
        EXPECT_FALSE(readiness().implementationSupported);
        context.diffuseGISamplesPerPixel = 1;
        context.litReflections = true;
        EXPECT_FALSE(readiness().implementationSupported);
        context.litReflections = false;
        context.diffuseGIDiagnosticView = RenderDiffuseGIDiagnosticView::RawDiffuse;
        EXPECT_FALSE(readiness().implementationSupported);
        context.diffuseGIDiagnosticView = RenderDiffuseGIDiagnosticView::Beauty;
        context.sceneGISampling.compareOpacity = true;
        EXPECT_FALSE(readiness().implementationSupported);
        context.sceneGISampling.auditMasks = context.sceneGISampling.opacityOnly = true;
        EXPECT_TRUE(readiness().implementationSupported);
        context.enableSceneGI = false;
        EXPECT_FALSE(readiness().implementationSupported);
        context.requiresDiffuseSurfaceData = false;
        EXPECT_FALSE(readiness().implementationSupported);
        // The renderer retires the last receiver with no active sampling request.
        context.sceneGISampling = {};
        feature.hardwareCapabilities = ToMask(RenderFeatureCapability::Graphics);
        const auto retired = readiness();
        EXPECT_TRUE(retired.implementationSupported);
        EXPECT_TRUE(retired.hardwareSupported);
        EXPECT_TRUE(retired.pipelineReady);
    }

    TEST_F(SceneGIHistoryValidation, StableLightCountDoesNotConcealChangedSelectionOrShadows)
    {
        Reject([](auto& frame) { ++frame.sceneLights.contentKey; });
        Reject([](auto& frame) { frame.sceneLights.directionalCastsShadows = true; });
        Reject([](auto& frame) { frame.sceneLights.spotMask[0] ^= 1; });
        Reject([](auto& frame) { frame.sceneLights.pointMask[0] ^= 1; });
        Reject([](auto& frame) { ++frame.sceneLights.pointCount; });
        Reject([](auto& frame) { frame.pointLights.enabled = true; });
        Reject([](auto& frame) { frame.pointLight.lightId = 1; });
        Reject([](auto& frame) { frame.splitPointLight = true; });
    }

    TEST_F(SceneGIHistoryValidation, RejectsResourceMaterialGeometryAndEnvironmentDrift)
    {
        Reject([](auto& frame) { ++frame.resourceRevision; });
        Reject([](auto& frame) { ++frame.sceneStructureHash; });
        Reject([](auto& frame) { frame.sceneStructureHash = 0; });
        Reject([](auto& frame) { ++frame.iblRevision; });
        Reject([](auto& frame) { frame.iblIntensity *= 2.0f; });
        Reject([](auto& frame) { ++frame.environmentTexture.value; });
        Reject([](auto& frame) { ++frame.environmentRange.baseMipLevel; });
        Reject([](auto& frame) { --frame.environmentRange.mipLevelCount; });
        Reject([](auto& frame) { ++frame.environmentRange.baseArrayLayer; });
        Reject([](auto& frame) { --frame.environmentRange.arrayLayerCount; });
        Reject([](auto& frame) { frame.environmentRange.aspect = RHITextureAspect::Depth; });
        Reject([](auto& frame) { ++frame.exposureConfigurationHash; });
        Reject([](auto& frame) { frame.exposureMode = RenderExposureMode::ManualEV100; });
        Reject([](auto& frame) { frame.depthProjection.x = std::numeric_limits<float32>::quiet_NaN(); });
        previous.resourceRevision = current.resourceRevision = 0;
        EXPECT_EQ(Select(), Mode::Disabled);
    }

    TEST_F(SceneGIHistoryValidation, OnlyExactPriorQualifiedPresentationMaySupplyHistory)
    {
        Reject([](auto& frame) { ++frame.sceneReceipt.databaseInstanceId; });
        Reject([](auto& frame) { ++frame.sceneReceipt.completedPresentedFrameSequence; });
        Reject([](auto& frame) { ++frame.sceneReceipt.appliedSceneRevision; });
        Reject([](auto& frame) { frame.sceneReceipt.canonicalMutationDigest = 0; });
        Reject([](auto& frame)
        {
            ++frame.identity.previousFrame.sceneRevision;
            ++frame.sceneReceipt.requiredSceneRevision;
            ++frame.sceneReceipt.appliedSceneRevision;
            frame.sceneReceipt.databaseTransition = RenderSceneDatabaseTransition::Incremental;
            frame.sceneReceipt.mutations.primitives.upsertCount = 1;
        });
        Reject([](auto& frame)
        {
            ++frame.identity.previousFrame.frameSequence;
            ++frame.sceneReceipt.completedPresentedFrameSequence;
        });
        Reject([](auto& frame) { ++frame.identity.cameraCutRevision; });
        Reject([](auto& frame) { ++frame.identity.temporalEpoch; });
        Reject([](auto& frame) { ++frame.identity.view.cameraEntityPacked; });
        inputs.historyResetReasons = RenderHistoryResetReason::CameraCut;
        EXPECT_EQ(Select(), Mode::Disabled);
        inputs.historyResetReasons = RenderHistoryResetReason::None;
        previous.qualifiedPresentation = false;
        EXPECT_EQ(Select(), Mode::Disabled);
    }

    TEST_F(SceneGIHistoryValidation, ExposureProofMatchesExactProducerForManualAndHistogram)
    {
        RenderGraph graph;
        RenderPassRecordContext context;
        context.enableSceneGI = true;
        context.identity = {&graph, graph.GetGraphIdentity(), graph.GetRecordingGeneration(), 102, 0, 1};
        context.view.exposureState = {.index = 13, .graphIdentity = graph.GetGraphIdentity(),
                                     .recordingGeneration = graph.GetRecordingGeneration()};
        context.view.exposureStateSchemaVersion = SceneTextures::ExposureStateSchemaVersion;
        context.view.exposureStateStride = SceneTextures::ExposureStateStride;
        context.view.exposureStateConfigurationHash = 73;
        context.view.exposureStateContentHash = 99;
        inputs.exposureState = context.view.exposureState;
        LightingOutputs lighting;
        lighting.exposureState = inputs.exposureState;
        lighting.exposureStateContentHash = inputs.exposureStateContentHash;
        DiffuseGIHistory history;
        history.Prepare(current.identity.previousFrame, current.identity.view, inputs);
        for (const auto mode : {RenderExposureMode::ManualEV100, RenderExposureMode::HistogramAuto})
        {
            lighting.exposureStateMetadata = {SceneTextures::ExposureStateSchemaVersion,
                SceneTextures::ExposureStateStride, mode, 73};
            context.view.exposureStateMode = mode;
            EXPECT_TRUE(MatchesSceneGIExposure(context, lighting));
            EXPECT_TRUE(history.MatchesPreparedExposure(context));
            ++lighting.exposureStateMetadata.configurationHash;
            EXPECT_FALSE(MatchesSceneGIExposure(context, lighting));
            --lighting.exposureStateMetadata.configurationHash;
            ++lighting.exposureState.recordingGeneration;
            EXPECT_FALSE(MatchesSceneGIExposure(context, lighting));
            --lighting.exposureState.recordingGeneration;
            ++lighting.exposureStateContentHash;
            EXPECT_FALSE(MatchesSceneGIExposure(context, lighting));
            --lighting.exposureStateContentHash;
        }
        ++context.view.exposureStateContentHash;
        EXPECT_FALSE(history.MatchesPreparedExposure(context));
        RenderFeatureGraphBuilder builder(graph);
        RGTextureHandle output;
        std::string reason;
        EXPECT_FALSE(history.Record(builder, context, current.identity.previousFrame, current.identity.view,
                                    output, reason, {}, nullptr, 41));
        EXPECT_FALSE(output.IsValid());
        EXPECT_NE(reason.find("exposure"), std::string::npos);
        EXPECT_TRUE(history.RequiresCommit());
        EXPECT_FALSE(history.CanCommit(current.identity));
        EXPECT_FALSE(history.Commit(current.identity));
        history.Abandon();
        EXPECT_FALSE(history.RequiresCommit());
    }
}
