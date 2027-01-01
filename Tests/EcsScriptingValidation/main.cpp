#include "Scripting/ECS/ScriptEcsBridge.h"

#include "Core/Log.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <vector>

namespace
{
    using namespace RVX;

    class LoggingEnvironment final : public ::testing::Environment
    {
    public:
        void SetUp() override
        {
            if (!Log::GetCoreLogger())
            {
                Log::Config config;
                config.enableRotation = false;
                config.logFileName = "EcsScriptingValidation.log";
                Log::Initialize(config);
            }
        }

        void TearDown() override
        {
            if (Log::GetCoreLogger())
            {
                Log::Shutdown();
            }
        }
    };

    [[maybe_unused]] ::testing::Environment* s_loggingEnvironment =
        ::testing::AddGlobalTestEnvironment(new LoggingEnvironment());

    class FakeScriptGateway final : public Scripting::IScriptEcsExecutionGateway
    {
    public:
        struct Entry
        {
            uint32 generation = 1;
            bool allocated = false;
            bool alive = false;
            bool started = false;
        };

        [[nodiscard]] Scripting::ScriptEcsInstanceHandle Create(
            const Scripting::ScriptEcsProgramRequest& request) override
        {
            ++createCalls;
            requests.push_back(request);
            if (onCreate)
            {
                onCreate();
            }
            if (!allowCreate || !request.scriptAssetId.IsValid() || request.configurationRevision == 0)
            {
                return Scripting::ScriptEcsInstanceHandle::Invalid();
            }
            uint32 index = RVX_INVALID_INDEX;
            if (freeEntries.empty())
            {
                index = static_cast<uint32>(entries.size());
                entries.push_back({});
            }
            else
            {
                index = freeEntries.back();
                freeEntries.pop_back();
            }
            entries[index].allocated = true;
            entries[index].alive = createAlive;
            entries[index].started = false;
            const auto handle = Scripting::ScriptEcsInstanceHandle::Create(
                index, entries[index].generation);
            createdInstances.push_back(handle);
            return handle;
        }

        [[nodiscard]] bool Start(Scripting::ScriptEcsInstanceHandle instance,
                                 ECS::SceneRuntimeId sceneRuntimeId,
                                 ECS::EntityHandle entity) override
        {
            ++startCalls;
            if (onStart)
            {
                onStart();
            }
            Entry* entry = Find(instance);
            if (!allowStart || entry == nullptr || !sceneRuntimeId.IsValid() || !entity.IsValid())
            {
                return false;
            }
            entry->started = true;
            return true;
        }

        [[nodiscard]] bool Update(Scripting::ScriptEcsInstanceHandle instance, float) override
        {
            ++updateCalls;
            return allowUpdate && Find(instance) != nullptr && Find(instance)->started;
        }

        [[nodiscard]] Scripting::ScriptEcsStopResult Stop(
            Scripting::ScriptEcsInstanceHandle instance) override
        {
            ++stopCalls;
            if (onStop)
            {
                onStop();
            }
            Entry* entry = Find(instance);
            if (entry == nullptr)
            {
                return Scripting::ScriptEcsStopResult::AlreadyAbsent;
            }
            if (failedStopAttempts != 0)
            {
                --failedStopAttempts;
                return Scripting::ScriptEcsStopResult::Failed;
            }
            entry->allocated = false;
            entry->alive = false;
            entry->started = false;
            ++entry->generation;
            if (entry->generation == 0)
            {
                ++entry->generation;
            }
            freeEntries.push_back(instance.GetIndex());
            stoppedInstances.push_back(instance);
            return Scripting::ScriptEcsStopResult::Stopped;
        }

        [[nodiscard]] bool Reload(Scripting::ScriptEcsInstanceHandle instance) override
        {
            ++reloadCalls;
            return allowReload && Find(instance) != nullptr;
        }

        [[nodiscard]] bool IsInstanceAlive(Scripting::ScriptEcsInstanceHandle instance) const override
        {
            const Entry* entry = Find(instance);
            return entry != nullptr && entry->alive;
        }

        [[nodiscard]] bool PrepareForShutdown() override
        {
            ++shutdownCalls;
            if (onShutdown)
            {
                onShutdown();
            }
            return allowShutdown && GetAllocatedCount() == 0;
        }

        [[nodiscard]] uint32 GetAllocatedCount() const
        {
            uint32 count = 0;
            for (const Entry& entry : entries)
            {
                count += entry.allocated ? 1u : 0u;
            }
            return count;
        }

        std::function<void()> onCreate;
        std::function<void()> onStart;
        std::function<void()> onStop;
        std::function<void()> onShutdown;
        bool allowCreate = true;
        bool createAlive = true;
        bool allowStart = true;
        bool allowUpdate = true;
        bool allowReload = true;
        bool allowShutdown = true;
        uint32 failedStopAttempts = 0;
        uint32 createCalls = 0;
        uint32 startCalls = 0;
        uint32 updateCalls = 0;
        uint32 stopCalls = 0;
        uint32 reloadCalls = 0;
        uint32 shutdownCalls = 0;
        std::vector<Scripting::ScriptEcsProgramRequest> requests;
        std::vector<Scripting::ScriptEcsInstanceHandle> createdInstances;
        std::vector<Scripting::ScriptEcsInstanceHandle> stoppedInstances;

    private:
        [[nodiscard]] Entry* Find(Scripting::ScriptEcsInstanceHandle instance)
        {
            return const_cast<Entry*>(static_cast<const FakeScriptGateway*>(this)->Find(instance));
        }

        [[nodiscard]] const Entry* Find(Scripting::ScriptEcsInstanceHandle instance) const
        {
            if (!instance.IsValid() || instance.GetIndex() >= entries.size())
            {
                return nullptr;
            }
            const Entry& entry = entries[instance.GetIndex()];
            return entry.allocated && entry.generation == instance.GetGeneration() ?
                       &entry :
                       nullptr;
        }

        std::vector<Entry> entries;
        std::vector<uint32> freeEntries;
    };

    class ScopedTempDirectory
    {
    public:
        ScopedTempDirectory()
            : path(std::filesystem::temp_directory_path() /
                   ("rvx_ecs_script_" +
                    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())))
        {
            std::error_code error;
            available = std::filesystem::create_directories(path, error) && !error;
        }

        ~ScopedTempDirectory()
        {
            std::error_code error;
            std::filesystem::remove_all(path, error);
        }

        std::filesystem::path path;
        bool available = false;
    };

    [[nodiscard]] SceneECS::SceneEcsTickResult Tick(SceneECS::SceneEcsRuntime& runtime)
    {
        return runtime.Tick({.variableDeltaSeconds = 1.0 / 60.0});
    }

    [[nodiscard]] ECS::EntityHandle AddScriptEntity(SceneECS::SceneEcsRuntime& runtime,
                                                     bool startOnLoad = true)
    {
        const ECS::EntityHandle entity = runtime.CreateEntity();
        if (!entity.IsValid())
        {
            return ECS::EntityHandle::Invalid();
        }
        if (!runtime.AddFragment<SceneECS::ScriptBehaviour>(
                entity, {.scriptAssetId = {.value = 700}, .configurationRevision = 1,
                         .startOnLoad = startOnLoad}) ||
            !runtime.AddFragment<SceneECS::ScriptExecutionIntent>(entity) ||
            !runtime.AddFragment<SceneECS::ScriptExecutionState>(entity))
        {
            return ECS::EntityHandle::Invalid();
        }
        return entity;
    }

    void SetIntent(SceneECS::SceneEcsRuntime& runtime,
                   ECS::EntityHandle entity,
                   SceneECS::ScriptExecutionCommand command,
                   uint64 sequence)
    {
        ASSERT_TRUE(runtime.SetFragment<SceneECS::ScriptExecutionIntent>(
            entity, {.command = command, .sequence = sequence}));
    }
} // namespace

TEST(EcsScriptingValidation, LifecycleUsesOnlyHandlesAndValueFragments)
{
    SceneECS::SceneEcsRuntime runtime;
    FakeScriptGateway gateway;
    Scripting::ScriptEcsBridge bridge(runtime, gateway);
    ASSERT_EQ(bridge.RegisterProcessors(), Scripting::ScriptEcsBridgeRegistrationResult::Registered);
    const ECS::EntityHandle entity = AddScriptEntity(runtime);

    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_EQ(gateway.createCalls, 1u);
    EXPECT_EQ(gateway.startCalls, 1u);
    EXPECT_EQ(gateway.updateCalls, 0u);
    const Scripting::ScriptEcsInstanceHandle instance =
        bridge.FindInstance(runtime.GetSceneRuntimeId(), entity);
    ASSERT_TRUE(instance.IsValid());

    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_EQ(gateway.updateCalls, 1u);
    const auto* state = runtime.GetRegistry().TryGet<SceneECS::ScriptExecutionState>(entity);
    ASSERT_NE(state, nullptr);
    EXPECT_EQ(state->status, SceneECS::ScriptBindingStatus::Running);
    EXPECT_EQ(state->lastAppliedConfigurationRevision, 1u);
}

TEST(EcsScriptingValidation, CommandsAdvanceOnlyAfterEffectsSucceedAndNeverRepeat)
{
    SceneECS::SceneEcsRuntime runtime;
    FakeScriptGateway gateway;
    Scripting::ScriptEcsBridge bridge(runtime, gateway);
    ASSERT_EQ(bridge.RegisterProcessors(), Scripting::ScriptEcsBridgeRegistrationResult::Registered);
    const ECS::EntityHandle entity = AddScriptEntity(runtime, false);
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_EQ(gateway.createCalls, 0u);

    SetIntent(runtime, entity, SceneECS::ScriptExecutionCommand::Start, 7);
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_EQ(gateway.createCalls, 1u);
    EXPECT_EQ(gateway.startCalls, 1u);
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_EQ(gateway.startCalls, 1u);

    gateway.allowReload = false;
    SetIntent(runtime, entity, SceneECS::ScriptExecutionCommand::Reload, 8);
    ASSERT_TRUE(Tick(runtime).succeeded);
    auto* failedReloadState = runtime.GetRegistry().TryGet<SceneECS::ScriptExecutionState>(entity);
    ASSERT_NE(failedReloadState, nullptr);
    EXPECT_EQ(failedReloadState->lastConsumedCommandSequence, 7u);
    gateway.allowReload = true;
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_EQ(gateway.reloadCalls, 2u);
    EXPECT_EQ(failedReloadState->lastConsumedCommandSequence, 8u);

    gateway.failedStopAttempts = 1;
    SetIntent(runtime, entity, SceneECS::ScriptExecutionCommand::Stop, 9);
    EXPECT_FALSE(Tick(runtime).succeeded);
    EXPECT_EQ(failedReloadState->lastConsumedCommandSequence, 8u);
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_EQ(failedReloadState->lastConsumedCommandSequence, 9u);
    EXPECT_EQ(gateway.GetAllocatedCount(), 0u);
}

TEST(EcsScriptingValidation, StaleGenerationAndDurableCleanupCannotReleaseReplacement)
{
    SceneECS::SceneEcsRuntime runtime;
    FakeScriptGateway gateway;
    Scripting::ScriptEcsBridge bridge(runtime, gateway);
    ASSERT_EQ(bridge.RegisterProcessors(), Scripting::ScriptEcsBridgeRegistrationResult::Registered);
    const ECS::EntityHandle originalEntity = AddScriptEntity(runtime);
    ASSERT_TRUE(Tick(runtime).succeeded);
    const Scripting::ScriptEcsInstanceHandle original =
        bridge.FindInstance(runtime.GetSceneRuntimeId(), originalEntity);
    ASSERT_TRUE(original.IsValid());

    ASSERT_EQ(runtime.RequestDestroy(
                  originalEntity, SceneECS::ToCleanupDomainMask(SceneECS::CleanupDomain::None)),
              SceneECS::DestroyRequestResult::Accepted);
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_FALSE(runtime.GetRegistry().IsAlive(originalEntity));
    EXPECT_EQ(gateway.Stop(original), Scripting::ScriptEcsStopResult::AlreadyAbsent);

    const ECS::EntityHandle replacementEntity = AddScriptEntity(runtime);
    ASSERT_TRUE(Tick(runtime).succeeded);
    const Scripting::ScriptEcsInstanceHandle replacement =
        bridge.FindInstance(runtime.GetSceneRuntimeId(), replacementEntity);
    ASSERT_TRUE(replacement.IsValid());
    EXPECT_NE(replacement, original);
    EXPECT_EQ(gateway.GetAllocatedCount(), 1u);
}

TEST(EcsScriptingValidation, StructuralAndCleanupCursorLossReconcileFromDurableState)
{
    SceneECS::SceneEcsRuntime runtime(1, 1);
    FakeScriptGateway gateway;
    Scripting::ScriptEcsBridge bridge(runtime, gateway);
    ASSERT_EQ(bridge.RegisterProcessors(), Scripting::ScriptEcsBridgeRegistrationResult::Registered);
    const ECS::EntityHandle first = AddScriptEntity(runtime);
    const ECS::EntityHandle second = AddScriptEntity(runtime);
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_EQ(gateway.GetAllocatedCount(), 2u);
    EXPECT_GE(bridge.GetDiagnosticsSnapshot().structuralContinuityLossCount, 1u);

    ASSERT_EQ(runtime.RequestDestroy(
                  first, SceneECS::ToCleanupDomainMask(SceneECS::CleanupDomain::None)),
              SceneECS::DestroyRequestResult::Accepted);
    ASSERT_EQ(runtime.RequestDestroy(
                  second, SceneECS::ToCleanupDomainMask(SceneECS::CleanupDomain::None)),
              SceneECS::DestroyRequestResult::Accepted);
    ASSERT_EQ(runtime.PublishPendingDestroyCleanup(), 2u);
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_FALSE(runtime.GetRegistry().IsAlive(first));
    EXPECT_FALSE(runtime.GetRegistry().IsAlive(second));
    EXPECT_EQ(gateway.GetAllocatedCount(), 0u);
    EXPECT_GE(bridge.GetDiagnosticsSnapshot().cleanupContinuityLossCount, 1u);
}

TEST(EcsScriptingValidation, FailedCleanupAndShutdownRetainEvidenceUntilRetry)
{
    SceneECS::SceneEcsRuntime runtime;
    FakeScriptGateway gateway;
    Scripting::ScriptEcsBridge bridge(runtime, gateway);
    ASSERT_EQ(bridge.RegisterProcessors(), Scripting::ScriptEcsBridgeRegistrationResult::Registered);
    const ECS::EntityHandle entity = AddScriptEntity(runtime);
    ASSERT_TRUE(Tick(runtime).succeeded);

    gateway.failedStopAttempts = 1;
    ASSERT_EQ(runtime.RequestDestroy(
                  entity, SceneECS::ToCleanupDomainMask(SceneECS::CleanupDomain::None)),
              SceneECS::DestroyRequestResult::Accepted);
    EXPECT_FALSE(Tick(runtime).succeeded);
    EXPECT_TRUE(runtime.GetRegistry().IsAlive(entity));
    const auto* pendingLifecycle =
        runtime.GetRegistry().TryGet<SceneECS::EntityLifecycleState>(entity);
    ASSERT_NE(pendingLifecycle, nullptr);
    EXPECT_EQ(pendingLifecycle->phase, SceneECS::EntityLifecyclePhase::PendingDestroy);
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_FALSE(runtime.GetRegistry().IsAlive(entity));

    ASSERT_TRUE(AddScriptEntity(runtime).IsValid());
    ASSERT_TRUE(Tick(runtime).succeeded);
    gateway.failedStopAttempts = 1;
    EXPECT_FALSE(bridge.PrepareForShutdown());
    EXPECT_EQ(gateway.GetAllocatedCount(), 1u);
    EXPECT_TRUE(bridge.PrepareForShutdown());
    EXPECT_EQ(gateway.GetAllocatedCount(), 0u);
}

TEST(EcsScriptingValidation, FailedCandidateStopRemainsOwned)
{
    SceneECS::SceneEcsRuntime runtime;
    FakeScriptGateway gateway;
    Scripting::ScriptEcsBridge bridge(runtime, gateway);
    ASSERT_EQ(bridge.RegisterProcessors(), Scripting::ScriptEcsBridgeRegistrationResult::Registered);
    const auto entity = AddScriptEntity(runtime);
    ASSERT_TRUE(Tick(runtime).succeeded);
    const auto original = bridge.FindInstance(runtime.GetSceneRuntimeId(), entity);
    ASSERT_TRUE(original.IsValid());
    ASSERT_TRUE(runtime.SetFragment<SceneECS::ScriptBehaviour>(
        entity, {.scriptAssetId = {.value = 701}, .configurationRevision = 2, .startOnLoad = true}));

    // Both the old binding's stop and the started candidate's rollback fail.
    gateway.failedStopAttempts = 2;
    ASSERT_FALSE(Tick(runtime).succeeded);
    ASSERT_EQ(gateway.createdInstances.size(), 2u);
    const auto candidate = gateway.createdInstances.back();
    EXPECT_EQ(bridge.FindInstance(runtime.GetSceneRuntimeId(), entity), original);
    EXPECT_EQ(bridge.GetDiagnosticsSnapshot().outstandingInstanceCount, 2u);

    for (int i = 0; i != 3; ++i)
    {
        gateway.failedStopAttempts = 1;
        EXPECT_FALSE(Tick(runtime).succeeded);
        EXPECT_EQ(gateway.createCalls, 2u);
        EXPECT_EQ(gateway.GetAllocatedCount(), 2u);
        EXPECT_EQ(bridge.FindInstance(runtime.GetSceneRuntimeId(), entity), original);
        const auto* state = runtime.GetRegistry().TryGet<SceneECS::ScriptExecutionState>(entity);
        ASSERT_NE(state, nullptr);
        EXPECT_EQ(state->lastAppliedConfigurationRevision, 1u);
    }

    ASSERT_TRUE(runtime.SetFragment<SceneECS::ScriptBehaviour>(
        entity, {.scriptAssetId = {.value = 702}, .configurationRevision = 3, .startOnLoad = true}));
    ASSERT_TRUE(runtime.SetActive(entity, false));
    gateway.failedStopAttempts = 1;
    EXPECT_FALSE(Tick(runtime).succeeded);
    EXPECT_EQ(gateway.createCalls, 2u);
    EXPECT_EQ(gateway.GetAllocatedCount(), 2u);

    ASSERT_TRUE(runtime.SetActive(entity, true));
    ASSERT_TRUE(runtime.SetFragment<SceneECS::ScriptBehaviour>(entity, {}));
    gateway.failedStopAttempts = 1;
    EXPECT_FALSE(Tick(runtime).succeeded);
    EXPECT_EQ(gateway.createCalls, 2u);
    EXPECT_EQ(gateway.GetAllocatedCount(), 2u);

    ASSERT_TRUE(runtime.SetFragment<SceneECS::ScriptBehaviour>(
        entity, {.scriptAssetId = {.value = 703}, .configurationRevision = 9, .startOnLoad = true}));
    gateway.failedStopAttempts = 0;
    ASSERT_TRUE(Tick(runtime).succeeded);
    const auto committed = bridge.FindInstance(runtime.GetSceneRuntimeId(), entity);
    ASSERT_TRUE(committed.IsValid());
    EXPECT_NE(committed, original);
    EXPECT_NE(committed, candidate);
    EXPECT_EQ(gateway.createCalls, 3u);
    ASSERT_EQ(gateway.requests.size(), 3u);
    EXPECT_EQ(gateway.requests.back().scriptAssetId.value, 703u);
    EXPECT_EQ(gateway.requests.back().configurationRevision, 9u);
    EXPECT_EQ(gateway.GetAllocatedCount(), 1u);
    EXPECT_EQ(gateway.stoppedInstances,
              (std::vector<Scripting::ScriptEcsInstanceHandle>{candidate, original}));
    EXPECT_EQ(gateway.Stop(candidate), Scripting::ScriptEcsStopResult::AlreadyAbsent);
    EXPECT_TRUE(gateway.IsInstanceAlive(committed));
    const auto* state = runtime.GetRegistry().TryGet<SceneECS::ScriptExecutionState>(entity);
    ASSERT_NE(state, nullptr);
    EXPECT_EQ(state->lastAppliedConfigurationRevision, 9u);
    EXPECT_TRUE(bridge.PrepareForShutdown());
}

TEST(EcsScriptingValidation, FailedCandidateRollbackAfterLivenessRejectionRetainsOwnership)
{
    SceneECS::SceneEcsRuntime runtime;
    FakeScriptGateway gateway;
    Scripting::ScriptEcsBridge bridge(runtime, gateway);
    ASSERT_EQ(bridge.RegisterProcessors(), Scripting::ScriptEcsBridgeRegistrationResult::Registered);
    const auto entity = AddScriptEntity(runtime);
    gateway.createAlive = false;
    gateway.failedStopAttempts = 1;
    static_cast<void>(Tick(runtime));
    ASSERT_EQ(gateway.createdInstances.size(), 1u);
    const auto rejected = gateway.createdInstances.back();
    EXPECT_EQ(gateway.GetAllocatedCount(), 1u);
    EXPECT_EQ(bridge.GetDiagnosticsSnapshot().outstandingInstanceCount, 1u);
    EXPECT_FALSE(bridge.FindInstance(runtime.GetSceneRuntimeId(), entity).IsValid());

    gateway.createAlive = true;
    ASSERT_TRUE(Tick(runtime).succeeded);
    const auto current = bridge.FindInstance(runtime.GetSceneRuntimeId(), entity);
    ASSERT_TRUE(current.IsValid());
    EXPECT_EQ(current.GetIndex(), rejected.GetIndex());
    EXPECT_NE(current, rejected);
    EXPECT_EQ(gateway.Stop(rejected), Scripting::ScriptEcsStopResult::AlreadyAbsent);
    EXPECT_EQ(gateway.GetAllocatedCount(), 1u);
    EXPECT_TRUE(bridge.PrepareForShutdown());
}

TEST(EcsScriptingValidation, PendingCandidateRetirementDelaysDestructionAcknowledgement)
{
    SceneECS::SceneEcsRuntime runtime;
    FakeScriptGateway gateway;
    Scripting::ScriptEcsBridge bridge(runtime, gateway);
    ASSERT_EQ(bridge.RegisterProcessors(), Scripting::ScriptEcsBridgeRegistrationResult::Registered);
    const auto entity = AddScriptEntity(runtime);
    const auto sibling = AddScriptEntity(runtime);
    ASSERT_TRUE(Tick(runtime).succeeded);
    const auto siblingInstance = bridge.FindInstance(runtime.GetSceneRuntimeId(), sibling);
    ASSERT_TRUE(siblingInstance.IsValid());
    const auto original = bridge.FindInstance(runtime.GetSceneRuntimeId(), entity);
    ASSERT_TRUE(original.IsValid());
    ASSERT_TRUE(runtime.SetFragment<SceneECS::ScriptBehaviour>(
        entity, {.scriptAssetId = {.value = 701}, .configurationRevision = 2, .startOnLoad = true}));

    // This time Start rejects the candidate. An unsuccessful compensating Stop
    // leaves it owned even though the main instance is still running.
    gateway.allowStart = false;
    gateway.failedStopAttempts = 1;
    static_cast<void>(Tick(runtime));
    ASSERT_EQ(gateway.createdInstances.size(), 3u);
    const auto candidate = gateway.createdInstances.back();
    EXPECT_EQ(bridge.GetDiagnosticsSnapshot().outstandingInstanceCount, 3u);

    ASSERT_EQ(runtime.RequestDestroy(
                  entity, SceneECS::ToCleanupDomainMask(SceneECS::CleanupDomain::None)),
              SceneECS::DestroyRequestResult::Accepted);
    ASSERT_EQ(runtime.RequestDestroy(
                  sibling, SceneECS::ToCleanupDomainMask(SceneECS::CleanupDomain::None)),
              SceneECS::DestroyRequestResult::Accepted);
    gateway.failedStopAttempts = 1;
    EXPECT_FALSE(Tick(runtime).succeeded);
    EXPECT_TRUE(runtime.GetRegistry().IsAlive(entity));
    EXPECT_TRUE(runtime.GetRegistry().IsAlive(sibling));
    EXPECT_TRUE(gateway.IsInstanceAlive(original));
    EXPECT_TRUE(gateway.IsInstanceAlive(siblingInstance));
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_FALSE(runtime.GetRegistry().IsAlive(entity));
    EXPECT_FALSE(runtime.GetRegistry().IsAlive(sibling));
    EXPECT_EQ(gateway.GetAllocatedCount(), 0u);
    EXPECT_EQ(gateway.stoppedInstances,
              (std::vector<Scripting::ScriptEcsInstanceHandle>{candidate, original, siblingInstance}));
}

TEST(EcsScriptingValidation, ShutdownKeepsCleanupAcknowledgementWithoutCreatingNewInstances)
{
    SceneECS::SceneEcsRuntime runtime;
    FakeScriptGateway gateway;
    Scripting::ScriptEcsBridge bridge(runtime, gateway);
    ASSERT_EQ(bridge.RegisterProcessors(), Scripting::ScriptEcsBridgeRegistrationResult::Registered);
    const auto entity = AddScriptEntity(runtime);
    ASSERT_TRUE(Tick(runtime).succeeded);
    ASSERT_TRUE(runtime.SetFragment<SceneECS::ScriptBehaviour>(
        entity, {.scriptAssetId = {.value = 701}, .configurationRevision = 2, .startOnLoad = true}));
    gateway.failedStopAttempts = 2;
    ASSERT_FALSE(Tick(runtime).succeeded);
    ASSERT_EQ(gateway.GetAllocatedCount(), 2u);

    gateway.failedStopAttempts = 1;
    EXPECT_FALSE(bridge.PrepareForShutdown());
    const auto late = AddScriptEntity(runtime);
    ASSERT_TRUE(late.IsValid());
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_EQ(gateway.createCalls, 2u);
    EXPECT_FALSE(bridge.FindInstance(runtime.GetSceneRuntimeId(), late).IsValid());
    ASSERT_EQ(runtime.RequestDestroy(
                  entity, SceneECS::ToCleanupDomainMask(SceneECS::CleanupDomain::None)),
              SceneECS::DestroyRequestResult::Accepted);

    ASSERT_TRUE(bridge.PrepareForShutdown());
    EXPECT_EQ(gateway.GetAllocatedCount(), 0u);
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_FALSE(runtime.GetRegistry().IsAlive(entity));
    EXPECT_FALSE(bridge.FindInstance(runtime.GetSceneRuntimeId(), late).IsValid());
    EXPECT_EQ(gateway.createCalls, 2u);
}

TEST(EcsScriptingValidation, ReplacementCallbacksCannotReenterBridgeShutdown)
{
    SceneECS::SceneEcsRuntime runtime;
    FakeScriptGateway gateway;
    Scripting::ScriptEcsBridge bridge(runtime, gateway);
    ASSERT_EQ(bridge.RegisterProcessors(), Scripting::ScriptEcsBridgeRegistrationResult::Registered);
    const auto entity = AddScriptEntity(runtime);
    ASSERT_TRUE(Tick(runtime).succeeded);
    const auto original = bridge.FindInstance(runtime.GetSceneRuntimeId(), entity);
    ASSERT_TRUE(original.IsValid());

    uint32 attemptedReentries = 0;
    const auto checkReentry = [&]
    {
        ++attemptedReentries;
        const uint32 stopCalls = gateway.stopCalls;
        // If an unguarded drain reaches Stop, reject it there so this negative
        // control never destroys the Binding held by the calling processor.
        gateway.failedStopAttempts = 1;
        EXPECT_FALSE(bridge.PrepareForShutdown());
        gateway.failedStopAttempts = 0;
        EXPECT_EQ(gateway.stopCalls, stopCalls);
        EXPECT_EQ(bridge.GetDiagnosticsSnapshot().shutdownPreparationCount, 0u);
        EXPECT_EQ(bridge.FindInstance(runtime.GetSceneRuntimeId(), entity), original);
    };
    gateway.onCreate = checkReentry;
    gateway.onStart = checkReentry;
    ASSERT_TRUE(runtime.SetFragment<SceneECS::ScriptBehaviour>(
        entity, {.scriptAssetId = {.value = 701}, .configurationRevision = 2, .startOnLoad = true}));
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_EQ(attemptedReentries, 2u);
    EXPECT_EQ(gateway.stopCalls, 1u);
    EXPECT_EQ(gateway.shutdownCalls, 0u);
    const auto committed = bridge.FindInstance(runtime.GetSceneRuntimeId(), entity);
    ASSERT_TRUE(committed.IsValid());
    EXPECT_NE(committed, original);

    gateway.onCreate = {};
    gateway.onStart = {};
    const uint32 updates = gateway.updateCalls;
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_EQ(gateway.updateCalls, updates + 1u);
    EXPECT_TRUE(bridge.PrepareForShutdown());
}

TEST(EcsScriptingValidation, CleanupCallbackCannotReenterBridgeShutdown)
{
    SceneECS::SceneEcsRuntime runtime;
    FakeScriptGateway gateway;
    Scripting::ScriptEcsBridge bridge(runtime, gateway);
    ASSERT_EQ(bridge.RegisterProcessors(), Scripting::ScriptEcsBridgeRegistrationResult::Registered);
    const auto entity = AddScriptEntity(runtime);
    ASSERT_TRUE(Tick(runtime).succeeded);

    // Stop the Gameplay producer while retaining an instance for retry.
    // Issue the destroy at a legal owner boundary. The next Stop then
    // runs inside EndFrameCleanup and must reject nested shutdown.
    gateway.failedStopAttempts = 1;
    ASSERT_FALSE(bridge.PrepareForShutdown());
    ASSERT_EQ(gateway.stopCalls, 1u);
    ASSERT_EQ(runtime.RequestDestroy(
                  entity, SceneECS::ToCleanupDomainMask(SceneECS::CleanupDomain::None)),
              SceneECS::DestroyRequestResult::Accepted);

    bool attemptedReentry = false;
    gateway.onStop = [&]
    {
        if (attemptedReentry)
        {
            return;
        }
        attemptedReentry = true;
        gateway.failedStopAttempts = 1;
        EXPECT_FALSE(bridge.PrepareForShutdown());
        gateway.failedStopAttempts = 0;
    };
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_TRUE(attemptedReentry);
    EXPECT_EQ(gateway.stopCalls, 2u);
    EXPECT_EQ(gateway.shutdownCalls, 0u);
    EXPECT_EQ(bridge.GetDiagnosticsSnapshot().shutdownPreparationCount, 1u);
    EXPECT_FALSE(runtime.GetRegistry().IsAlive(entity));
    EXPECT_EQ(gateway.GetAllocatedCount(), 0u);

    gateway.onStop = {};
    EXPECT_TRUE(bridge.PrepareForShutdown());
    EXPECT_EQ(gateway.stopCalls, 2u);
    EXPECT_EQ(gateway.shutdownCalls, 1u);
}

TEST(EcsScriptingValidation, ShutdownCallbacksCannotReenterBridgeShutdown)
{
    SceneECS::SceneEcsRuntime runtime;
    FakeScriptGateway gateway;
    Scripting::ScriptEcsBridge bridge(runtime, gateway);
    ASSERT_EQ(bridge.RegisterProcessors(), Scripting::ScriptEcsBridgeRegistrationResult::Registered);
    ASSERT_TRUE(AddScriptEntity(runtime).IsValid());
    ASSERT_TRUE(Tick(runtime).succeeded);

    bool fromStop = false;
    gateway.onStop = [&]
    {
        if (fromStop)
        {
            return;
        }
        fromStop = true;
        gateway.failedStopAttempts = 1;
        EXPECT_FALSE(bridge.PrepareForShutdown());
        gateway.failedStopAttempts = 0;
    };
    bool fromGatewayShutdown = false;
    gateway.onShutdown = [&]
    {
        if (fromGatewayShutdown)
        {
            return;
        }
        fromGatewayShutdown = true;
        EXPECT_FALSE(bridge.PrepareForShutdown());
    };

    EXPECT_TRUE(bridge.PrepareForShutdown());
    EXPECT_TRUE(fromStop);
    EXPECT_TRUE(fromGatewayShutdown);
    EXPECT_EQ(gateway.stopCalls, 1u);
    EXPECT_EQ(gateway.shutdownCalls, 1u);
    EXPECT_EQ(bridge.GetDiagnosticsSnapshot().shutdownPreparationCount, 1u);
    EXPECT_EQ(gateway.GetAllocatedCount(), 0u);
}

TEST(EcsScriptingValidation, ProcessorRegistrationIsAtomicAndDoesNotInstallLegacyFallback)
{
    SceneECS::SceneEcsRuntime runtime;
    FakeScriptGateway firstGateway;
    FakeScriptGateway secondGateway;
    Scripting::ScriptEcsBridge first(runtime, firstGateway);
    Scripting::ScriptEcsBridge second(runtime, secondGateway);
    ASSERT_EQ(first.RegisterProcessors(), Scripting::ScriptEcsBridgeRegistrationResult::Registered);
    EXPECT_EQ(second.RegisterProcessors(),
              Scripting::ScriptEcsBridgeRegistrationResult::ProcessorRegistrationFailed);
    ASSERT_TRUE(AddScriptEntity(runtime).IsValid());
    ASSERT_TRUE(Tick(runtime).succeeded);
    EXPECT_EQ(firstGateway.createCalls, 1u);
    EXPECT_EQ(secondGateway.createCalls, 0u);
}

TEST(EcsScriptingValidation, ProductionGatewayRequiresReturnedTableAndRetainsLiveInstanceOnReloadFailure)
{
    SCOPED_TRACE("create temporary script directory");
    ScopedTempDirectory directory;
    if (!directory.available)
    {
        GTEST_SKIP() << "Temporary scripting test directory is unavailable.";
    }
    const std::filesystem::path scriptPath = directory.path / "pure_ecs.lua";
    {
        std::ofstream script(scriptPath);
        ASSERT_TRUE(script.is_open());
        script << "return { OnStart = function(self) self.started = true end, "
                  "OnUpdate = function(self, dt) self.last_dt = dt end, "
                  "OnDestroy = function(self) observe_destroy() self.destroyed = true end }";
    }

    ScriptingSubsystem subsystem;
    ScriptingSubsystemConfig config;
    config.scriptsDirectory = directory.path;
    config.enableHotReload = false;
    subsystem.Configure(config);
    SCOPED_TRACE("initialize scripting subsystem");
    subsystem.Initialize();
    ASSERT_TRUE(subsystem.GetLuaState().IsInitialized());

    uint64 sourceRevision = 1;
    // Gateway destruction can still invoke OnDestroy after a failed assertion.
    uint32 destroyCalls = 0;
    bool nestedUpdate = false;
    Scripting::ScriptEcsInstanceHandle instance = Scripting::ScriptEcsInstanceHandle::Invalid();
    Scripting::ScriptEcsEngineGateway gateway(
        subsystem,
        [&sourceRevision](AssetId assetId) -> std::optional<Scripting::ScriptEcsSource>
        {
            if (assetId.value != 900)
            {
                return std::nullopt;
            }
            return Scripting::ScriptEcsSource{
                .relativePath = "pure_ecs.lua",
                .sourceRevision = sourceRevision,
            };
        });
    SCOPED_TRACE("create Lua-backed ECS instance");
    instance = gateway.Create({
        .scriptAssetId = {.value = 900},
        .configurationRevision = 1,
    });
    ASSERT_TRUE(instance.IsValid());
    subsystem.GetState().set_function("observe_destroy", [&] {
        ++destroyCalls;
        nestedUpdate = gateway.Update(instance, 0.0f);
    });
    SCOPED_TRACE("start and update Lua-backed ECS instance");
    ASSERT_TRUE(gateway.Start(instance, ECS::SceneRuntimeId(1), ECS::EntityHandle::Create(2, 1)));
    ASSERT_TRUE(gateway.Update(instance, 0.25f));

    {
        std::ofstream script(scriptPath, std::ios::trunc);
        ASSERT_TRUE(script.is_open());
        script << "return 42";
    }
    ++sourceRevision;
    SCOPED_TRACE("reject non-table reload while retaining old instance");
    EXPECT_FALSE(gateway.Reload(instance));
    EXPECT_TRUE(gateway.IsInstanceAlive(instance));
    EXPECT_EQ(gateway.Stop(instance), Scripting::ScriptEcsStopResult::Stopped);
    EXPECT_EQ(destroyCalls, 1u);
    EXPECT_FALSE(nestedUpdate);
    EXPECT_TRUE(gateway.PrepareForShutdown());
    subsystem.Deinitialize();
}
