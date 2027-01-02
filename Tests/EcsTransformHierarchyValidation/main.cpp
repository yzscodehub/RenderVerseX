#include "Scene/ECS/SceneEcsRuntime.h"

#include <gtest/gtest.h>

#include <array>

namespace
{
    RVX::SceneECS::LocalTransform MakeTranslation(float x)
    {
        RVX::SceneECS::LocalTransform transform;
        transform.translation = {x, 0.0f, 0.0f};
        return transform;
    }
} // namespace

TEST(EcsTransformHierarchyValidation, SingleWriterProofIncludesRepeatedAndDisabledWrites)
{
    using RVX::SceneECS::LocalTransform;
    RVX::ECS::Registry registry;
    const auto camera = registry.CreateEntity();
    const auto other = registry.CreateEntity();
    ASSERT_TRUE(registry.Add<LocalTransform>(camera));
    ASSERT_TRUE(registry.Add<LocalTransform>(other));
    const auto version = [&] { return registry.GetFragmentWriteVersion<LocalTransform>(); };
    const auto writer = [&](RVX::uint64 previous)
    {
        return registry.GetSingleFragmentWriterSince<LocalTransform>(previous);
    };
    const auto write = [&](auto entity)
    {
        return registry.Write<LocalTransform>(entity, [](auto& local) { local.translation.x += 1; });
    };
    ASSERT_TRUE(registry.SetFragmentEnabled<LocalTransform>(other, false));
    const auto initial = version();
    EXPECT_FALSE(writer(initial).IsValid());
    ASSERT_TRUE(write(camera));
    ASSERT_TRUE(write(camera));
    EXPECT_EQ(writer(initial), camera);
    ASSERT_TRUE(write(other));
    const auto afterOther = version();
    ASSERT_TRUE(write(camera));
    ASSERT_TRUE(write(camera));
    EXPECT_FALSE(writer(initial).IsValid());
    EXPECT_EQ(writer(afterOther), camera);
    ASSERT_TRUE(registry.SetFragmentEnabled<LocalTransform>(other, true));
    EXPECT_EQ(registry.GetFragmentWriteVersion<LocalTransform>(other), version());
    const auto enabled = version();
    ASSERT_TRUE(write(camera));
    EXPECT_EQ(writer(enabled), camera);
}

TEST(EcsTransformHierarchyValidation, ReparentIsHandleOnlyAndRejectsCycles)
{
    RVX::SceneECS::SceneEcsRuntime runtime;
    const RVX::ECS::EntityHandle parent = runtime.CreateEntity();
    const RVX::ECS::EntityHandle child = runtime.CreateEntity();
    ASSERT_TRUE(parent.IsValid());
    ASSERT_TRUE(child.IsValid());

    ASSERT_TRUE(runtime.SetLocalTransform(parent, MakeTranslation(10.0f)));
    ASSERT_TRUE(runtime.SetLocalTransform(child, MakeTranslation(3.0f)));
    EXPECT_EQ(runtime.Reparent(
                  child, parent, RVX::SceneECS::ReparentMode::KeepLocal),
              RVX::SceneECS::ReparentResult::Applied);

    const auto* childWorld = runtime.GetRegistry().TryGet<RVX::SceneECS::SimulationWorldTransform>(child);
    ASSERT_NE(childWorld, nullptr);
    EXPECT_NEAR(childWorld->matrix[3].x, 13.0f, 0.0001f);
    EXPECT_EQ(runtime.GetTransformHierarchy().GetParent(child), parent);
    EXPECT_EQ(runtime.Reparent(
                  parent, child, RVX::SceneECS::ReparentMode::KeepLocal),
              RVX::SceneECS::ReparentResult::Cycle);
}

TEST(EcsTransformHierarchyValidation, RepeatedRootPlacementPreservesExactScaleAndWorldMatrix)
{
    using namespace RVX;
    using namespace RVX::SceneECS;
    SceneEcsRuntime runtime;
    const auto entity = runtime.CreateEntity();
    ASSERT_TRUE(entity.IsValid());
    const Vec3 eye(-21.4f, 2.14f, 17.30f);
    const Vec3 target(-7.8f, 1.95f, 9.15f);
    const Quat orientation = glm::normalize(glm::quat_cast(
        glm::inverse(glm::lookAt(eye, target, Vec3{0.0f, 1.0f, 0.0f}))));
    for (const Vec3 scale : {Vec3(1.0f), Vec3(0.75f, -1.25f, 2.0f)})
    {
        LocalTransform root;
        root.scale = scale;
        ASSERT_TRUE(runtime.SetLocalTransform(entity, root));
        Mat4 first(1.0f);
        for (int step = 0; step != 360; ++step)
        {
            ASSERT_EQ(runtime.SetSimulationWorldPose(entity, eye, Quat{1, 0, 0, 0}),
                      SetWorldPoseResult::Applied);
            runtime.ResolveSimulationTransforms();
            ASSERT_EQ(runtime.SetSimulationWorldPose(entity, eye, orientation), SetWorldPoseResult::Applied);
            runtime.ResolveSimulationTransforms();
            const auto& registry = runtime.GetRegistry();
            ASSERT_EQ(registry.TryGet<LocalTransform>(entity)->scale, scale);
            const auto& world = registry.TryGet<SimulationWorldTransform>(entity)->matrix;
            if (step == 0) first = world;
            ASSERT_EQ(world, first);
        }
    }
}

TEST(EcsTransformHierarchyValidation, StaticResolveMatchesColdTraversalOfDisabledAncestor)
{
    using namespace RVX::SceneECS;

    SceneEcsRuntime runtime;
    const auto parent = runtime.CreateEntity();
    const auto child = runtime.CreateEntity();
    ASSERT_TRUE(parent.IsValid());
    ASSERT_TRUE(child.IsValid());
    ASSERT_TRUE(runtime.SetLocalTransform(parent, MakeTranslation(10.0f)));
    ASSERT_TRUE(runtime.SetLocalTransform(child, MakeTranslation(3.0f)));
    ASSERT_EQ(runtime.Reparent(child, parent, ReparentMode::KeepLocal), ReparentResult::Applied);
    ASSERT_TRUE(runtime.SetActive(parent, false));
    ASSERT_TRUE(runtime.Tick().succeeded);

    const auto warm = runtime.Tick();
    ASSERT_TRUE(warm.succeeded);
    const auto cached = warm.presentationTransforms;
    const auto cold = runtime.ResolveSimulationTransforms();
    EXPECT_EQ(cached.entityCount, 1u);
    EXPECT_EQ(cached.unchangedCount, 2u);
    EXPECT_EQ(cached.entityCount, cold.entityCount);
    EXPECT_EQ(cached.unchangedCount, cold.unchangedCount);
    EXPECT_EQ(cached.resolvedCount, cold.resolvedCount);
    EXPECT_EQ(cached.invalidParentCount, cold.invalidParentCount);
    EXPECT_EQ(cached.cycleCount, cold.cycleCount);

    ASSERT_TRUE(runtime.SetLocalTransform(parent, MakeTranslation(20.0f)));
    ASSERT_TRUE(runtime.Tick().succeeded);
    const auto* world = runtime.GetRegistry().TryGet<RenderWorldTransform>(child);
    ASSERT_NE(world, nullptr);
    EXPECT_FLOAT_EQ(world->matrix[3].x, 23.0f);
}

TEST(EcsTransformHierarchyValidation, MovingIsolatedRootMatchesColdResolveWithDisabledAncestors)
{
    using namespace RVX;
    using namespace RVX::SceneECS;
    SceneEcsRuntime warm;
    SceneEcsRuntime cold;
    std::array<ECS::EntityHandle, 5> entities;
    for (auto& entity : entities)
    {
        entity = warm.CreateEntity();
        ASSERT_TRUE(entity.IsValid());
        ASSERT_EQ(entity, cold.CreateEntity());
    }
    const auto [root, sibling, parent, middle, child] = entities;
    for (auto* runtime : {&warm, &cold})
    {
        ASSERT_EQ(runtime->Reparent(middle, parent), ReparentResult::Applied);
        ASSERT_EQ(runtime->Reparent(child, middle), ReparentResult::Applied);
        ASSERT_TRUE(runtime->SetActive(middle, false));
        ASSERT_TRUE(runtime->SetLocalTransform(root, MakeTranslation(1)));
    }
    const auto compare = [&]
    {
        const auto tick = warm.Tick();
        ASSERT_TRUE(tick.succeeded);
        const auto reference = cold.BeginSimulationFrame();
        const auto& actual = tick.beginSimulationTransforms;
        EXPECT_EQ(actual.entityCount, reference.entityCount);
        EXPECT_EQ(actual.resolvedCount, reference.resolvedCount);
        EXPECT_EQ(actual.unchangedCount, reference.unchangedCount);
        EXPECT_EQ(actual.invalidParentCount, reference.invalidParentCount);
        EXPECT_EQ(actual.cycleCount, reference.cycleCount);
        EXPECT_EQ(tick.synchronizedRenderTransformCount, cold.SynchronizeRenderWorldTransforms());
        for (const auto entity : entities)
        {
            const auto& a = warm.GetRegistry();
            const auto& b = cold.GetRegistry();
            EXPECT_EQ(a.TryGet<SimulationWorldTransform>(entity)->matrix,
                      b.TryGet<SimulationWorldTransform>(entity)->matrix);
            EXPECT_EQ(a.TryGet<SimulationWorldTransform>(entity)->revision,
                      b.TryGet<SimulationWorldTransform>(entity)->revision);
            EXPECT_EQ(a.TryGet<PreviousSimulationWorldTransform>(entity)->matrix,
                      b.TryGet<PreviousSimulationWorldTransform>(entity)->matrix);
            EXPECT_EQ(a.TryGet<PreviousSimulationWorldTransform>(entity)->sourceRevision,
                      b.TryGet<PreviousSimulationWorldTransform>(entity)->sourceRevision);
            EXPECT_EQ(a.TryGet<RenderWorldTransform>(entity)->matrix,
                      b.TryGet<RenderWorldTransform>(entity)->matrix);
            EXPECT_EQ(a.TryGet<RenderWorldTransform>(entity)->sourceRevision,
                      b.TryGet<RenderWorldTransform>(entity)->sourceRevision);
        }
    };
    const auto move = [&](ECS::EntityHandle entity, float x)
    {
        ASSERT_TRUE(warm.SetLocalTransform(entity, MakeTranslation(x)));
        ASSERT_TRUE(cold.SetLocalTransform(entity, MakeTranslation(x)));
    };
    compare();
    move(root, 2);
    move(root, 3);
    compare();
    move(sibling, 8);
    move(root, 4);
    compare();
    move(parent, 10); // A disabled child still transmits the parent's motion.
    compare();
    move(middle, 2);
    move(root, 5); // A later root write must not hide the disabled ancestor.
    compare();
    EXPECT_FLOAT_EQ(warm.GetRegistry().TryGet<RenderWorldTransform>(child)->matrix[3].x, 12.0f);
    for (auto* runtime : {&warm, &cold})
    {
        ASSERT_TRUE(runtime->SetActive(sibling, false));
        ASSERT_TRUE(runtime->SetActive(middle, true)); // Same enabled count, different members.
    }
    move(root, 6);
    compare();
    move(child, 3);
    compare();
}

TEST(EcsTransformHierarchyValidation, PreviousAndKeepWorldTransformsAreDeterministic)
{
    RVX::SceneECS::SceneEcsRuntime runtime;
    const RVX::ECS::EntityHandle firstParent = runtime.CreateEntity();
    const RVX::ECS::EntityHandle secondParent = runtime.CreateEntity();
    const RVX::ECS::EntityHandle child = runtime.CreateEntity();
    ASSERT_TRUE(firstParent.IsValid());
    ASSERT_TRUE(secondParent.IsValid());
    ASSERT_TRUE(child.IsValid());

    ASSERT_TRUE(runtime.SetLocalTransform(firstParent, MakeTranslation(10.0f)));
    ASSERT_TRUE(runtime.SetLocalTransform(secondParent, MakeTranslation(100.0f)));
    ASSERT_TRUE(runtime.SetLocalTransform(child, MakeTranslation(3.0f)));
    ASSERT_EQ(runtime.Reparent(child, firstParent, RVX::SceneECS::ReparentMode::KeepLocal),
              RVX::SceneECS::ReparentResult::Applied);

    runtime.BeginSimulationFrame();
    ASSERT_TRUE(runtime.SetLocalTransform(firstParent, MakeTranslation(20.0f)));
    runtime.ResolveSimulationTransforms();

    const auto* childWorld = runtime.GetRegistry().TryGet<RVX::SceneECS::SimulationWorldTransform>(child);
    const auto* previousWorld =
        runtime.GetRegistry().TryGet<RVX::SceneECS::PreviousSimulationWorldTransform>(child);
    ASSERT_NE(childWorld, nullptr);
    ASSERT_NE(previousWorld, nullptr);
    EXPECT_NEAR(childWorld->matrix[3].x, 23.0f, 0.0001f);
    EXPECT_NEAR(previousWorld->matrix[3].x, 13.0f, 0.0001f);

    ASSERT_EQ(runtime.Reparent(child, secondParent, RVX::SceneECS::ReparentMode::KeepWorld),
              RVX::SceneECS::ReparentResult::Applied);
    const auto* childLocal = runtime.GetRegistry().TryGet<RVX::SceneECS::LocalTransform>(child);
    childWorld = runtime.GetRegistry().TryGet<RVX::SceneECS::SimulationWorldTransform>(child);
    ASSERT_NE(childLocal, nullptr);
    ASSERT_NE(childWorld, nullptr);
    EXPECT_NEAR(childLocal->translation.x, -77.0f, 0.0001f);
    EXPECT_NEAR(childWorld->matrix[3].x, 23.0f, 0.0001f);

    ASSERT_EQ(runtime.Detach(child, RVX::SceneECS::ReparentMode::KeepWorld),
              RVX::SceneECS::ReparentResult::Applied);
    childLocal = runtime.GetRegistry().TryGet<RVX::SceneECS::LocalTransform>(child);
    ASSERT_NE(childLocal, nullptr);
    EXPECT_NEAR(childLocal->translation.x, 23.0f, 0.0001f);
    EXPECT_FALSE(runtime.GetTransformHierarchy().GetParent(child).IsValid());
}
