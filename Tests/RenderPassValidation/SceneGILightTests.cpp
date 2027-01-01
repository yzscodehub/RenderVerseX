#include "RayTracing/SceneGILights.h"

#include "Render/Graph/RenderGraph.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <utility>

namespace
{
    using namespace RVX;
    namespace GI = RVX::SceneGILights;

    // Exercise the real selection and graph import contracts without a GPU.
    // A light snapshot must not map any frozen buffer on its CPU path.
    class LightBuffer final : public RHIBuffer
    {
    public:
        LightBuffer(uint64 size, uint32 stride, RHIBufferUsage usage)
            : m_size(size), m_stride(stride), m_usage(usage) {}
        uint64 GetSize() const override { return m_size; }
        uint32 GetStride() const override { return m_stride; }
        RHIBufferUsage GetUsage() const override { return m_usage; }
        RHIMemoryType GetMemoryType() const override { return RHIMemoryType::Upload; }
        void* Map() override { ADD_FAILURE() << "Unexpected CPU light read"; return nullptr; }
        void Unmap() override { ADD_FAILURE() << "Unexpected CPU light write"; }

    private:
        uint64 m_size = 0;
        uint32 m_stride = 0;
        RHIBufferUsage m_usage = RHIBufferUsage::None;
    };

    LightingLightCandidate Lamp(RenderLightType type, uint64 id, bool casts = false, uint32 priority = 0)
    {
        LightingLightCandidate light;
        light.lightId = id;
        light.type = type;
        light.castsShadows = casts;
        light.priority = priority;
        light.position = Vec3{1, 2, 3};
        light.direction = Vec3{0, -1, 0};
        light.color = Vec3{0.5f, 0.75f, 1.0f};
        light.normalizedIntensity = type == RenderLightType::Directional ? 50000.0f : 120.0f;
        light.range = type == RenderLightType::Directional ? 0.0f : 12.0f;
        if (type == RenderLightType::Spot)
        {
            light.innerConeRadians = 0.2f;
            light.outerConeRadians = 0.5f;
        }
        return light;
    }

    class SceneGILightValidation : public testing::Test
    {
    protected:
        static constexpr auto structured = RHIBufferUsage::Structured;
        static RHIBufferRef Buffer(uint64 size, uint32 stride)
        {
            const auto usage = stride ? structured | RHIBufferUsage::ShaderResource : RHIBufferUsage::Constant;
            return MakeRef<LightBuffer>(size, stride, usage);
        }

        void SetUp() override
        {
            request.frameIdentity = {0x12345678abcdef01ull, 17, 29, 31};
            request.viewIdentity = {7, 9, 0, ViewRole::Main};
            request.sceneLightStateHash = 1;
            request.lightingConfigurationRevision = 31;
            request.qualityRevision = 1;
            request.quality = RenderQualityTier::High;
            request.pointLightCapacity = 256;
            request.spotLightCapacity = 128;
            context.enableSceneGI = true;
            context.identity = {&graph, graph.GetGraphIdentity(), graph.GetRecordingGeneration(),
                                request.frameIdentity.frameSequence, 0, 1};
            context.lightingResources = resources;
            auto& frozen = resources->frozenLightResources;
            frozen.lightConstantsBuffer = Buffer(2304, 0);
            frozen.pointLightsBuffer = Buffer(256 * 48, 48);
            frozen.spotLightsBuffer = Buffer(128 * 64, 64);
            frozen.clusterConstantsBuffer = Buffer(256, 0);
            frozen.clusterBuffer = Buffer(128, 16);
            frozen.clusterLightIndexBuffer = Buffer(128, 4);
            resources->lightConstants = graph.ImportBuffer(frozen.lightConstantsBuffer, RHIResourceState::ConstantBuffer);
            resources->pointLights = graph.ImportBuffer(frozen.pointLightsBuffer, RHIResourceState::ShaderResource);
            resources->spotLights = graph.ImportBuffer(frozen.spotLightsBuffer, RHIResourceState::ShaderResource);
            resources->clusterConstants = graph.ImportBuffer(frozen.clusterConstantsBuffer, RHIResourceState::ConstantBuffer);
            resources->clusterData = graph.ImportBuffer(frozen.clusterBuffer, RHIResourceState::ShaderResource);
            resources->clusterLightIndices = graph.ImportBuffer(frozen.clusterLightIndexBuffer, RHIResourceState::ShaderResource);
            Build();
        }

        void Build()
        {
            auto result = LightingFramePlanBuilder{}.Build(request);
            ASSERT_TRUE(result.Succeeded()) << result.diagnostic;
            context.featureFrameIdentity = request.frameIdentity;
            context.featureViewIdentity = request.viewIdentity;
            context.identity.frameSequence = request.frameIdentity.frameSequence;
            context.lightingPlan = std::make_shared<const LightingFramePlan>(std::move(result.plan));
            resources->lightingPlanIdentity = context.lightingPlan->GetIdentityHash();
        }

        GI::Snapshot Select()
        {
            GI::Snapshot snapshot;
            std::string error = "previous error";
            EXPECT_TRUE(GI::Select(context, snapshot, error)) << error;
            EXPECT_TRUE(error.empty());
            EXPECT_NE(snapshot.contentKey, 0u);
            return snapshot;
        }

        void Reject(const RenderPassRecordContext& input)
        {
            GI::Snapshot snapshot;
            snapshot.contentKey = 17;
            snapshot.spotMask[3] = 0x80000000u;
            std::string error;
            EXPECT_FALSE(GI::Select(input, snapshot, error));
            EXPECT_FALSE(error.empty());
            EXPECT_EQ(snapshot, GI::Snapshot{});
        }

        RenderGraph graph;
        RenderPassRecordContext context;
        LightingFramePlanRequest request;
        std::shared_ptr<RenderLightingFrameResourceSnapshot> resources =
            std::make_shared<RenderLightingFrameResourceSnapshot>();
    };

    TEST_F(SceneGILightValidation, DisabledAndEnabledEmptySelectionAreDistinct)
    {
        const auto empty = Select();
        EXPECT_EQ(empty.directionalCount + empty.pointCount + empty.spotCount, 0u);
        const auto packed = GI::Pack(empty, request.frameIdentity.frameSequence);
        const std::array<uint32, 4> header{0x53474c31u, 0xabcdef01u, 0x12345678u, 0u};
        EXPECT_EQ(packed.header, header);
        for (auto word : packed.pointMask) EXPECT_EQ(word, 0u);
        for (auto word : packed.spotMask) EXPECT_EQ(word, 0u);
        auto off = empty;
        std::string error = "previous error";
        RenderPassRecordContext disabled;
        ASSERT_TRUE(GI::Select(disabled, off, error));
        EXPECT_TRUE(error.empty());
        EXPECT_EQ(off, GI::Snapshot{});
        EXPECT_EQ(GI::Pack(off, 11).header[0], 0u);
    }

    TEST_F(SceneGILightValidation, PrimaryAndInterleavedShadowBitsMatchSeparateGpuBufferOrders)
    {
        request.lightCandidates = {
            Lamp(RenderLightType::Spot, 60, true, 1), Lamp(RenderLightType::Point, 33, true, 3),
            Lamp(RenderLightType::Directional, 99, true, 1), Lamp(RenderLightType::Point, 34, false, 2),
            Lamp(RenderLightType::Spot, 50, false, 4), Lamp(RenderLightType::Directional, 8, false, 2)};
        Build();
        const auto first = Select();
        const auto words = GI::Pack(first, context.identity.frameSequence);
        EXPECT_EQ(first.directionalCount, 1u);
        EXPECT_EQ(first.pointCount, 2u);
        EXPECT_EQ(first.spotCount, 2u);
        EXPECT_EQ(words.header[3], 1u);
        EXPECT_EQ(words.pointMask[0], 1u);
        EXPECT_EQ(words.spotMask[0], 2u);
        // A non-selected second sun is absent from the actual GPU upload.
        request.lightCandidates[2].normalizedIntensity *= 2;
        Build();
        EXPECT_EQ(Select(), first);
        request.lightCandidates[5].castsShadows = true;
        Build();
        const auto shadow = Select();
        EXPECT_NE(shadow.contentKey, first.contentKey);
        EXPECT_EQ(GI::Pack(shadow, context.identity.frameSequence).header[3], 3u);
    }

    TEST_F(SceneGILightValidation, EveryMaskWordAndLastSlotAreRepresentable)
    {
        for (uint32 i = 0; i < 256; ++i)
        {
            request.lightCandidates.push_back(Lamp(RenderLightType::Point, 1u + i * 2,
                i % 32u == 0 || i % 32u == 31));
            if (i < 128)
                request.lightCandidates.push_back(Lamp(RenderLightType::Spot, 2u + i * 2,
                    i % 32u == 5 || i == 127));
        }
        std::reverse(request.lightCandidates.begin(), request.lightCandidates.end());
        Build();
        const auto selected = Select();
        EXPECT_EQ(selected.pointCount, 256u);
        EXPECT_EQ(selected.spotCount, 128u);
        const auto packed = GI::Pack(selected, 23);
        for (auto bits : packed.pointMask) EXPECT_EQ(bits, 0x80000001u);
        for (size_t word = 0; word < 4; ++word)
            EXPECT_EQ(packed.spotMask[word], word == 3 ? 0x80000020u : 0x20u);
        EXPECT_EQ(packed.header[3], 0u);
    }

    TEST_F(SceneGILightValidation, CanonicalLightContentIgnoresTimingAndInsertionButDetectsLightEdits)
    {
        request.lightCandidates = {Lamp(RenderLightType::Spot, 41), Lamp(RenderLightType::Point, 42),
                                   Lamp(RenderLightType::Directional, 43)};
        Build();
        const auto before = Select();
        const auto planKey = context.lightingPlan->GetIdentityHash();
        ++request.frameIdentity.frameSequence;
        ++request.frameIdentity.sceneRevision;
        ++request.sceneLightStateHash;
        std::reverse(request.lightCandidates.begin(), request.lightCandidates.end());
        Build();
        EXPECT_NE(context.lightingPlan->GetIdentityHash(), planKey);
        EXPECT_EQ(Select(), before);
        const auto originals = request.lightCandidates;
        const auto different = [&](size_t index, auto edit)
        {
            request.lightCandidates = originals;
            edit(request.lightCandidates[index]);
            Build();
            EXPECT_NE(Select().contentKey, before.contentKey);
        };
        different(0, [](auto& light) { light.direction.x = 0.5f; });
        different(0, [](auto& light) { light.normalizedIntensity *= 0.5f; });
        different(1, [](auto& light) { light.position.z += 1; });
        different(1, [](auto& light) { light.color *= EvaluateBlackbodyColorTemperature(2700.0f); });
        different(1, [](auto& light) { light.range *= 2; });
        different(1, [](auto& light) { ++light.priority; });
        different(1, [](auto& light) { light.lightId += 100; });
        different(1, [](auto& light) { light.layerMask = 1; });
        different(1, [](auto& light) { light.castsShadows = true; });
        different(2, [](auto& light) { light.innerConeRadians += 0.05f; });
        different(2, [](auto& light) { light.outerConeRadians += 0.05f; });
        different(2, [](auto& light) { light.direction.z = 0.2f; });
    }

    TEST_F(SceneGILightValidation, RejectsTruncationAndEvenFullySelectedOversizedTables)
    {
        request.allowLocalLightTruncation = true;
        for (const auto type : {RenderLightType::Point, RenderLightType::Spot})
        {
            const uint32 limit = type == RenderLightType::Point ? 256u : 128u;
            request.lightCandidates.clear();
            for (uint32 i = 0; i <= limit; ++i)
                request.lightCandidates.push_back(Lamp(type, i + 1u));
            auto& capacity = type == RenderLightType::Point ? request.pointLightCapacity : request.spotLightCapacity;
            capacity = limit;
            Build();
            ASSERT_TRUE(context.lightingPlan->GetCapacityEvidence().overflowed);
            Reject(context);
            capacity = limit + 1;
            Build();
            ASSERT_FALSE(context.lightingPlan->GetCapacityEvidence().overflowed);
            Reject(context);
            capacity = limit;
        }
    }

    TEST_F(SceneGILightValidation, RejectsWrongFrameViewPlanOrRecording)
    {
        auto wrong = context;
        wrong.lightingPlan.reset();
        Reject(wrong);
        wrong.lightingPlan = std::make_shared<const LightingFramePlan>();
        Reject(wrong);
        wrong = context;
        ++wrong.featureFrameIdentity.sceneRevision;
        Reject(wrong);
        wrong = context;
        ++wrong.featureViewIdentity.cameraEntityPacked;
        Reject(wrong);
        wrong = context;
        ++wrong.identity.frameSequence;
        Reject(wrong);
        wrong = context;
        ++wrong.identity.graphRecordingGeneration;
        Reject(wrong);
        wrong = context;
        wrong.frameSnapshot = std::make_shared<const RenderPassFrameSnapshot>();
        Reject(wrong);
        wrong = context;
        wrong.lightingResources.reset();
        Reject(wrong);
        resources->lightingPlanIdentity ^= 1;
        Reject(context);
    }

    TEST_F(SceneGILightValidation, RejectsMissingStaleAliasedOrUndersizedFrozenInputs)
    {
        request.lightCandidates = {Lamp(RenderLightType::Point, 1), Lamp(RenderLightType::Point, 2),
                                   Lamp(RenderLightType::Spot, 3)};
        Build();
        const auto original = *resources;
        resources->pointLights = {};
        Reject(context);
        *resources = original;
        ++resources->spotLights.recordingGeneration;
        Reject(context);
        *resources = original;
        resources->frozenLightResources.spotLightsBuffer.Reset();
        Reject(context);
        *resources = original;
        resources->spotLights = resources->pointLights;
        Reject(context);
        *resources = original;
        auto& point = resources->frozenLightResources.pointLightsBuffer;
        point = Buffer(48, 48);
        resources->pointLights = graph.ImportBuffer(point, RHIResourceState::ShaderResource);
        Reject(context);
        point = Buffer(2 * 48, 48);
        resources->pointLights = graph.ImportBuffer(point, RHIResourceState::ShaderResource);
        EXPECT_EQ(Select().pointCount, 2u);
        *resources = original;
        resources->frozenLightResources.lightConstantsBuffer = Buffer(256, 0);
        Reject(context);
    }

    TEST_F(SceneGILightValidation, RejectsLegacyDispatchOptions)
    {
        request.lightCandidates = {Lamp(RenderLightType::Directional, 1, true),
                                   Lamp(RenderLightType::Point, 2), Lamp(RenderLightType::Spot, 3, true)};
        Build();
        const auto direct = Select();
        context.litReflections = true;
        EXPECT_EQ(Select(), direct);
        context.litReflections = false;
        context.enablePointLightDiffuseGI = true;
        Reject(context);
        context.enablePointLightDiffuseGI = false;
        context.enableSplitPointLightGIHistory = true;
        Reject(context);
        context.enableSplitPointLightGIHistory = false;
        context.pointBounceProbe.emplace();
        Reject(context);
    }
}

TEST_F(SceneGILightValidation, SegmentBudgetBoundsEveryLobeWithoutOverflow)
{
    using RVX::SceneGILights::SegmentLimit;
    EXPECT_EQ(SegmentLimit(0, 1440, 1, false), 0u);
    EXPECT_EQ(SegmentLimit(2560, 1440, 0, false), 0u);
    EXPECT_EQ(SegmentLimit(2560, 1440, 9, false), 0u);
    EXPECT_EQ(SegmentLimit(0xffffffffu, 0xffffffffu, 8, true), 0u);
    EXPECT_EQ(SegmentLimit(3840, 2160, 2, true), 64u);
    EXPECT_EQ(SegmentLimit(2560, 1440, 8, true), 36u);
    EXPECT_EQ(SegmentLimit(3840, 2160, 8, true), 0u);
    for (RVX::uint32 spp = 1; spp <= 8; ++spp)
        for (bool lit : {false, true})
        {
            const auto limit = SegmentLimit(2560, 1440, spp, lit);
            EXPECT_GE(limit, 32u);
            EXPECT_LE(2560ull * 1440 * spp * (lit ? 4u : 2u) * limit, 0xffffffffull);
        }
}

TEST_F(SceneGILightValidation, LitTransportKeepsOriginalAdmissionAndExtendsOnlyAdmittedPaths)
{
    using RVX::SceneGILights::SegmentLimit;
    using RVX::SceneGILights::TransportSegmentLimit;
    using RVX::uint32;
    using RVX::uint64;

    // Admission stays tied to the original combined counter. Only the
    // transport limit changes once each disjoint diagnostic fits a word.
    EXPECT_EQ(SegmentLimit(3840, 2160, 4, true), 32u);
    EXPECT_EQ(TransportSegmentLimit(3840, 2160, 4, true), 64u);
    EXPECT_EQ(TransportSegmentLimit(2560, 1440, 8, true), 64u);
    EXPECT_EQ(TransportSegmentLimit(3840, 2160, 8, false), 32u);
    EXPECT_EQ(TransportSegmentLimit(3840, 2160, 8, true), 0u);
    EXPECT_EQ(TransportSegmentLimit(3840, 2160, 5, true), 0u);
    for (bool lit : {false, true})
    {
        EXPECT_EQ(TransportSegmentLimit(0, 1, 1, lit), 0u);
        EXPECT_EQ(TransportSegmentLimit(1, 0, 1, lit), 0u);
        EXPECT_EQ(TransportSegmentLimit(1, 1, 0, lit), 0u);
        EXPECT_EQ(TransportSegmentLimit(1, 1, 9, lit), 0u);
        EXPECT_EQ(TransportSegmentLimit(0xffffffffu, 0xffffffffu, 8, lit), 0u);
    }

    // Probe both sides of the first old reduction (64 -> 63) and the
    // last admitted direction. These are arithmetic inputs, not devices.
    constexpr uint32 cap = 0xffffffffu;
    constexpr uint32 lastCombined = cap / 256u;
    constexpr uint32 lastSplit = cap / 128u;
    for (uint32 spp = 1; spp <= 8; ++spp)
    {
        for (const uint32 width : {1u, lastCombined / spp, lastCombined / spp + 1u,
                                   lastSplit / spp, lastSplit / spp + 1u})
        {
            const uint64 directions = uint64{width} * spp;
            const auto original = SegmentLimit(width, 1, spp, true);
            const auto limit = TransportSegmentLimit(width, 1, spp, true);
            EXPECT_EQ(original != 0, directions <= lastSplit);
            EXPECT_EQ(limit, directions <= lastSplit ? 64u : 0u);
            EXPECT_EQ(TransportSegmentLimit(width, 1, spp, false),
                      SegmentLimit(width, 1, spp, false));
            if (!limit) continue;
            EXPECT_LE(2ull * limit * directions, uint64{cap});
            EXPECT_EQ(original == limit, directions <= lastCombined);
        }
    }
    for (uint32 spp : {1u, 2u})
        EXPECT_EQ(TransportSegmentLimit(3840, 2160, spp, true),
                  SegmentLimit(3840, 2160, spp, true));
}
