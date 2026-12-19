#include "Nature/NatureScene.h"

#include "Scene/ECS/Fragments.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <thread>

namespace RVX::Nature
{
namespace
{
    const std::array<Vec4, 3> RiverProfile{{
        {2.0f, 3.0f, -2.0f, 1.0f},
        {0.0f, 2.0f, -1.2f, 1.7f},
        {3.0f, 1.0f, 3.0f, 2.0f}
    }};

    const AABB LandscapeBounds(Vec3(-128.0f, -8.0f, -128.0f),
                               Vec3(128.0f, 100.0f, 128.0f));
}

TEST(NatureValidation, RiverRetainsUnevenKnotsAndMonotonicSamples)
{
    std::vector<RiverRenderPoint> points;
    ASSERT_TRUE(BuildRiverCenterline(RiverProfile, points));
    EXPECT_EQ(points.size(), 12u);
    for (const Vec4& knot : RiverProfile)
    {
        const auto found = std::ranges::find_if(points, [&knot](const RiverRenderPoint& point)
        {
            return point.position.z == knot.z;
        });
        ASSERT_NE(found, points.end());
        EXPECT_FLOAT_EQ(found->position.x, knot.x);
        EXPECT_FLOAT_EQ(found->position.y, knot.y);
        EXPECT_FLOAT_EQ(found->halfWidth, knot.w);
    }
    for (std::size_t index = 1; index < points.size(); ++index)
    {
        const float dz = points[index].position.z - points[index - 1].position.z;
        EXPECT_GT(dz, 0.0f);
        EXPECT_LE(dz, 0.500001f);
        EXPECT_LE(points[index].position.y, points[index - 1].position.y);
        EXPECT_GT(points[index].halfWidth, 0.0f);
    }
    EXPECT_NEAR(points[1].position.x, 0.73f, 0.0001f);
}

TEST(NatureValidation, InvalidRiverDoesNotReplaceLiveProfile)
{
    std::vector<RiverRenderPoint> points;
    ASSERT_TRUE(BuildRiverCenterline(RiverProfile, points));
    const auto expected = points;
    auto broken = RiverProfile;
    broken[1].z = broken[0].z;
    EXPECT_FALSE(BuildRiverCenterline(broken, points));
    broken = RiverProfile;
    broken[1].w = 0.0f;
    EXPECT_FALSE(BuildRiverCenterline(broken, points));
    broken = RiverProfile;
    broken.back().z = 4000.0f;
    EXPECT_FALSE(BuildRiverCenterline(broken, points));
    EXPECT_EQ(points, expected);
}

TEST(NatureValidation, CameraLodsKeepAdjacentChunksWithinOneLevel)
{
    std::vector<uint8> levels;
    const Vec3 camera(-96.0f, 5.0f, -96.0f);
    ASSERT_TRUE(BuildLandscapeLods(LandscapeBounds, 8, camera, false, levels));
    ASSERT_EQ(levels.size(), 64u);
    EXPECT_EQ(levels.front(), 0);
    EXPECT_EQ(levels.back(), 2);
    for (std::size_t index = 0; index < levels.size(); ++index)
    {
        if (index % 8 != 7)
        {
            EXPECT_LE(std::abs(static_cast<int>(levels[index]) - levels[index + 1]), 1);
        }
        if (index / 8 != 7)
        {
            EXPECT_LE(std::abs(static_cast<int>(levels[index]) - levels[index + 8]), 1);
        }
    }

    std::vector<uint8> cinematic;
    ASSERT_TRUE(BuildLandscapeLods(LandscapeBounds, 8, camera, true, cinematic));
    EXPECT_GT(std::ranges::count(cinematic, 0), std::ranges::count(levels, 0));
    ASSERT_TRUE(BuildLandscapeLods(LandscapeBounds, 8, -camera, false, cinematic));
    EXPECT_EQ(cinematic.front(), 2);
    EXPECT_EQ(cinematic.back(), 0);
    EXPECT_FALSE(BuildLandscapeLods(LandscapeBounds, 0, camera, false, levels));
    EXPECT_FALSE(BuildLandscapeLods(
        LandscapeBounds, 8, Vec3(std::numeric_limits<float>::infinity()), false, levels));
}

TEST(NatureValidation, FeaturePublicationRetainsIdentityAndStopsAtSceneCleanup)
{
    SceneECS::SceneEcsRuntime runtime;
    const auto entity = runtime.CreateEntity();
    ASSERT_TRUE(entity.IsValid());
    ASSERT_TRUE(runtime.AddFragment<SceneECS::NatureRuntimeTag>(entity));

    NatureScene nature;
    const NatureSceneDesc desc{
        .seed = 17,
        .worldBounds = LandscapeBounds,
        .riverProfile = RiverProfile,
        .vegetationDensity = 0.7f,
        .wind = Vec3(0.3f, 0.0f, 0.4f),
        .riverSpeed = 1.6f,
        .cinematic = true
    };
    ASSERT_TRUE(nature.Attach(runtime, runtime.GetEntityRef(entity), desc));
    EXPECT_FALSE(nature.HasPublished());
    ASSERT_TRUE(runtime.Tick().succeeded);
    EXPECT_TRUE(nature.HasPublished());
    EXPECT_FALSE(nature.HasFailed());
    const auto first = runtime.GetLatestFrozenSnapshot();
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(first->landscape.size(), 1u);
    ASSERT_EQ(first->vegetation.size(), 1u);
    ASSERT_EQ(first->rivers.size(), 1u);
    EXPECT_EQ(first->landscape.front().state.seed, 17u);
    EXPECT_EQ(first->vegetation.front().state.wind, desc.wind);
    EXPECT_FLOAT_EQ(first->rivers.front().state.speed, 1.6f);
    EXPECT_TRUE(first->rivers.front().state.cinematic);
    ASSERT_TRUE(runtime.Tick().succeeded);
    const auto next = runtime.GetLatestFrozenSnapshot();
    ASSERT_NE(next, nullptr);
    ASSERT_EQ(next->rivers.size(), 1u);
    EXPECT_EQ(next->rivers.front().state.header, first->rivers.front().state.header);

    ASSERT_TRUE(nature.Detach());
    EXPECT_TRUE(nature.Detach());

    auto replacement = desc;
    replacement.seed = 23;
    replacement.riverSpeed = 2.5f;
    NatureScene newer;
    EXPECT_FALSE(newer.Attach(runtime, runtime.GetEntityRef(entity), replacement));
    EXPECT_FALSE(newer.HasFailed());
    ASSERT_TRUE(runtime.Tick().succeeded);
    const auto retained = runtime.GetLatestFrozenSnapshot();
    ASSERT_NE(retained, nullptr);
    ASSERT_EQ(retained->landscape.size(), 1u);
    ASSERT_EQ(retained->vegetation.size(), 1u);
    ASSERT_EQ(retained->rivers.size(), 1u);
    EXPECT_EQ(retained->landscape.front().state.header, first->landscape.front().state.header);
    EXPECT_EQ(retained->vegetation.front().state.header, first->vegetation.front().state.header);
    EXPECT_EQ(retained->rivers.front().state.header, first->rivers.front().state.header);

    ASSERT_EQ(runtime.RequestDestroy(
                  entity, SceneECS::ToCleanupDomainMask(SceneECS::CleanupDomain::None)),
              SceneECS::DestroyRequestResult::Accepted);
    ASSERT_TRUE(runtime.Tick().succeeded);
    const auto removed = runtime.GetLatestFrozenSnapshot();
    ASSERT_NE(removed, nullptr);
    EXPECT_TRUE(removed->landscape.empty());
    EXPECT_TRUE(removed->vegetation.empty());
    EXPECT_TRUE(removed->rivers.empty());
    EXPECT_EQ(first->rivers.size(), 1u);
}

TEST(NatureValidation, UnpublishedSourceCanBeReusedUntilRetirement)
{
    SceneECS::SceneEcsRuntime runtime;
    const auto entity = runtime.CreateEntity();
    const auto retiring = runtime.CreateEntity();
    ASSERT_TRUE(runtime.AddFragment<SceneECS::NatureRuntimeTag>(entity));
    ASSERT_TRUE(runtime.AddFragment<SceneECS::NatureRuntimeTag>(retiring));
    const auto retiringSource = runtime.GetEntityRef(retiring);
    ASSERT_EQ(runtime.RequestDestroy(
                  retiring, SceneECS::ToCleanupDomainMask(SceneECS::CleanupDomain::None)),
              SceneECS::DestroyRequestResult::Accepted);

    NatureScene original;
    NatureScene replacement;
    NatureSceneDesc desc{
        .seed = 17,
        .worldBounds = LandscapeBounds,
        .riverProfile = RiverProfile,
    };
    EXPECT_FALSE(original.Attach(runtime, retiringSource, desc));
    ASSERT_TRUE(original.Attach(runtime, runtime.GetEntityRef(entity), desc));
    ASSERT_TRUE(original.Detach());

    desc.seed = 23;
    desc.vegetationDensity = 0.4f;
    desc.riverSpeed = 2.5f;
    ASSERT_TRUE(replacement.Attach(runtime, runtime.GetEntityRef(entity), desc));
    EXPECT_TRUE(original.Detach());
    ASSERT_TRUE(runtime.Tick().succeeded);
    EXPECT_TRUE(replacement.HasPublished());
    const auto snapshot = runtime.GetLatestFrozenSnapshot();
    ASSERT_NE(snapshot, nullptr);
    ASSERT_EQ(snapshot->landscape.size(), 1u);
    ASSERT_EQ(snapshot->vegetation.size(), 1u);
    ASSERT_EQ(snapshot->rivers.size(), 1u);
    EXPECT_EQ(snapshot->landscape.front().state.seed, desc.seed);
    EXPECT_FLOAT_EQ(snapshot->vegetation.front().state.density, desc.vegetationDensity);
    EXPECT_FLOAT_EQ(snapshot->rivers.front().state.speed, desc.riverSpeed);
}

TEST(NatureValidation, DetachRequiresOwnerThreadOutsideProcessorCallbacks)
{
    SceneECS::SceneEcsRuntime runtime;
    const auto entity = runtime.CreateEntity();
    ASSERT_TRUE(runtime.AddFragment<SceneECS::NatureRuntimeTag>(entity));
    NatureScene nature;
    ASSERT_TRUE(nature.Attach(runtime, runtime.GetEntityRef(entity), {
        .worldBounds = LandscapeBounds,
        .riverProfile = RiverProfile,
    }));

    bool workerDetach = true;
    std::thread worker([&nature, &workerDetach]() { workerDetach = nature.Detach(); });
    worker.join();
    EXPECT_FALSE(workerDetach);

    ASSERT_TRUE(runtime.RegisterProcessor({
        .name = "TryNatureDetach",
        .phase = ECS::ProcessorPhase::PrePresentation,
        .run = [&nature](ECS::Registry&) { EXPECT_FALSE(nature.Detach()); },
    }));
    ASSERT_TRUE(runtime.Tick().succeeded);
    EXPECT_TRUE(nature.HasPublished());
    EXPECT_TRUE(nature.Detach());
}

TEST(NatureValidation, RejectsForeignSourceBeforeRegisteringAnyProcessor)
{
    SceneECS::SceneEcsRuntime runtime;
    SceneECS::SceneEcsRuntime foreign;
    const auto entity = foreign.CreateEntity();
    ASSERT_TRUE(entity.IsValid());
    ASSERT_TRUE(foreign.AddFragment<SceneECS::NatureRuntimeTag>(entity));
    NatureScene nature;
    EXPECT_FALSE(nature.Attach(runtime, foreign.GetEntityRef(entity), {
        .worldBounds = LandscapeBounds,
        .riverProfile = RiverProfile
    }));
    EXPECT_TRUE(runtime.Tick().succeeded);
    EXPECT_FALSE(nature.HasPublished());
}
}
