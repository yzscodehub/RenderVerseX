#include "Scene/ECS/SceneEcsRuntime.h"

#include <gtest/gtest.h>

#include <memory>
#include <thread>
#include <utility>

namespace
{
    struct SpawnProbe
    {
        RVX::uint32 value = 0;
    };

    static_assert(RVX::ECS::Fragment<SpawnProbe>);

    RVX::SceneECS::RuntimeEntityDesc MakeEntityDesc(float x, bool active = true)
    {
        RVX::SceneECS::RuntimeEntityDesc desc;
        desc.localTransform.translation = {x, 0.0f, 0.0f};
        desc.bounds.extents = {1.0f, 2.0f, 3.0f};
        desc.active.value = active;
        desc.layer.value = 7;
        return desc;
    }

    RVX::uint64 NextStructuralSequence(const RVX::SceneECS::SceneEcsRuntime& runtime)
    {
        return runtime.GetRegistry().GetStructuralJournal().GetNextSequence();
    }
} // namespace

TEST(EcsSceneSpawnTransactionValidation, CommitsBaselineFragmentsLocalAndExternalParents)
{
    RVX::SceneECS::SceneEcsRuntime runtime;
    const RVX::ECS::EntityHandle existingParent = runtime.CreateEntity(MakeEntityDesc(40.0f));
    ASSERT_TRUE(existingParent.IsValid());
    const RVX::SceneECS::SceneEntityRef existingParentRef = runtime.GetEntityRef(existingParent);
    ASSERT_TRUE(existingParentRef.IsValid());

    auto transaction = runtime.BeginSpawnTransaction();
    const auto root = transaction.Create(MakeEntityDesc(10.0f));
    const auto child = transaction.Create(MakeEntityDesc(2.0f, false));
    const auto externallyParented = transaction.Create(MakeEntityDesc(3.0f));
    ASSERT_TRUE(root.IsValid());
    ASSERT_TRUE(child.IsValid());
    ASSERT_TRUE(externallyParented.IsValid());
    ASSERT_TRUE(transaction.Add<SpawnProbe>(root, {.value = 11}));
    ASSERT_TRUE(transaction.Add<SpawnProbe>(child, {.value = 22}));
    ASSERT_TRUE(transaction.SetParent(child, root));
    ASSERT_TRUE(transaction.SetParent(externallyParented, existingParentRef));

    const RVX::SceneECS::SceneSpawnCommitResult result = transaction.Commit();
    ASSERT_TRUE(result.IsApplied());
    EXPECT_EQ(result.GetError(), RVX::ECS::CommandError::None);

    const RVX::ECS::EntityHandle rootEntity = result.GetEntity(root);
    const RVX::ECS::EntityHandle childEntity = result.GetEntity(child);
    const RVX::ECS::EntityHandle externallyParentedEntity = result.GetEntity(externallyParented);
    ASSERT_TRUE(rootEntity.IsValid());
    ASSERT_TRUE(childEntity.IsValid());
    ASSERT_TRUE(externallyParentedEntity.IsValid());

    const RVX::SceneECS::SceneEntityRef rootRef = result.GetEntityRef(root);
    ASSERT_TRUE(rootRef.IsValid());
    EXPECT_EQ(rootRef.sceneRuntimeId, runtime.GetSceneRuntimeId());
    EXPECT_EQ(rootRef.entity, rootEntity);
    EXPECT_EQ(runtime.GetEntityRef(rootEntity), rootRef);

    const auto& registry = runtime.GetRegistry();
    ASSERT_NE(registry.TryGet<RVX::SceneECS::LocalTransform>(rootEntity), nullptr);
    ASSERT_NE(registry.TryGet<RVX::SceneECS::SimulationWorldTransform>(rootEntity), nullptr);
    ASSERT_NE(registry.TryGet<RVX::SceneECS::PreviousSimulationWorldTransform>(rootEntity), nullptr);
    ASSERT_NE(registry.TryGet<RVX::SceneECS::RenderWorldTransform>(rootEntity), nullptr);
    ASSERT_NE(registry.TryGet<RVX::SceneECS::Bounds>(rootEntity), nullptr);
    ASSERT_NE(registry.TryGet<RVX::SceneECS::Active>(rootEntity), nullptr);
    ASSERT_NE(registry.TryGet<RVX::SceneECS::Layer>(rootEntity), nullptr);
    ASSERT_NE(registry.TryGet<RVX::SceneECS::EntityLifecycleState>(rootEntity), nullptr);
    ASSERT_NE(registry.TryGet<SpawnProbe>(rootEntity), nullptr);
    EXPECT_EQ(registry.TryGet<SpawnProbe>(rootEntity)->value, 11u);
    ASSERT_NE(registry.TryGet<SpawnProbe>(childEntity), nullptr);
    EXPECT_EQ(registry.TryGet<SpawnProbe>(childEntity)->value, 22u);
    EXPECT_FALSE(registry.IsEnabled(childEntity));
    ASSERT_NE(registry.TryGet<RVX::SceneECS::Active>(childEntity), nullptr);
    EXPECT_FALSE(registry.TryGet<RVX::SceneECS::Active>(childEntity)->value);
    EXPECT_EQ(runtime.GetTransformHierarchy().GetParent(childEntity), rootEntity);
    EXPECT_EQ(runtime.GetTransformHierarchy().GetParent(externallyParentedEntity), existingParent);
}

TEST(EcsSceneSpawnTransactionValidation, RejectsInvalidParentAndLocalCycleWithoutPublication)
{
    RVX::SceneECS::SceneEcsRuntime runtime;
    const RVX::uint32 entityCountBefore = runtime.GetRegistry().GetEntityCount();
    const RVX::uint64 journalBefore = NextStructuralSequence(runtime);

    auto invalidParentTransaction = runtime.BeginSpawnTransaction();
    const auto invalidParentChild = invalidParentTransaction.Create();
    ASSERT_TRUE(invalidParentChild.IsValid());
    ASSERT_TRUE(invalidParentTransaction.SetParent(
        invalidParentChild, RVX::ECS::EntityHandle::Create(999u, 0u)));
    const RVX::SceneECS::SceneSpawnCommitResult invalidParentResult =
        invalidParentTransaction.Commit();
    EXPECT_TRUE(invalidParentResult.IsRejected());
    EXPECT_FALSE(invalidParentResult.GetEntity(invalidParentChild).IsValid());
    EXPECT_FALSE(invalidParentResult.GetEntityRef(invalidParentChild).IsValid());
    EXPECT_EQ(runtime.GetRegistry().GetEntityCount(), entityCountBefore);
    EXPECT_EQ(NextStructuralSequence(runtime), journalBefore);

    auto cycleTransaction = runtime.BeginSpawnTransaction();
    const auto first = cycleTransaction.Create();
    const auto second = cycleTransaction.Create();
    ASSERT_TRUE(cycleTransaction.SetParent(first, second));
    ASSERT_TRUE(cycleTransaction.SetParent(second, first));
    const RVX::SceneECS::SceneSpawnCommitResult cycleResult = cycleTransaction.Commit();
    EXPECT_TRUE(cycleResult.IsRejected());
    EXPECT_FALSE(cycleResult.GetEntity(first).IsValid());
    EXPECT_FALSE(cycleResult.GetEntity(second).IsValid());
    EXPECT_EQ(runtime.GetRegistry().GetEntityCount(), entityCountBefore);
    EXPECT_EQ(NextStructuralSequence(runtime), journalBefore);
}

TEST(EcsSceneSpawnTransactionValidation, DuplicateAndAuthorityFragmentsRejectWithoutJournalPrefix)
{
    RVX::SceneECS::SceneEcsRuntime runtime;
    const RVX::uint32 entityCountBefore = runtime.GetRegistry().GetEntityCount();
    const RVX::uint64 journalBefore = NextStructuralSequence(runtime);

    auto duplicateTransaction = runtime.BeginSpawnTransaction();
    const auto duplicateEntity = duplicateTransaction.Create();
    ASSERT_TRUE(duplicateTransaction.Add<SpawnProbe>(duplicateEntity, {.value = 1}));
    ASSERT_TRUE(duplicateTransaction.Add<SpawnProbe>(duplicateEntity, {.value = 2}));
    const RVX::SceneECS::SceneSpawnCommitResult duplicateResult = duplicateTransaction.Commit();
    EXPECT_TRUE(duplicateResult.IsRejected());
    EXPECT_FALSE(duplicateResult.GetEntity(duplicateEntity).IsValid());
    EXPECT_FALSE(duplicateResult.GetEntityRef(duplicateEntity).IsValid());
    EXPECT_EQ(runtime.GetRegistry().GetEntityCount(), entityCountBefore);
    EXPECT_EQ(NextStructuralSequence(runtime), journalBefore);

    auto authorityTransaction = runtime.BeginSpawnTransaction();
    const auto authorityEntity = authorityTransaction.Create();
    EXPECT_FALSE(authorityTransaction.Add<RVX::SceneECS::Active>(authorityEntity, {.value = false}));
    const RVX::SceneECS::SceneSpawnCommitResult authorityResult = authorityTransaction.Commit();
    EXPECT_TRUE(authorityResult.IsRejected());
    EXPECT_FALSE(authorityResult.GetEntity(authorityEntity).IsValid());
    EXPECT_EQ(runtime.GetRegistry().GetEntityCount(), entityCountBefore);
    EXPECT_EQ(NextStructuralSequence(runtime), journalBefore);
}

TEST(EcsSceneSpawnTransactionValidation, SceneEntityRefsCarryExactSceneAndGenerationIdentity)
{
    RVX::SceneECS::SceneEcsRuntime runtime;
    const RVX::ECS::EntityHandle entity = runtime.CreateEntity();
    ASSERT_TRUE(entity.IsValid());

    const RVX::SceneECS::SceneEcsRuntime& constRuntime = runtime;
    const RVX::SceneECS::SceneEntityRef reference = constRuntime.GetEntityRef(entity);
    ASSERT_TRUE(reference.IsValid());
    EXPECT_EQ(reference.sceneRuntimeId, runtime.GetSceneRuntimeId());
    EXPECT_EQ(reference.entity, entity);

    const RVX::ECS::EntityHandle stale = RVX::ECS::EntityHandle::Create(
        entity.GetIndex(), entity.GetGeneration() + 1u);
    EXPECT_FALSE(constRuntime.GetEntityRef(stale).IsValid());

    RVX::SceneECS::SceneEcsRuntime foreignRuntime;
    const RVX::SceneECS::SceneEntityRef foreignReference =
        foreignRuntime.GetEntityRef(foreignRuntime.CreateEntity());
    ASSERT_TRUE(foreignReference.IsValid());
    auto transaction = runtime.BeginSpawnTransaction();
    const auto child = transaction.Create();
    EXPECT_FALSE(transaction.SetParent(child, foreignReference));
    EXPECT_TRUE(transaction.Commit().IsRejected());
}

TEST(EcsSceneSpawnTransactionValidation, RepairSpawnRejectsForeignRecordingTokens)
{
    using namespace RVX;
    using namespace RVX::SceneECS;

    enum class Operation : uint8 { Add, LocalChild, LocalParent, SceneRefChild, HandleChild };
    for (bool crossScene : {false, true})
    {
        SCOPED_TRACE(crossScene);
        for (const auto operation : {Operation::Add, Operation::LocalChild,
                                     Operation::LocalParent, Operation::SceneRefChild,
                                     Operation::HandleChild})
        {
            SCOPED_TRACE(static_cast<uint32>(operation));
            SceneEcsRuntime runtime;
            SceneEcsRuntime other;
            const auto existing = runtime.CreateEntity();
            ASSERT_TRUE(existing.IsValid());
            const auto count = runtime.GetRegistry().GetEntityCount();
            const auto next = NextStructuralSequence(runtime);

            auto foreignOwner = (crossScene ? other : runtime).BeginSpawnTransaction();
            const auto foreignToken = foreignOwner.Create();
            ASSERT_TRUE(foreignToken.IsValid());

            auto local = runtime.BeginSpawnTransaction();
            const auto root = local.Create();
            const auto child = local.Create();
            ASSERT_TRUE(root.IsValid());
            ASSERT_TRUE(child.IsValid());
            EXPECT_NE(root, foreignToken);

            switch (operation)
            {
                case Operation::Add:
                    EXPECT_FALSE(local.Add<SpawnProbe>(foreignToken, {.value = 23}));
                    break;
                case Operation::LocalChild:
                    EXPECT_FALSE(local.SetParent(foreignToken, child));
                    break;
                case Operation::LocalParent:
                    EXPECT_FALSE(local.SetParent(child, foreignToken));
                    break;
                case Operation::SceneRefChild:
                    EXPECT_FALSE(local.SetParent(foreignToken, runtime.GetEntityRef(existing)));
                    break;
                case Operation::HandleChild:
                    EXPECT_FALSE(local.SetParent(foreignToken, existing));
                    break;
            }

            const auto rejected = local.Commit();
            EXPECT_TRUE(rejected.IsRejected());
            EXPECT_EQ(rejected.GetError(), ECS::CommandError::InvalidTarget);
            EXPECT_FALSE(rejected.GetEntity(root).IsValid());
            EXPECT_FALSE(rejected.GetEntityRef(child).IsValid());
            EXPECT_EQ(runtime.GetRegistry().GetEntityCount(), count);
            EXPECT_EQ(NextStructuralSequence(runtime), next);

            // Rejecting the misuse leaves the other builder free to publish.
            ASSERT_TRUE(foreignOwner.Add<SpawnProbe>(foreignToken, {.value = 42}));
            const auto foreignResult = foreignOwner.Commit();
            EXPECT_TRUE(foreignResult.GetEntity(foreignToken).IsValid());
            EXPECT_FALSE(foreignResult.GetEntity(root).IsValid());
        }
    }
}

TEST(EcsSceneSpawnTransactionValidation, RepairSpawnCommitResultsAcceptOnlyTheirOwnTokens)
{
    using namespace RVX::SceneECS;

    for (bool crossScene : {false, true})
    {
        SCOPED_TRACE(crossScene);
        SceneEcsRuntime runtime;
        SceneEcsRuntime another;
        auto first = runtime.BeginSpawnTransaction();
        auto second = (crossScene ? another : runtime).BeginSpawnTransaction();
        const auto a = first.Create();
        const auto b = second.Create();
        ASSERT_TRUE(a.IsValid());
        ASSERT_TRUE(b.IsValid());
        EXPECT_NE(a, b);

        auto firstResult = first.Commit();
        auto secondResult = second.Commit();
        ASSERT_TRUE(firstResult.IsApplied());
        ASSERT_TRUE(secondResult.IsApplied());
        EXPECT_TRUE(firstResult.GetEntity(a).IsValid());
        EXPECT_EQ(firstResult.GetEntityRef(a).sceneRuntimeId, runtime.GetSceneRuntimeId());
        EXPECT_TRUE(secondResult.GetEntity(b).IsValid());
        EXPECT_EQ(secondResult.GetEntityRef(b).sceneRuntimeId,
                  (crossScene ? another : runtime).GetSceneRuntimeId());
        EXPECT_FALSE(firstResult.GetEntity(b).IsValid());
        EXPECT_FALSE(firstResult.GetEntityRef(b).IsValid());
        EXPECT_FALSE(secondResult.GetEntity(a).IsValid());
        EXPECT_FALSE(secondResult.GetEntityRef(a).IsValid());

        // Copying preserves the map. Moving transfers the map and its identity.
        const auto copied = firstResult;
        auto assigned = secondResult;
        assigned = copied;
        EXPECT_EQ(assigned.GetEntityRef(a), firstResult.GetEntityRef(a));
        EXPECT_EQ(assigned.GetEntity(a), firstResult.GetEntity(a));
        EXPECT_FALSE(assigned.GetEntity(b).IsValid());
        EXPECT_FALSE(assigned.GetEntityRef(b).IsValid());
        EXPECT_TRUE(secondResult.GetEntity(b).IsValid());
        auto moved = std::move(firstResult);
        EXPECT_TRUE(firstResult.IsRejected());
        EXPECT_FALSE(firstResult.GetEntity(a).IsValid());
        EXPECT_EQ(moved.GetEntityRef(a), copied.GetEntityRef(a));
        EXPECT_TRUE(moved.GetEntity(a).IsValid());
        EXPECT_FALSE(moved.GetEntity(b).IsValid());

        secondResult = std::move(moved);
        EXPECT_TRUE(moved.IsRejected());
        EXPECT_TRUE(secondResult.GetEntity(a).IsValid());
        EXPECT_FALSE(secondResult.GetEntity(b).IsValid());
    }
}

TEST(EcsSceneSpawnTransactionValidation, RepairSpawnMovesPreserveSourceIdentity)
{
    using namespace RVX;
    using namespace RVX::SceneECS;

    SceneEcsRuntime runtime;
    auto first = runtime.BeginSpawnTransaction();
    const auto root = first.Create();
    const auto child = first.Create();
    ASSERT_TRUE(first.SetParent(child, root));

    auto constructed = std::move(first);
    EXPECT_TRUE(first.IsCommitted());
    EXPECT_FALSE(first.Create().IsValid());
    EXPECT_EQ(first.Commit().GetError(), ECS::CommandError::InvalidTarget);
    ASSERT_TRUE(constructed.Add<SpawnProbe>(root, {.value = 14}));

    auto assigned = runtime.BeginSpawnTransaction();
    const auto replaced = assigned.Create();
    ASSERT_TRUE(replaced.IsValid());
    assigned = std::move(constructed);
    EXPECT_FALSE(constructed.SetParent(child, root));
    EXPECT_EQ(constructed.Commit().GetError(), ECS::CommandError::InvalidTarget);
    ASSERT_TRUE(assigned.Add<SpawnProbe>(child, {.value = 15}));

    const auto result = assigned.Commit();
    ASSERT_TRUE(result.IsApplied());
    ASSERT_TRUE(result.GetEntity(root).IsValid());
    ASSERT_TRUE(result.GetEntity(child).IsValid());
    EXPECT_EQ(runtime.GetTransformHierarchy().GetParent(result.GetEntity(child)), result.GetEntity(root));
    EXPECT_FALSE(result.GetEntity(replaced).IsValid());
    EXPECT_FALSE(result.GetEntityRef(replaced).IsValid());

    auto abandoned = runtime.BeginSpawnTransaction();
    const auto discarded = abandoned.Create();
    auto replacement = runtime.BeginSpawnTransaction();
    ASSERT_TRUE(replacement.Create().IsValid());
    abandoned = std::move(replacement);
    EXPECT_FALSE(abandoned.Add<SpawnProbe>(discarded));
    EXPECT_EQ(abandoned.Commit().GetError(), ECS::CommandError::InvalidTarget);
}

TEST(EcsSceneSpawnTransactionValidation, RepairSpawnRejectsClosedAndDestroyedScenes)
{
    using namespace RVX;
    using namespace RVX::SceneECS;

    // A retained port deliberately keeps the submission state alive. A weak
    // pointer alone would fail to catch that its underlying Scene is gone.
    for (bool keepPort : {false, true})
    {
        SCOPED_TRACE(keepPort);
        auto runtime = std::make_unique<SceneEcsRuntime>();
        auto port = keepPort ? runtime->AcquireCommandSubmissionPort()
                             : SceneCommandSubmissionPort{};
        auto recorder = runtime->BeginSpawnTransaction();
        const auto local = recorder.Create();
        auto committer = runtime->BeginSpawnTransaction();
        const auto pending = committer.Create();
        ASSERT_TRUE(local.IsValid());
        ASSERT_TRUE(pending.IsValid());
        runtime.reset();
        EXPECT_FALSE(port.IsOpen());
        // Gate the expired commit on this probe. The pre-fix implementation
        // safely fails here before any dereference of the former Scene.
        ASSERT_FALSE(recorder.Add<SpawnProbe>(local));
        const auto rejected = committer.Commit();
        EXPECT_TRUE(rejected.IsRejected());
        EXPECT_EQ(rejected.GetError(), ECS::CommandError::InvalidTarget);
        EXPECT_FALSE(rejected.GetEntity(pending).IsValid());
    }

    SceneEcsRuntime closing;
    auto beforeShutdown = closing.BeginSpawnTransaction();
    const auto pending = beforeShutdown.Create();
    ASSERT_TRUE(pending.IsValid());
    const auto next = NextStructuralSequence(closing);
    closing.BeginShutdown();
    EXPECT_FALSE(closing.BeginSpawnTransaction().Create().IsValid());
    const auto rejected = beforeShutdown.Commit();
    EXPECT_TRUE(rejected.IsRejected());
    EXPECT_EQ(rejected.GetError(), ECS::CommandError::InvalidTarget);
    EXPECT_EQ(NextStructuralSequence(closing), next);
}

TEST(EcsSceneSpawnTransactionValidation, RepairSpawnRejectsNonOwnerThreadRecording)
{
    using namespace RVX;
    using namespace RVX::SceneECS;

    SceneEcsRuntime runtime;
    auto transaction = runtime.BeginSpawnTransaction();
    ASSERT_TRUE(transaction.Create().IsValid());
    const auto next = NextStructuralSequence(runtime);
    bool recorded = false;
    SceneSpawnCommitResult committed;
    std::thread foreign([&]
    {
        recorded = transaction.Create().IsValid();
        committed = transaction.Commit();
    });
    foreign.join();
    EXPECT_FALSE(recorded);
    EXPECT_TRUE(committed.IsRejected());
    EXPECT_EQ(committed.GetError(), ECS::CommandError::InvalidTarget);
    EXPECT_EQ(NextStructuralSequence(runtime), next);
}
