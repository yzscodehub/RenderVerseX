#include "Scene/ECS/SceneEcsRuntime.h"

#include <gtest/gtest.h>

namespace
{
    RVX::SceneECS::RuntimeEntityDesc MakeEntity(float x, RVX::uint32 layer)
    {
        RVX::SceneECS::RuntimeEntityDesc desc;
        desc.localTransform.translation = {x, 0.0f, 0.0f};
        desc.bounds.center = {0.0f, 0.0f, 0.0f};
        desc.bounds.extents = {0.5f, 0.5f, 0.5f};
        desc.layer.value = layer;
        return desc;
    }
} // namespace

TEST(EcsSpatialIndexValidation, SynchronizeBuildsAHandleOnlyDerivedView)
{
    RVX::SceneECS::SceneEcsRuntime runtime;
    const auto second = runtime.CreateEntity(MakeEntity(4.0f, 1));
    const auto first = runtime.CreateEntity(MakeEntity(0.0f, 0));
    ASSERT_TRUE(second.IsValid());
    ASSERT_TRUE(first.IsValid());
    const RVX::SceneECS::SceneEcsTickResult tick = runtime.Tick();
    ASSERT_TRUE(tick.succeeded);
    const auto initial = tick.spatial;
    EXPECT_EQ(initial.inserted, 2u);
    EXPECT_EQ(initial.indexed, 2u);

    const RVX::AABB all({-1.0f, -1.0f, -1.0f}, {5.0f, 1.0f, 1.0f});
    const RVX::SceneECS::SceneSpatialIndex& spatial = runtime.GetSpatialIndex();
    const auto results = spatial.QueryAabb(all);
    ASSERT_EQ(results.size(), 2u);
    EXPECT_LT(results[0].id.entity, results[1].id.entity);
    EXPECT_EQ(results[0].id.sceneRuntimeId, runtime.GetSceneRuntimeId());
    EXPECT_TRUE(results[0].id.IsValid());

    const auto layerOne = spatial.QueryAabb(all, 1u << 1u);
    ASSERT_EQ(layerOne.size(), 1u);
    EXPECT_EQ(layerOne[0].id.entity, second);
}

TEST(EcsSpatialIndexValidation, StaticReuseFallsBackAfterStructuralJournalDiscontinuity)
{
    using namespace RVX::SceneECS;

    SceneEcsRuntime runtime(8, 2);
    const auto oldEntity = runtime.CreateEntity(MakeEntity(0.0f, 0));
    ASSERT_TRUE(oldEntity.IsValid());
    ASSERT_TRUE(runtime.Tick().succeeded);
    ASSERT_TRUE(runtime.Tick().succeeded);
    const auto warm = runtime.GetDiagnosticsSnapshot();
    ASSERT_EQ(warm.staticPhaseReuse.spatialSynchronizations, 1u);

    // Spawn records more changes than this journal can retain.
    const auto newEntity = runtime.CreateEntity(MakeEntity(10.0f, 0));
    ASSERT_TRUE(newEntity.IsValid());
    ASSERT_GT(runtime.GetRegistry().GetStructuralJournal().GetFirstAvailableSequence(),
              warm.nextStructuralSequence);
    const auto cold = runtime.Tick();
    ASSERT_TRUE(cold.succeeded);
    EXPECT_EQ(cold.spatial.inserted, 1u);
    EXPECT_EQ(cold.spatial.unchanged, 1u);
    EXPECT_EQ(runtime.GetDiagnosticsSnapshot().staticPhaseReuse.spatialSynchronizations,
              warm.staticPhaseReuse.spatialSynchronizations);
    const auto results = runtime.GetSpatialIndex().QueryPoint({10.0f, 0.0f, 0.0f});
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results.front().id.entity, newEntity);
}

TEST(EcsSpatialIndexValidation, DisabledMovedAndDestroyedEntitiesNeverLeaveStaleEntries)
{
    RVX::SceneECS::SceneEcsRuntime runtime;
    const auto entity = runtime.CreateEntity(MakeEntity(0.0f, 0));
    ASSERT_TRUE(entity.IsValid());
    ASSERT_TRUE(runtime.Tick().succeeded);
    const RVX::SceneECS::SceneSpatialIndex& spatial = runtime.GetSpatialIndex();
    ASSERT_EQ(spatial.GetEntryCount(), 1u);
    EXPECT_EQ(spatial.QueryPoint({0.0f, 0.0f, 0.0f}).size(), 1u);

    ASSERT_TRUE(runtime.SetLocalTransform(
        entity,
        RVX::SceneECS::LocalTransform{.translation = {10.0f, 0.0f, 0.0f}}));
    const RVX::SceneECS::SceneEcsTickResult movedTick = runtime.Tick();
    ASSERT_TRUE(movedTick.succeeded);
    EXPECT_EQ(movedTick.spatial.updated, 1u);
    EXPECT_TRUE(spatial.QueryPoint({0.0f, 0.0f, 0.0f}).empty());
    EXPECT_EQ(spatial.QueryPoint({10.0f, 0.0f, 0.0f}).size(), 1u);

    ASSERT_TRUE(runtime.SetActive(entity, false));
    const RVX::SceneECS::SceneEcsTickResult disabledTick = runtime.Tick();
    ASSERT_TRUE(disabledTick.succeeded);
    const auto disabled = disabledTick.spatial;
    EXPECT_EQ(disabled.removed, 1u);
    EXPECT_EQ(disabled.indexed, 0u);

    ASSERT_TRUE(runtime.SetActive(entity, true));
    const RVX::SceneECS::SceneEcsTickResult reenabledTick = runtime.Tick();
    ASSERT_TRUE(reenabledTick.succeeded);
    EXPECT_EQ(reenabledTick.spatial.inserted, 1u);
    ASSERT_EQ(runtime.RequestDestroy(entity, RVX::SceneECS::ToCleanupDomainMask(
                                               RVX::SceneECS::CleanupDomain::None)),
              RVX::SceneECS::DestroyRequestResult::Accepted);
    const RVX::SceneECS::SceneEcsTickResult destroyedTick = runtime.Tick();
    ASSERT_TRUE(destroyedTick.succeeded);
    EXPECT_EQ(destroyedTick.spatial.removed, 1u);
    EXPECT_EQ(spatial.GetEntryCount(), 0u);
}

TEST(EcsSpatialIndexValidation, SingleTransformUpdatesMatchFullSynchronizationAndKeepVersionStats)
{
    using namespace RVX::SceneECS;
    SceneEcsRuntime runtime;
    SceneEcsRuntime cold;
    const auto moving = runtime.CreateEntity(MakeEntity(0.0f, 1));
    const auto fixed = runtime.CreateEntity(MakeEntity(-8.0f, 2));
    ASSERT_TRUE(moving.IsValid() && fixed.IsValid());
    ASSERT_EQ(cold.CreateEntity(MakeEntity(0.0f, 1)), moving);
    ASSERT_EQ(cold.CreateEntity(MakeEntity(-8.0f, 2)), fixed);
    ASSERT_TRUE(runtime.Tick().succeeded);
    ASSERT_TRUE(cold.Tick().succeeded);
    ASSERT_TRUE(runtime.Tick().succeeded);
    const auto baseline = runtime.GetDiagnosticsSnapshot().staticPhaseReuse.spatialSynchronizations;

    // Changing an unrelated fragment forces a structural journal advance on
    // the reference runtime without changing spatial membership or versions.
    struct ForceFullSync {};
    const RVX::AABB all({-100.0f, -100.0f, -100.0f}, {100.0f, 100.0f, 100.0f});
    for (float x : {3.0f, 3.0f, 11.0f, -4.0f})
    {
        SCOPED_TRACE(x);
        LocalTransform transform;
        transform.translation = {x, 2.0f, -1.0f};
        transform.scale = {-2.0f, 3.0f, 0.5f};
        ASSERT_TRUE(runtime.SetLocalTransform(moving, transform));
        ASSERT_TRUE(cold.SetLocalTransform(moving, transform));
        ASSERT_TRUE(cold.AddFragment<ForceFullSync>(fixed));
        ASSERT_TRUE(cold.RemoveFragment<ForceFullSync>(fixed));
        const auto actual = runtime.Tick();
        const auto expected = cold.Tick();
        ASSERT_TRUE(actual.succeeded && expected.succeeded);
        EXPECT_EQ(actual.spatial.inserted, expected.spatial.inserted);
        EXPECT_EQ(actual.spatial.updated, expected.spatial.updated);
        EXPECT_EQ(actual.spatial.removed, expected.spatial.removed);
        EXPECT_EQ(actual.spatial.unchanged, expected.spatial.unchanged);
        EXPECT_EQ(actual.spatial.indexed, expected.spatial.indexed);
        EXPECT_EQ(actual.spatial.updated, 1u);
        EXPECT_EQ(actual.spatial.unchanged, 1u);
        const auto rows = runtime.GetSpatialIndex().QueryAabb(all);
        const auto reference = cold.GetSpatialIndex().QueryAabb(all);
        ASSERT_EQ(rows.size(), 2u);
        ASSERT_EQ(rows.size(), reference.size());
        for (size_t i = 0; i < rows.size(); ++i)
        {
            EXPECT_EQ(rows[i].id.entity, reference[i].id.entity);
            EXPECT_EQ(rows[i].layer, reference[i].layer);
            EXPECT_EQ(rows[i].worldBounds.GetMin(), reference[i].worldBounds.GetMin());
            EXPECT_EQ(rows[i].worldBounds.GetMax(), reference[i].worldBounds.GetMax());
        }
        const auto selected = runtime.GetSpatialIndex().QueryPoint({x + 0.9f, 2.0f, -1.0f}, 1u << 1);
        ASSERT_EQ(selected.size(), 1u);
        EXPECT_EQ(selected.front().id.entity, moving);
    }
    EXPECT_EQ(runtime.GetDiagnosticsSnapshot().staticPhaseReuse.spatialSynchronizations, baseline);
    const auto stable = runtime.Tick();
    ASSERT_TRUE(stable.succeeded);
    EXPECT_EQ(stable.spatial.updated, 0u);
    EXPECT_EQ(stable.spatial.unchanged, 2u);
    EXPECT_EQ(runtime.GetDiagnosticsSnapshot().staticPhaseReuse.spatialSynchronizations, baseline + 1);
}

TEST(EcsSpatialIndexValidation, MultipleWritersAndDisabledMembershipCannotHideEarlierMoves)
{
    using namespace RVX::SceneECS;
    SceneEcsRuntime runtime;
    const auto first = runtime.CreateEntity(MakeEntity(0.0f, 0));
    const auto second = runtime.CreateEntity(MakeEntity(5.0f, 1));
    const auto third = runtime.CreateEntity(MakeEntity(10.0f, 2));
    ASSERT_TRUE(first.IsValid() && second.IsValid() && third.IsValid());
    ASSERT_TRUE(runtime.Tick().succeeded);
    ASSERT_TRUE(runtime.Tick().succeeded);
    const auto& index = runtime.GetSpatialIndex();

    ASSERT_TRUE(runtime.SetLocalTransform(first, LocalTransform{.translation = {20.0f, 0.0f, 0.0f}}));
    ASSERT_TRUE(runtime.SetLocalTransform(second, LocalTransform{.translation = {25.0f, 0.0f, 0.0f}}));
    const auto both = runtime.Tick();
    ASSERT_TRUE(both.succeeded);
    EXPECT_EQ(both.spatial.updated, 2u);
    EXPECT_EQ(both.spatial.unchanged, 1u);
    EXPECT_TRUE(index.QueryPoint({0.0f, 0.0f, 0.0f}).empty());
    EXPECT_TRUE(index.QueryPoint({5.0f, 0.0f, 0.0f}).empty());
    EXPECT_EQ(index.QueryPoint({20.0f, 0.0f, 0.0f}, 1u).size(), 1u);
    EXPECT_EQ(index.QueryPoint({25.0f, 0.0f, 0.0f}, 2u).size(), 1u);

    ASSERT_TRUE(runtime.SetActive(second, false));
    ASSERT_TRUE(runtime.SetLocalTransform(first, LocalTransform{.translation = {30.0f, 0.0f, 0.0f}}));
    const auto disabled = runtime.Tick();
    ASSERT_TRUE(disabled.succeeded);
    EXPECT_EQ(disabled.spatial.removed, 1u);
    EXPECT_EQ(disabled.spatial.updated, 1u);
    EXPECT_EQ(disabled.spatial.unchanged, 1u);
    EXPECT_EQ(disabled.spatial.indexed, 2u);
    EXPECT_TRUE(index.QueryPoint({25.0f, 0.0f, 0.0f}).empty());
    ASSERT_TRUE(runtime.SetLocalTransform(second, LocalTransform{.translation = {35.0f, 0.0f, 0.0f}}));
    ASSERT_TRUE(runtime.SetLocalTransform(first, LocalTransform{.translation = {40.0f, 0.0f, 0.0f}}));
    const auto hidden = runtime.Tick();
    ASSERT_TRUE(hidden.succeeded);
    EXPECT_EQ(hidden.spatial.indexed, 2u);
    EXPECT_EQ(hidden.spatial.updated, 1u);
    EXPECT_EQ(hidden.spatial.unchanged, 1u);
    EXPECT_TRUE(index.QueryPoint({35.0f, 0.0f, 0.0f}).empty());
    EXPECT_EQ(index.QueryPoint({40.0f, 0.0f, 0.0f}).size(), 1u);

    ASSERT_TRUE(runtime.SetActive(second, true));
    const auto restored = runtime.Tick();
    ASSERT_TRUE(restored.succeeded);
    EXPECT_EQ(restored.spatial.inserted, 1u);
    EXPECT_EQ(restored.spatial.indexed, 3u);
    EXPECT_EQ(index.QueryPoint({35.0f, 0.0f, 0.0f}, 2u).size(), 1u);
}
