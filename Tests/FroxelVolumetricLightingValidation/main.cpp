#include "Render/Lighting/LightingFramePlan.h"
#include "Render/Lighting/FroxelVolumetricLighting.h"
#include "Render/Lighting/VolumetricLightingFramePlan.h"
#include "RenderContracts/RenderFrameValidation.h"

#include <gtest/gtest.h>

#include <limits>

namespace RVX
{
class FroxelVolumetricLightingTestAccess
{
public:
    static void Export(RenderGraphBuilder& builder, RGTextureHandle historyRead,
                       RGTextureHandle historyWrite, RGTextureHandle neutral, bool bound)
    {
        FroxelVolumetricLighting::ExportPersistentTextures(
            builder, historyRead, historyWrite, neutral, bound);
    }

    static void StageHistory(FroxelVolumetricLighting& lighting,
                             const RenderViewHistoryIdentity& identity, uint64 plan)
    {
        lighting.m_pendingHistoryIdentity = identity;
        lighting.m_pendingVolumetricPlanIdentity = plan;
        lighting.m_hasPendingHistory = true;
        lighting.m_pendingHistorySubmissionAccepted = true;
    }

    static void StagePolicy(FroxelVolumetricLighting& lighting,
                            const RenderViewHistoryIdentity& identity,
                            const VolumetricLightingFramePlan& plan)
    {
        StageHistory(lighting, identity, plan.GetIdentityHash());
        lighting.m_pendingHistoryPolicy = FroxelVolumetricLighting::HistoryPolicy(plan);
    }

    static void SetAccess(FroxelVolumetricLighting& lighting,
                          const RHITextureAccessSnapshot& computeRead,
                          const RHITextureAccessSnapshot& pixelRead)
    {
        lighting.m_historyAccess = {computeRead, pixelRead};
        lighting.m_neutralShadowAccess = computeRead;
        lighting.m_historyValid = true;
    }

    static const auto& GetHistoryAccess(const FroxelVolumetricLighting& lighting)
    {
        return lighting.m_historyAccess;
    }

    static const auto& GetNeutralShadowAccess(const FroxelVolumetricLighting& lighting)
    {
        return lighting.m_neutralShadowAccess;
    }
};
namespace
{
    [[nodiscard]] RenderFrameIdentity MakeFrameIdentity(uint64 sequence = 8)
    {
        return {
            .frameSequence = sequence,
            .sceneRevision = 17,
            .surfaceGeneration = 23,
            .configurationRevision = 29,
        };
    }

    [[nodiscard]] RenderViewIdentity MakeViewIdentity()
    {
        return {
            .sceneRuntimeId = 31,
            .cameraEntityPacked = 0x0000000B00000007ULL,
            .subViewIndex = 0,
            .role = ViewRole::Main,
        };
    }

    [[nodiscard]] LightingFramePlan MakeLightingPlan(
        RenderQualityTier quality = RenderQualityTier::High,
        uint64 sequence = 8, uint32 cascades = 0)
    {
        LightingFramePlanRequest request;
        if (cascades)
            request.csm = {true, true, cascades, 41};
        request.frameIdentity = MakeFrameIdentity(sequence);
        request.viewIdentity = MakeViewIdentity();
        request.sceneLightStateHash = 37;
        request.lightingConfigurationRevision = 41;
        request.qualityRevision = 43;
        request.quality = quality;
        request.pointLightCapacity = 4;
        request.spotLightCapacity = 4;
        request.lightCandidates = {
            {.lightId = 47,
             .type = RenderLightType::Directional,
             .priority = 2,
             .direction = {0.0f, -1.0f, 0.0f},
             .color = {1.0f, 0.95f, 0.90f},
             .normalizedIntensity = 120000.0f,
             .castsShadows = true},
            {.lightId = 53,
             .type = RenderLightType::Point,
             .priority = 1,
             .position = {1.0f, 2.0f, 3.0f},
             .normalizedIntensity = 10.0f,
             .range = 12.0f,
             .castsShadows = true},
        };
        const LightingFramePlanBuildResult built =
            LightingFramePlanBuilder{}.Build(request);
        EXPECT_TRUE(built.Succeeded()) << built.diagnostic;
        return built.plan;
    }

    [[nodiscard]] RenderViewHistoryIdentity MakeCompatibleHistoryIdentity(
        uint64 sequence = 7)
    {
        RenderViewHistoryIdentity history;
        history.previousFrame = MakeFrameIdentity(sequence);
        history.view = MakeViewIdentity();
        history.extent = {1920, 1080};
        history.familyId = 59;
        history.worldRevision = 61;
        history.temporalEpoch = 67;
        history.formatRevision = 71;
        history.surfaceGeneration = history.previousFrame.surfaceGeneration;
        history.cameraCutRevision = 73;
        return history;
    }

    [[nodiscard]] VolumetricLightingFramePlanRequest MakeRequest(
        RenderQualityTier quality = RenderQualityTier::High)
    {
        VolumetricLightingFramePlanRequest request;
        request.frameIdentity = MakeFrameIdentity();
        request.viewIdentity = MakeViewIdentity();
        request.outputExtent = {1920, 1080};
        request.quality = quality;
        request.settings.enabled = true;
        request.settings.density = 0.025f;
        request.settings.enableDirectionalShadowing = false;
        request.settings.enableLocalShadowing = false;
        request.settings.enableTemporalReprojection = false;
        request.historyResetReasons = RenderHistoryResetReason::None;
        return request;
    }

    struct FroxelShadowFixture
    {
        RenderGraph graph;
        RenderPassRecordIdentity identity{&graph, graph.GetGraphIdentity(), graph.GetRecordingGeneration(), 8, 0, 11};
        ViewData view;
        LightingFramePlan lighting;
        DirectionalShadowRecordOutput shadow;
        VolumetricLightingFramePlanRequest request = MakeRequest();
        FroxelVolumetricLightingInputs inputs;

        explicit FroxelShadowFixture(uint32 count = 3)
            : lighting(MakeLightingPlan(RenderQualityTier::High, 8, count))
        {
            request.settings.enableDirectionalShadowing = true;
            request.settings.maxDistanceMeters = 24.0f;
            view.nearPlane = 1.0f;
            view.farPlane = 201.0f;
            shadow.identity = identity;
            shadow.lightingPlanIdentity = lighting.GetIdentityHash();
            shadow.enabled = true;
            shadow.shadowMapSize = 128;
            shadow.shadowBias = 0.002f;
            shadow.cascadeBlendRatio = 0.15f;
            auto desc = RHITextureDesc::DepthStencil(128, 128, RHIFormat::D32_FLOAT);
            desc.arraySize = std::max(2u, count);
            shadow.shadowMap = graph.CreateTexture(desc);
            for (uint32 i = 0; i < count; ++i)
            {
                Mat4 matrix(1.0f);
                matrix[3][0] = static_cast<float32>(i + 1);
                matrix[1][2] = 0.25f;
                shadow.cascadeViewProjections.push_back(matrix);
                shadow.cascadeSplitDepths.push_back(0.125f * (i + 1));
            }
        }

        bool Bind()
        {
            return inputs.BindShadowSources(lighting, identity, view, shadow, {}, request);
        }
    };

    TEST(FroxelVolumetricLightingValidation, SealsActualCascadeMatricesAndCameraForwardDistances)
    {
        for (uint32 count = 1; count <= 4; ++count)
        {
            FroxelShadowFixture fixture(count);
            ASSERT_TRUE(fixture.Bind());
            const auto built = VolumetricLightingFramePlanBuilder{}.Build(fixture.lighting, fixture.request);
            ASSERT_TRUE(built.Succeeded()) << built.diagnostic;
            ASSERT_TRUE(fixture.inputs.MatchesShadowPlan(fixture.graph, built.plan));
            const auto& data = fixture.inputs.directional;
            EXPECT_EQ(data.directionalParams, Vec4(static_cast<float32>(count), 0.002f, 0.15f, 0.0f));
            for (uint32 i = 0; i < 4; ++i)
            {
                EXPECT_EQ(data.directionalViewProjections[i], i < count
                    ? fixture.shadow.cascadeViewProjections[i] : Mat4(0.0f));
                EXPECT_FLOAT_EQ(data.directionalSplitDepths[i], i < count ? 1.0f + 25.0f * (i + 1) : 0.0f);
            }
            // A changed graph, texture, matrix, split or bias cannot reuse the old plan pin.
            RenderGraph foreign;
            EXPECT_FALSE(fixture.inputs.MatchesShadowPlan(foreign, built.plan));
            fixture.shadow.cascadeViewProjections[0][3][0] += 1.0f;
            EXPECT_FLOAT_EQ(data.directionalViewProjections[0][3][0], 1.0f);
            ASSERT_TRUE(fixture.Bind());
            EXPECT_FALSE(fixture.inputs.MatchesShadowPlan(fixture.graph, built.plan));
            fixture.shadow.cascadeViewProjections[0][3][0] -= 1.0f;
            ASSERT_TRUE(fixture.Bind());
            auto changed = fixture.inputs;
            changed.directional.directionalSplitDepths.x += 1.0f;
            EXPECT_FALSE(changed.MatchesShadowPlan(fixture.graph, built.plan));
            changed = fixture.inputs;
            changed.directional.directionalParams.y += 0.005f;
            EXPECT_FALSE(changed.MatchesShadowPlan(fixture.graph, built.plan));
        }
    }

    TEST(FroxelVolumetricLightingValidation, FiniteNegativeShadowBiasMatchesZeroWithoutEditingTheSurface)
    {
        FroxelShadowFixture fixture;
        fixture.shadow.shadowBias = -0.1f;
        ASSERT_TRUE(fixture.Bind());
        EXPECT_FLOAT_EQ(fixture.shadow.shadowBias, -0.1f);
        EXPECT_FLOAT_EQ(fixture.inputs.directional.directionalParams.y, 0.0f);
        const auto negative = VolumetricLightingFramePlanBuilder{}.Build(fixture.lighting, fixture.request);
        ASSERT_TRUE(negative.Succeeded()) << negative.diagnostic;
        EXPECT_TRUE(fixture.inputs.MatchesShadowPlan(fixture.graph, negative.plan));
        fixture.shadow.shadowBias = 0.0f;
        ASSERT_TRUE(fixture.Bind());
        const auto zero = VolumetricLightingFramePlanBuilder{}.Build(fixture.lighting, fixture.request);
        ASSERT_TRUE(zero.Succeeded());
        EXPECT_EQ(negative.plan.GetIdentityHash(), zero.plan.GetIdentityHash());
        fixture.shadow.shadowBias = 0.001f;
        ASSERT_TRUE(fixture.Bind());
        EXPECT_FLOAT_EQ(fixture.inputs.directional.directionalParams.y, 0.001f);
        EXPECT_FALSE(fixture.inputs.MatchesShadowPlan(fixture.graph, zero.plan));
    }

    TEST(FroxelVolumetricLightingValidation, RejectsInvalidOrInconsistentCascadeSources)
    {
        const auto reject = [](auto mutate)
        {
            FroxelShadowFixture fixture;
            ASSERT_TRUE(fixture.Bind());
            mutate(fixture);
            EXPECT_FALSE(fixture.Bind());
            EXPECT_FALSE(fixture.inputs.directionalShadowEnabled);
            EXPECT_FALSE(fixture.inputs.directionalShadowMap.IsValid());
            EXPECT_EQ(fixture.inputs.directional.directionalParams, Vec4(0.0f));
            EXPECT_EQ(fixture.request.directionalShadowIdentityHash, 0u);
        };
        reject([](auto& f) { f.shadow.enabled = false; });
        reject([](auto& f) { ++f.shadow.identity.frameSequence; });
        reject([](auto& f) { ++f.shadow.lightingPlanIdentity; });
        reject([](auto& f) { ++f.shadow.shadowMap.recordingGeneration; });
        reject([](auto& f) { f.shadow.shadowMap = {}; });
        reject([](auto& f) { f.shadow.shadowMap = f.shadow.shadowMap.Subresource(0, 0); });
        reject([](auto& f) { ++f.shadow.shadowMapSize; });
        reject([](auto& f) { f.shadow.cascadeSplitDepths.pop_back(); });
        reject([](auto& f) { f.shadow.cascadeViewProjections.pop_back(); f.shadow.cascadeSplitDepths.pop_back(); });
        reject([](auto& f) { f.shadow.cascadeViewProjections[1] = Mat4(0.0f); });
        reject([](auto& f) { f.shadow.cascadeViewProjections[0][2][1] = std::numeric_limits<float>::infinity(); });
        reject([](auto& f) { f.shadow.cascadeSplitDepths[1] = std::numeric_limits<float>::quiet_NaN(); });
        reject([](auto& f) { f.shadow.cascadeSplitDepths.front() = 0.0f; });
        reject([](auto& f) { f.shadow.cascadeSplitDepths[1] = f.shadow.cascadeSplitDepths[0]; });
        reject([](auto& f) { f.shadow.cascadeSplitDepths.back() = 1.1f; });
        reject([](auto& f) { f.shadow.shadowBias = std::numeric_limits<float>::quiet_NaN(); });
        reject([](auto& f) { f.shadow.shadowBias = -std::numeric_limits<float>::infinity(); });
        reject([](auto& f) { f.shadow.shadowBias = std::numeric_limits<float>::infinity(); });
        reject([](auto& f) { f.shadow.cascadeBlendRatio = 1.1f; });
        reject([](auto& f) { f.view.farPlane = f.view.nearPlane; });
        for (uint32 layers : {1u, 2u, 4u})
            reject([layers](auto& f)
            {
                auto desc = RHITextureDesc::DepthStencil(128, 128, RHIFormat::D32_FLOAT);
                desc.arraySize = layers;
                f.shadow.shadowMap = f.graph.CreateTexture(desc);
            });
        reject([](auto& f)
        {
            auto desc = RHITextureDesc::Texture2D(128, 128, RHIFormat::RGBA16_FLOAT,
                                                  RHITextureUsage::ShaderResource);
            desc.arraySize = 3;
            f.shadow.shadowMap = f.graph.CreateTexture(desc);
        });
    }

    TEST(FroxelVolumetricLightingValidation, AValidViewHistoryCanRequireALocalMediumReset)
    {
        FroxelShadowFixture fixture;
        fixture.request.settings.enableTemporalReprojection = true;
        fixture.request.historyResetReasons = RenderHistoryResetReason::HistoryUnavailable;
        ASSERT_TRUE(fixture.Bind());
        const auto first = VolumetricLightingFramePlanBuilder{}.Build(fixture.lighting, fixture.request);
        ASSERT_TRUE(first.Succeeded());
        FroxelVolumetricLighting lighting;
        const auto prior = MakeCompatibleHistoryIdentity(8);
        FroxelVolumetricLightingTestAccess::StagePolicy(lighting, prior, first.plan);
        ASSERT_TRUE(lighting.CommitHistoryAfterPresent(prior, first.plan.GetIdentityHash()));

        auto next = MakeRequest();
        next.frameIdentity = MakeFrameIdentity(9);
        next.historyIdentity = prior;
        next.historyResetReasons = RenderHistoryResetReason::None;
        next.settings = fixture.request.settings;
        next.settings.enableDirectionalShadowing = false;
        const auto scene = MakeLightingPlan(RenderQualityTier::High, 9, 3);
        const auto offered = VolumetricLightingFramePlanBuilder{}.Build(scene, next);
        ASSERT_TRUE(offered.Succeeded()) << offered.diagnostic;
        ASSERT_TRUE(offered.plan.UsesTemporalHistory());
        ASSERT_TRUE(lighting.HasCompatibleCommittedHistory(prior));
        ASSERT_FALSE(lighting.HasCompatibleHistoryPolicy(offered.plan));
        next.historyIdentity = {};
        next.historyResetReasons = RenderHistoryResetReason::HistoryUnavailable;
        const auto cold = VolumetricLightingFramePlanBuilder{}.Build(scene, next);
        ASSERT_TRUE(cold.Succeeded());
        EXPECT_FALSE(cold.plan.UsesTemporalHistory());
        EXPECT_EQ(cold.plan.GetHistoryResetReasons(), RenderHistoryResetReason::HistoryUnavailable);
        EXPECT_NE(cold.plan.GetIdentityHash(), offered.plan.GetIdentityHash());
    }

    TEST(FroxelVolumetricLightingValidation, PresentationGatesMediumAndShadowPolicyHistory)
    {
        FroxelShadowFixture fixture;
        ASSERT_TRUE(fixture.Bind());
        const auto a = VolumetricLightingFramePlanBuilder{}.Build(fixture.lighting, fixture.request);
        ASSERT_TRUE(a.Succeeded());
        FroxelVolumetricLighting lighting;
        const auto candidate = MakeCompatibleHistoryIdentity(8);
        FroxelVolumetricLightingTestAccess::StagePolicy(lighting, candidate, a.plan);
        EXPECT_FALSE(lighting.HasCompatibleHistoryPolicy(a.plan));
        ASSERT_TRUE(lighting.CommitHistoryAfterPresent(candidate, a.plan.GetIdentityHash()));
        EXPECT_TRUE(lighting.HasCompatibleHistoryPolicy(a.plan));
        fixture.request.settings.enableDirectionalShadowing = false;
        ASSERT_TRUE(fixture.Bind());
        const auto b = VolumetricLightingFramePlanBuilder{}.Build(fixture.lighting, fixture.request);
        ASSERT_TRUE(b.Succeeded());
        EXPECT_FALSE(lighting.HasCompatibleHistoryPolicy(b.plan));
        FroxelVolumetricLightingTestAccess::StagePolicy(lighting, candidate, b.plan);
        ASSERT_TRUE(lighting.AbandonPendingHistory(candidate, b.plan.GetIdentityHash()));
        EXPECT_TRUE(lighting.HasCompatibleHistoryPolicy(a.plan));
        EXPECT_FALSE(lighting.HasCompatibleHistoryPolicy(b.plan));
        lighting.ResetHistory();
        EXPECT_FALSE(lighting.HasCompatibleHistoryPolicy(a.plan));
    }

    TEST(FroxelVolumetricLightingValidation,
         QualityTiersResolveStableBoundedGridDimensions)
    {
        struct ExpectedGrid
        {
            RenderQualityTier quality;
            uint32 tileSize;
            uint32 depthSlices;
            uint64 froxelCount;
        };
        constexpr ExpectedGrid expected[] = {
            {RenderQualityTier::Low, 16, 32, 261120},
            {RenderQualityTier::Medium, 12, 48, 691200},
            {RenderQualityTier::High, 8, 64, 2073600},
            {RenderQualityTier::Ultra, 8, 96, 3110400},
        };

        for (const ExpectedGrid& item : expected)
        {
            const FroxelGridResolution resolved = ResolveFroxelGridMetadata(
                {1920, 1080}, item.quality);
            ASSERT_TRUE(resolved.Succeeded()) <<
                GetFroxelGridResolutionCodeName(resolved.code);
            EXPECT_EQ(resolved.metadata.tileSizePixels, item.tileSize);
            EXPECT_EQ(resolved.metadata.froxelWidth,
                      1920U / item.tileSize +
                          (1920U % item.tileSize == 0U ? 0U : 1U));
            EXPECT_EQ(resolved.metadata.froxelHeight,
                      1080U / item.tileSize +
                          (1080U % item.tileSize == 0U ? 0U : 1U));
            EXPECT_EQ(resolved.metadata.depthSliceCount, item.depthSlices);
            EXPECT_EQ(resolved.metadata.froxelCount, item.froxelCount);
            EXPECT_TRUE(resolved.metadata.IsValid());
        }
    }

    TEST(FroxelVolumetricLightingValidation,
         GridRejectsInvalidQualityAndBoundedCapacityOverflow)
    {
        const FroxelGridResolution invalidQuality = ResolveFroxelGridMetadata(
            {320, 180}, static_cast<RenderQualityTier>(255));
        EXPECT_EQ(invalidQuality.code, FroxelGridResolutionCode::InvalidQuality);

        const FroxelGridResolution capacityExceeded = ResolveFroxelGridMetadata(
            {4096, 4096}, RenderQualityTier::Ultra);
        EXPECT_EQ(capacityExceeded.code,
                  FroxelGridResolutionCode::CapacityExceeded);

        const FroxelGridResolution minimum = ResolveFroxelGridMetadata(
            {1, 1}, RenderQualityTier::Low);
        ASSERT_TRUE(minimum.Succeeded());
        EXPECT_EQ(minimum.metadata.froxelWidth, 1U);
        EXPECT_EQ(minimum.metadata.froxelHeight, 1U);
        EXPECT_EQ(minimum.metadata.depthSliceCount, 32U);
        EXPECT_EQ(minimum.metadata.froxelCount, 32U);
    }

    TEST(FroxelVolumetricLightingValidation,
         FrameSettingsRejectNonFiniteAndNegativeVolumetricValues)
    {
        RenderFrameSettings settings;
        EXPECT_TRUE(IsValidRenderFrameSettings(settings));

        settings.volumetricLighting.density =
            std::numeric_limits<float32>::quiet_NaN();
        EXPECT_FALSE(IsValidRenderFrameSettings(settings));

        settings.volumetricLighting = {};
        settings.volumetricLighting.anisotropy = -1.0f;
        EXPECT_FALSE(IsValidRenderFrameSettings(settings));

        settings.volumetricLighting = {};
        settings.volumetricLighting.heightFogFalloffPerMeter = -0.01f;
        EXPECT_FALSE(IsValidRenderFrameSettings(settings));
    }

    TEST(FroxelVolumetricLightingValidation,
         ZeroDensityBuildsAnExactIdentityWithoutShadowOrHistoryInputs)
    {
        const LightingFramePlan lightingPlan = MakeLightingPlan();
        VolumetricLightingFramePlanRequest request = MakeRequest();
        request.settings.density = 0.0f;
        request.settings.enableTemporalReprojection = true;
        request.settings.enableDirectionalShadowing = true;
        request.settings.enableLocalShadowing = true;
        request.historyResetReasons =
            RenderHistoryResetReason::HistoryUnavailable;

        const VolumetricLightingFramePlanBuildResult built =
            VolumetricLightingFramePlanBuilder{}.Build(lightingPlan, request);
        ASSERT_TRUE(built.Succeeded()) << built.diagnostic;
        EXPECT_EQ(built.code, VolumetricLightingFramePlanCode::Identity);
        EXPECT_TRUE(built.plan.IsIdentityOutput());
        EXPECT_FALSE(built.plan.UsesTemporalHistory());
        EXPECT_EQ(built.plan.GetHistoryResetReasons(),
                  RenderHistoryResetReason::None);
        EXPECT_EQ(built.plan.GetInputReadiness(),
                  VolumetricLightingInputReadiness{});
        EXPECT_TRUE(built.plan.IsValid());
    }

    TEST(FroxelVolumetricLightingValidation, ProducerExposureRejectsWrongShapeGenerationAndIdentity)
    {
        const auto scene = MakeLightingPlan();
        const auto built = VolumetricLightingFramePlanBuilder{}.Build(scene, MakeRequest());
        ASSERT_TRUE(built.Succeeded()) << built.diagnostic;
        ASSERT_FALSE(built.plan.IsIdentityOutput());
        RenderGraph graph;
        RHIBufferDesc desc;
        desc.size = desc.stride = SceneTextures::ExposureStateStride;
        desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        ViewData view{};
        view.frameNumber = built.plan.GetFrameIdentity().frameSequence;
        view.exposureStateSchemaVersion = SceneTextures::ExposureStateSchemaVersion;
        view.exposureStateStride = SceneTextures::ExposureStateStride;
        view.exposureStateConfigurationHash = 71u;
        view.exposureStateContentHash = 73u;
        FroxelVolumetricLightingInputs inputs;
        EXPECT_FALSE(inputs.BindProducerExposure(graph, view, built.plan));
        view.exposureState = graph.CreateBuffer(desc);
        ASSERT_TRUE(inputs.BindProducerExposure(graph, view, built.plan));
        EXPECT_EQ(inputs.exposureStateContentHash, 73u);
        EXPECT_TRUE(inputs.MatchesProducerExposure(graph, view, built.plan));

        const auto reject = [&](auto mutate)
        {
            ViewData wrong = view;
            mutate(wrong);
            EXPECT_FALSE(inputs.MatchesProducerExposure(graph, wrong, built.plan));
            auto stale = inputs;
            EXPECT_FALSE(stale.BindProducerExposure(graph, wrong, built.plan));
            EXPECT_FALSE(stale.exposureState.IsValid());
            EXPECT_EQ(stale.exposureStateContentHash, 0u);
            EXPECT_FALSE(stale.exposureMetadata.IsValid());
        };
        reject([](auto& v) { v.exposureState = {}; });
        reject([](auto& v) { ++v.frameNumber; });
        reject([](auto& v) { ++v.exposureState.graphIdentity; });
        reject([](auto& v) { ++v.exposureState.recordingGeneration; });
        reject([](auto& v) { v.exposureState = v.exposureState.Range(0, 48); });
        reject([](auto& v) { v.exposureState.rangeSize = 16; });
        reject([](auto& v) { v.exposureStateContentHash = 0; });
        reject([](auto& v) { v.exposureStateConfigurationHash = 0; });
        reject([](auto& v) { ++v.exposureStateSchemaVersion; });
        reject([](auto& v) { v.exposureStateStride = 16; });
        reject([](auto& v) { v.exposureStateMode = static_cast<RenderExposureMode>(255); });
        RenderGraph other;
        reject([&](auto& v) { v.exposureState = other.CreateBuffer(desc); });
        for (uint64 size : {16u, 96u})
        {
            auto invalid = desc;
            invalid.size = size;
            invalid.stride = size == 16 ? 16u : 48u;
            reject([&](auto& v) { v.exposureState = graph.CreateBuffer(invalid); });
        }
        auto wrongStride = desc;
        wrongStride.stride = 16;
        reject([&](auto& v) { v.exposureState = graph.CreateBuffer(wrongStride); });
        auto wrongUsage = desc;
        wrongUsage.usage = RHIBufferUsage::ShaderResource;
        reject([&](auto& v) { v.exposureState = graph.CreateBuffer(wrongUsage); });

        auto changed = inputs;
        ++changed.exposureStateContentHash;
        EXPECT_FALSE(changed.MatchesProducerExposure(graph, view, built.plan));
        changed = inputs;
        changed.exposureState = graph.CreateBuffer(desc);
        EXPECT_FALSE(changed.MatchesProducerExposure(graph, view, built.plan));
        changed = inputs;
        changed.pointLights = view.exposureState;
        EXPECT_FALSE(changed.MatchesProducerExposure(graph, view, built.plan));
    }

    TEST(FroxelVolumetricLightingValidation, DisabledAndZeroDensityNeverReadProducerExposure)
    {
        const auto scene = MakeLightingPlan();
        RenderGraph graph;
        RenderFeatureGraphBuilder builder(graph);
        FroxelVolumetricLighting lighting;
        FroxelVolumetricLightingInputs inputs;
        inputs.sourceSceneColor = graph.CreateTexture(RHITextureDesc::RenderTarget(
            1920, 1080, RHIFormat::RGBA16_FLOAT));
        inputs.historyCandidate = MakeCompatibleHistoryIdentity(8);
        ViewData view{};
        for (const bool enabled : {false, true})
        {
            auto request = MakeRequest();
            request.settings.enabled = enabled;
            request.settings.density = enabled ? 0.0f : 0.025f;
            const auto built = VolumetricLightingFramePlanBuilder{}.Build(scene, request);
            ASSERT_TRUE(built.Succeeded());
            ASSERT_TRUE(built.plan.IsIdentityOutput());
            // A reused input object must not carry forward any prior exposure.
            inputs.exposureState.index = 17;
            inputs.exposureStateContentHash = 19u;
            ASSERT_TRUE(inputs.BindProducerExposure(graph, view, built.plan));
            EXPECT_FALSE(inputs.exposureState.IsValid());
            EXPECT_TRUE(inputs.MatchesProducerExposure(graph, view, built.plan));
            const auto result = lighting.AddToGraph(builder, view, built.plan, inputs);
            EXPECT_TRUE(result.IsIdentityOutput());
            EXPECT_TRUE(lighting.GetLastStats().failureDiagnostic.empty());
            EXPECT_EQ(graph.GetRecordedPassCount(), 0u);
            EXPECT_FALSE(lighting.HasPendingResourceSubmission());
        }
    }

    TEST(FroxelVolumetricLightingValidation,
         ReconstructedDepthSamplesLogarithmicSliceBoundaries)
    {
        constexpr float nearDepth = 0.05f;
        constexpr float farDepth = 180.0f;
        constexpr uint32 slices = 64;
        EXPECT_FLOAT_EQ(0.0f, ResolveFroxelDepthCoordinate(nearDepth, nearDepth, farDepth, slices));
        EXPECT_FLOAT_EQ(1.0f - 0.5f / slices,
                        ResolveFroxelDepthCoordinate(farDepth, nearDepth, farDepth, slices));
        constexpr float boundary = 0.5f;
        const float depth = nearDepth * std::pow(farDepth / nearDepth, boundary);
        EXPECT_NEAR(boundary - 0.5f / slices,
                    ResolveFroxelDepthCoordinate(depth, nearDepth, farDepth, slices), 1.0e-6f);

        // Direct device-depth sampling would place two-metre geometry almost
        // at the back of the grid. This configuration lies before halfway.
        EXPECT_LT(ResolveFroxelDepthCoordinate(2.0f, nearDepth, farDepth, slices), 0.5f);
    }

    TEST(FroxelVolumetricLightingValidation, TemporalStageExportsBothHistoriesAndOnlyBoundNeutralShadow)
    {
        // Query the graph definition produced by the actual Froxel export
        // helper. The queue-plan test separately records the paired barriers.
        for (const bool bound : {false, true})
        {
            SCOPED_TRACE(bound);
            RenderGraph graph;
            auto desc = RHITextureDesc::Texture2D(8, 4, RHIFormat::RGBA16_FLOAT,
                RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess);
            desc.dimension = RHITextureDimension::Texture3D;
            desc.depth = 4;
            const auto read = graph.CreateTexture(desc);
            const auto write = graph.CreateTexture(desc);
            auto neutralDesc = RHITextureDesc::Texture2D(1, 1, RHIFormat::R32_FLOAT,
                                                         RHITextureUsage::ShaderResource);
            neutralDesc.arraySize = 2;
            const auto neutral = graph.CreateTexture(neutralDesc);
            struct Data {};
            graph.AddPass<Data>(
                "FroxelVolumetricTemporalResolve", RenderGraphPassType::Compute,
                [=](RenderGraphBuilder& builder, Data&)
                {
                    FroxelVolumetricLightingTestAccess::Export(builder, read, write, neutral, bound);
                },
                [](const Data&, RHICommandContext&) {});
            const auto diagnostics = graph.GetDiagnostics();
            ASSERT_EQ(diagnostics.resources.size(), 3u);
            for (const auto handle : {read, write, neutral})
            {
                ASSERT_LT(handle.index, diagnostics.resources.size());
                const auto& resource = diagnostics.resources[handle.index];
                const bool expected = handle.index != neutral.index || bound;
                EXPECT_EQ(resource.hasExportAccess, expected);
                if (expected)
                {
                    EXPECT_EQ(resource.exportState, RHIResourceState::ShaderResource);
                    EXPECT_EQ(resource.exportAccess.domain, GPUQueueDomain::Graphics);
                }
            }
        }
    }

    TEST(FroxelVolumetricLightingValidation, DiscardAfterSubmissionPreservesPhysicalOwnershipAcrossDisable)
    {
        FroxelVolumetricLighting lighting;
        const auto terminal = MakeRHITextureAccessSnapshot(
            RHIResourceState::ShaderResource, RHIShaderStage::All, GPUQueueDomain::Graphics);
        // Seed post-submission state. Abandoning the image must not restore
        // the previous compute ownership or promote a new history identity.
        FroxelVolumetricLightingTestAccess::SetAccess(lighting, terminal, terminal);
        const auto candidate = MakeCompatibleHistoryIdentity(8);
        FroxelVolumetricLightingTestAccess::StageHistory(lighting, candidate, 47);
        ASSERT_TRUE(lighting.CanCommitHistoryAfterPresent(candidate, 47));
        ASSERT_TRUE(lighting.AbandonPendingHistory(candidate, 47));
        EXPECT_FALSE(lighting.HasCompatibleCommittedHistory(candidate));
        EXPECT_FALSE(lighting.CanCommitHistoryAfterPresent(candidate, 47));
        lighting.ResetHistory();
        EXPECT_FALSE(lighting.HasValidHistory());
        for (const auto& access : FroxelVolumetricLightingTestAccess::GetHistoryAccess(lighting))
            EXPECT_EQ(access, terminal);
        EXPECT_EQ(FroxelVolumetricLightingTestAccess::GetNeutralShadowAccess(lighting), terminal);
    }

    TEST(FroxelVolumetricLightingValidation, HistoryResetRetainsPhysicalTextureAccess)
    {
        FroxelVolumetricLighting lighting;
        const auto computeRead = MakeRHITextureAccessSnapshot(
            RHIResourceState::ShaderResource, RHIShaderStage::Compute, GPUQueueDomain::Compute);
        const auto pixelRead = MakeRHITextureAccessSnapshot(
            RHIResourceState::ShaderResource, RHIShaderStage::Pixel);
        ASSERT_NE(computeRead, pixelRead);
        FroxelVolumetricLightingTestAccess::SetAccess(lighting, computeRead, pixelRead);

        lighting.ResetHistory();

        EXPECT_FALSE(lighting.HasValidHistory());
        EXPECT_EQ(FroxelVolumetricLightingTestAccess::GetHistoryAccess(lighting)[0], computeRead);
        EXPECT_EQ(FroxelVolumetricLightingTestAccess::GetHistoryAccess(lighting)[1], pixelRead);
        EXPECT_EQ(FroxelVolumetricLightingTestAccess::GetNeutralShadowAccess(lighting), computeRead);
    }

    TEST(FroxelVolumetricLightingValidation,
         IdentityFramesThenFirstEnabledFrameInitializeBeforeTemporalReuse)
    {
        // The global frame history can exist while this feature was disabled.
        // Its first enabled frame must carry a reset rather than claiming that
        // global source as a valid froxel Texture3D; the following frame may
        // then reuse the newly committed feature-specific source.
        FroxelVolumetricLighting froxelLighting;
        for (const uint64 identitySequence : {8ULL, 9ULL})
        {
            VolumetricLightingFramePlanRequest identity = MakeRequest();
            identity.frameIdentity = MakeFrameIdentity(identitySequence);
            identity.settings.density = 0.0f;
            identity.settings.enableTemporalReprojection = true;
            identity.historyIdentity =
                MakeCompatibleHistoryIdentity(identitySequence - 1U);
            identity.historyResetReasons = RenderHistoryResetReason::None;
            const VolumetricLightingFramePlanBuildResult built =
                VolumetricLightingFramePlanBuilder{}.Build(
                    MakeLightingPlan(RenderQualityTier::High, identitySequence),
                    identity);
            ASSERT_TRUE(built.Succeeded()) << built.diagnostic;
            EXPECT_TRUE(built.plan.IsIdentityOutput());
            EXPECT_FALSE(built.plan.UsesTemporalHistory());
        }
        EXPECT_FALSE(froxelLighting.HasCompatibleCommittedHistory(
            MakeCompatibleHistoryIdentity(9)));

        VolumetricLightingFramePlanRequest firstEnabled = MakeRequest();
        firstEnabled.frameIdentity = MakeFrameIdentity(10);
        // A coordinator could offer frame 9 here, but no froxel history was
        // committed during the identity frames, so adapter policy supplies
        // HistoryUnavailable.
        firstEnabled.historyIdentity = MakeCompatibleHistoryIdentity(9);
        firstEnabled.settings.enableTemporalReprojection = true;
        firstEnabled.historyResetReasons =
            RenderHistoryResetReason::HistoryUnavailable;
        const VolumetricLightingFramePlanBuildResult initialized =
            VolumetricLightingFramePlanBuilder{}.Build(
                MakeLightingPlan(RenderQualityTier::High, 10), firstEnabled);
        ASSERT_TRUE(initialized.Succeeded()) << initialized.diagnostic;
        EXPECT_FALSE(initialized.plan.UsesTemporalHistory());
        EXPECT_FALSE(initialized.plan.GetHistoryIdentity().IsValid());
        EXPECT_TRUE(HasRenderHistoryResetReason(
            initialized.plan.GetHistoryResetReasons(),
            RenderHistoryResetReason::HistoryUnavailable));

        VolumetricLightingFramePlanRequest reused = MakeRequest();
        reused.frameIdentity = MakeFrameIdentity(11);
        reused.historyIdentity = MakeCompatibleHistoryIdentity(10);
        reused.settings.enableTemporalReprojection = true;
        reused.historyResetReasons = RenderHistoryResetReason::None;
        const VolumetricLightingFramePlanBuildResult reuse =
            VolumetricLightingFramePlanBuilder{}.Build(
                MakeLightingPlan(RenderQualityTier::High, 11), reused);
        ASSERT_TRUE(reuse.Succeeded()) << reuse.diagnostic;
        EXPECT_TRUE(reuse.plan.UsesTemporalHistory());
    }

    TEST(FroxelVolumetricLightingValidation,
         PlanHashIsDeterministicAndRejectsStalePinnedIdentities)
    {
        const LightingFramePlan lightingPlan = MakeLightingPlan();
        VolumetricLightingFramePlanRequest request = MakeRequest();
        const VolumetricLightingFramePlanBuildResult first =
            VolumetricLightingFramePlanBuilder{}.Build(lightingPlan, request);
        const VolumetricLightingFramePlanBuildResult second =
            VolumetricLightingFramePlanBuilder{}.Build(lightingPlan, request);
        ASSERT_TRUE(first.Succeeded()) << first.diagnostic;
        ASSERT_TRUE(second.Succeeded()) << second.diagnostic;
        EXPECT_EQ(first.plan.GetIdentityHash(), second.plan.GetIdentityHash());
        EXPECT_NE(first.plan.GetSettingsHash(), 0U);
        EXPECT_NE(first.plan.GetLightingPlanIdentity(), 0U);

        request.expectedLightingPlanIdentity =
            lightingPlan.GetIdentityHash() + 1U;
        const VolumetricLightingFramePlanBuildResult staleLighting =
            VolumetricLightingFramePlanBuilder{}.Build(lightingPlan, request);
        EXPECT_EQ(staleLighting.code,
                  VolumetricLightingFramePlanCode::LightingPlanIdentityMismatch);

        request.expectedLightingPlanIdentity = lightingPlan.GetIdentityHash();
        request.expectedIdentityHash = first.plan.GetIdentityHash() + 1U;
        const VolumetricLightingFramePlanBuildResult stalePlan =
            VolumetricLightingFramePlanBuilder{}.Build(lightingPlan, request);
        EXPECT_EQ(stalePlan.code,
                  VolumetricLightingFramePlanCode::IdentityMismatch);
    }

    TEST(FroxelVolumetricLightingValidation,
         TemporalPlanUsesOnlyCompatibleHistoryAndRecordsResetWithoutSampling)
    {
        const LightingFramePlan lightingPlan = MakeLightingPlan();
        VolumetricLightingFramePlanRequest request = MakeRequest();
        request.settings.enableTemporalReprojection = true;
        request.historyIdentity = MakeCompatibleHistoryIdentity();
        request.historyResetReasons = RenderHistoryResetReason::None;

        const VolumetricLightingFramePlanBuildResult reusable =
            VolumetricLightingFramePlanBuilder{}.Build(lightingPlan, request);
        ASSERT_TRUE(reusable.Succeeded()) << reusable.diagnostic;
        EXPECT_TRUE(reusable.plan.UsesTemporalHistory());
        EXPECT_EQ(reusable.plan.GetHistoryResetReasons(),
                  RenderHistoryResetReason::None);

        request.historyIdentity.previousFrame.frameSequence =
            request.frameIdentity.frameSequence;
        const VolumetricLightingFramePlanBuildResult stale =
            VolumetricLightingFramePlanBuilder{}.Build(lightingPlan, request);
        EXPECT_EQ(stale.code,
                  VolumetricLightingFramePlanCode::HistoryIdentityIncompatible);

        request.historyIdentity = {};
        request.historyResetReasons = RenderHistoryResetReason::FirstFrame |
            RenderHistoryResetReason::HistoryUnavailable;
        const VolumetricLightingFramePlanBuildResult reset =
            VolumetricLightingFramePlanBuilder{}.Build(lightingPlan, request);
        ASSERT_TRUE(reset.Succeeded()) << reset.diagnostic;
        EXPECT_FALSE(reset.plan.UsesTemporalHistory());
        EXPECT_TRUE(HasRenderHistoryResetReason(
            reset.plan.GetHistoryResetReasons(),
            RenderHistoryResetReason::FirstFrame));
        EXPECT_TRUE(HasRenderHistoryResetReason(
            reset.plan.GetHistoryResetReasons(),
            RenderHistoryResetReason::HistoryUnavailable));
        EXPECT_FALSE(reset.plan.GetHistoryIdentity().IsValid());
    }

    TEST(FroxelVolumetricLightingValidation,
         NonIdentityPlanFailsClosedWhenRequiredShadowEvidenceIsMissing)
    {
        const LightingFramePlan lightingPlan = MakeLightingPlan();
        VolumetricLightingFramePlanRequest request = MakeRequest();
        request.settings.enableDirectionalShadowing = true;
        request.settings.enableLocalShadowing = true;

        const VolumetricLightingFramePlanBuildResult missingDirectional =
            VolumetricLightingFramePlanBuilder{}.Build(lightingPlan, request);
        EXPECT_EQ(missingDirectional.code,
                  VolumetricLightingFramePlanCode::DirectionalShadowUnavailable);

        request.directionalShadowReady = true;
        request.directionalShadowIdentityHash = 79;
        const VolumetricLightingFramePlanBuildResult missingLocal =
            VolumetricLightingFramePlanBuilder{}.Build(lightingPlan, request);
        EXPECT_EQ(missingLocal.code,
                  VolumetricLightingFramePlanCode::LocalShadowUnavailable);

        request.localShadowReady = true;
        request.localShadowIdentityHash = 83;
        const VolumetricLightingFramePlanBuildResult ready =
            VolumetricLightingFramePlanBuilder{}.Build(lightingPlan, request);
        ASSERT_TRUE(ready.Succeeded()) << ready.diagnostic;
        EXPECT_TRUE(ready.plan.GetInputReadiness().directionalShadowRequired);
        EXPECT_TRUE(ready.plan.GetInputReadiness().localShadowRequired);
    }
} // namespace
} // namespace RVX
