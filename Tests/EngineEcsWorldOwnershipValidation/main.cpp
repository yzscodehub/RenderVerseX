#include "Core/Job/JobSystem.h"
#include "Core/Log.h"
#include "Core/Subsystem/SubsystemCollection.h"
#include "Engine/Engine.h"
#include "Render/RenderSubsystem.h"
#include "Resource/ResourceSubsystem.h"
#include "Runtime/Window/WindowSubsystem.h"
#include "World/World.h"

#include <gtest/gtest.h>

#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace
{
using namespace RVX;

template<typename T>
concept HasIndependentRenderShutdown = requires(T& value)
{
    value.ShutdownRenderRuntime();
};

template<typename T>
concept HasLegacyRetirementService = requires(T& value)
{
    value.GetSceneAssetRetirementService();
};

static_assert(!HasIndependentRenderShutdown<Engine>);
static_assert(!HasLegacyRetirementService<Engine>);
static_assert(!std::is_default_constructible_v<Engine>);
static_assert(!std::is_copy_constructible_v<EngineRuntimeDependencies>);
static_assert(std::is_nothrow_move_constructible_v<EngineRuntimeDependencies>);

class LogEnvironment final : public ::testing::Environment
{
public:
    void SetUp() override { Log::Initialize(); }
    void TearDown() override { Log::Shutdown(); }
};

[[maybe_unused]] ::testing::Environment* const g_logEnvironment =
    ::testing::AddGlobalTestEnvironment(new LogEnvironment());

struct JobSystemCleanup
{
    ~JobSystemCleanup() { JobSystem::Get().Shutdown(); }
};

class CleanupObserverSubsystem final : public EngineSubsystem
{
public:
    const char* GetName() const override { return "CleanupObserverSubsystem"; }
    void Deinitialize() override { ++cleanups; }
    int cleanups = 0;
};

class ThrowingCleanupSubsystem final : public EngineSubsystem
{
public:
    const char* GetName() const override { return "ThrowingCleanupSubsystem"; }
    std::vector<SubsystemDependency> GetTypedDependencies() const override
    {
        return MakeDependencies<CleanupObserverSubsystem>();
    }
    void Initialize() override { ++initializations; }
    void Deinitialize() override
    {
        ++cleanups;
        if (failCleanup)
        {
            throw std::runtime_error("Injected cleanup failure");
        }
    }

    bool failCleanup = true;
    int initializations = 0;
    int cleanups = 0;
};

class FailingDependentSubsystem final : public EngineSubsystem
{
public:
    const char* GetName() const override { return "FailingDependentSubsystem"; }
    std::vector<SubsystemDependency> GetTypedDependencies() const override
    {
        return MakeDependencies<ThrowingCleanupSubsystem>();
    }
    void Initialize() override
    {
        if (failInitialization)
        {
            throw std::runtime_error("Injected dependent failure");
        }
    }
    bool failInitialization = true;
};

TEST(EngineEcsWorldOwnershipValidation, R07CleanupExceptionDuringStartupUnwindIsNotClean)
{
    auto& jobs = JobSystem::Get();
    ASSERT_FALSE(jobs.IsInitialized());
    JobSystemCleanup cleanup;
    Engine engine(EngineRuntimeDependencies{});
    EngineConfig config;
    config.jobWorkerCount = 1;
    engine.SetConfig(config);
    auto* dependent = engine.AddSubsystem<FailingDependentSubsystem>();
    ASSERT_NE(dependent, nullptr);
    auto* prerequisite = engine.AddSubsystem<ThrowingCleanupSubsystem>();
    ASSERT_NE(prerequisite, nullptr);
    auto* observer = engine.AddSubsystem<CleanupObserverSubsystem>();
    ASSERT_NE(observer, nullptr);

    EXPECT_FALSE(engine.Initialize());
    EXPECT_EQ(prerequisite->initializations, 1);
    EXPECT_EQ(prerequisite->cleanups, 1);
    EXPECT_EQ(observer->cleanups, 1);
    EXPECT_FALSE(jobs.IsInitialized());
    const auto& diagnostics = engine.GetLastShutdownDiagnostics();
    EXPECT_TRUE(diagnostics.available);
    EXPECT_FALSE(diagnostics.initializationSucceeded);
    EXPECT_FALSE(diagnostics.clean);
    engine.Shutdown();
    EXPECT_EQ(prerequisite->cleanups, 1);
    EXPECT_FALSE(engine.GetLastShutdownDiagnostics().clean);

    dependent->failInitialization = false;
    prerequisite->failCleanup = false;
    ASSERT_TRUE(engine.Initialize());
    engine.Shutdown();
    EXPECT_TRUE(engine.GetLastShutdownDiagnostics().clean);
    EXPECT_EQ(prerequisite->cleanups, 2);
    EXPECT_EQ(observer->cleanups, 2);
    EXPECT_FALSE(jobs.IsInitialized());
}

TEST(EngineEcsWorldOwnershipValidation, R07CleanupFailureDuringShutdownStillStopsPrerequisites)
{
    Engine engine(EngineRuntimeDependencies{});
    EngineConfig config;
    config.enableJobSystem = false;
    engine.SetConfig(config);
    auto* throwing = engine.AddSubsystem<ThrowingCleanupSubsystem>();
    auto* observer = engine.AddSubsystem<CleanupObserverSubsystem>();
    ASSERT_NE(throwing, nullptr);
    ASSERT_NE(observer, nullptr);
    ASSERT_TRUE(engine.Initialize());
    engine.Shutdown();
    EXPECT_FALSE(engine.IsInitialized());
    EXPECT_FALSE(engine.GetLastShutdownDiagnostics().clean);
    EXPECT_EQ(throwing->cleanups, 1);
    EXPECT_EQ(observer->cleanups, 1);
}

TEST(EngineEcsWorldOwnershipValidation, R07CleanupFailurePersistsAcrossIndividualAndBulkStops)
{
    SubsystemCollection<EngineSubsystem> collection;
    auto* throwing = collection.AddSubsystem<ThrowingCleanupSubsystem>();
    auto* observer = collection.AddSubsystem<CleanupObserverSubsystem>();
    ASSERT_NE(throwing, nullptr);
    ASSERT_NE(observer, nullptr);
    ASSERT_TRUE(collection.InitializeAll());
    EXPECT_FALSE(collection.DeinitializeSubsystem<ThrowingCleanupSubsystem>());
    EXPECT_TRUE(collection.HasDeinitializationFailure());
    EXPECT_TRUE(collection.DeinitializeSubsystem<ThrowingCleanupSubsystem>());
    ASSERT_TRUE(collection.InitializeAll()); // Observer is still active, so this is a no-op.
    EXPECT_TRUE(collection.HasDeinitializationFailure());
    collection.DeinitializeAll();
    EXPECT_TRUE(collection.HasDeinitializationFailure());
    EXPECT_EQ(throwing->cleanups, 1);
    EXPECT_EQ(observer->cleanups, 1);

    throwing->failCleanup = false;
    ASSERT_TRUE(collection.InitializeAll());
    EXPECT_FALSE(collection.HasDeinitializationFailure());
    collection.DeinitializeAll();
    EXPECT_FALSE(collection.HasDeinitializationFailure());
    EXPECT_EQ(throwing->cleanups, 2);
    EXPECT_EQ(observer->cleanups, 2);
}

TEST(EngineEcsWorldOwnershipValidation, R07FailedInitializationPreservesHostJobSystem)
{
    auto& jobs = JobSystem::Get();
    ASSERT_FALSE(jobs.IsInitialized());
    JobSystemCleanup cleanup;
    jobs.Initialize(1);
    ASSERT_EQ(jobs.GetWorkerCount(), 1u);
    {
        Engine engine(EngineRuntimeDependencies{});
        EngineConfig config;
        config.jobWorkerCount = 2;
        engine.SetConfig(config);
        ASSERT_NE(engine.AddSubsystem<Resource::ResourceSubsystem>(), nullptr);

        EXPECT_FALSE(engine.Initialize());
        EXPECT_FALSE(engine.IsInitialized());
        EXPECT_EQ(jobs.GetWorkerCount(), 1u);
        EXPECT_TRUE(engine.GetLastShutdownDiagnostics().clean);
        EXPECT_FALSE(engine.GetLastShutdownDiagnostics().jobSystemStopped);
        engine.Shutdown();
    }
    EXPECT_EQ(jobs.GetWorkerCount(), 1u);
}

TEST(EngineEcsWorldOwnershipValidation, R07SuccessfulShutdownPreservesHostJobSystem)
{
    auto& jobs = JobSystem::Get();
    ASSERT_FALSE(jobs.IsInitialized());
    JobSystemCleanup cleanup;
    jobs.Initialize(1);
    ASSERT_EQ(jobs.GetWorkerCount(), 1u);
    {
        Engine engine(EngineRuntimeDependencies{});
        EngineConfig config;
        config.jobWorkerCount = 2;
        engine.SetConfig(config);
        ASSERT_TRUE(engine.Initialize());
        EXPECT_EQ(jobs.GetWorkerCount(), 1u);
        engine.Shutdown();
        EXPECT_EQ(jobs.GetWorkerCount(), 1u);
        EXPECT_TRUE(engine.GetLastShutdownDiagnostics().clean);
        EXPECT_FALSE(engine.GetLastShutdownDiagnostics().jobSystemStopped);
        engine.Shutdown();
    }
    EXPECT_EQ(jobs.GetWorkerCount(), 1u);
}

class ThrowingDependencySubsystem final : public EngineSubsystem
{
public:
    const char* GetName() const override { return "ThrowingDependencySubsystem"; }

    std::vector<SubsystemDependency> GetTypedDependencies() const override
    {
        if (failDiscovery)
        {
            EXPECT_EQ(JobSystem::Get().GetWorkerCount(), 1u);
            throw std::runtime_error("Injected subsystem dependency failure");
        }
        return {};
    }

    bool failDiscovery = true;
};

TEST(EngineEcsWorldOwnershipValidation, R07StartupExceptionReleasesOwnedPoolAndAllowsRetry)
{
    auto& jobs = JobSystem::Get();
    ASSERT_FALSE(jobs.IsInitialized());
    JobSystemCleanup cleanup;
    Engine engine(EngineRuntimeDependencies{});
    EngineConfig config;
    config.jobWorkerCount = 1;
    engine.SetConfig(config);
    auto* subsystem = engine.AddSubsystem<ThrowingDependencySubsystem>();
    ASSERT_NE(subsystem, nullptr);
    EXPECT_NO_THROW({ EXPECT_FALSE(engine.Initialize()); });
    EXPECT_FALSE(jobs.IsInitialized());
    EXPECT_TRUE(engine.GetLastShutdownDiagnostics().clean);
    EXPECT_TRUE(engine.GetLastShutdownDiagnostics().jobSystemStopped);

    subsystem->failDiscovery = false;
    ASSERT_TRUE(engine.Initialize());
    EXPECT_EQ(jobs.GetWorkerCount(), 1u);
    engine.Shutdown();
    EXPECT_FALSE(jobs.IsInitialized());
    EXPECT_TRUE(engine.GetLastShutdownDiagnostics().clean);
}

TEST(EngineEcsWorldOwnershipValidation, R07InvalidRenderSettingsLeaveNoWorkers)
{
    auto& jobs = JobSystem::Get();
    ASSERT_FALSE(jobs.IsInitialized());
    JobSystemCleanup cleanup;
    {
        EngineRuntimeDependencies dependencies;
        dependencies.resourceManager.emplace();
        dependencies.shaderPrograms = [] {
            ADD_FAILURE() << "Invalid settings must be rejected before creating a shader provider";
            return std::unique_ptr<IShaderProgramProvider>{};
        };
        Engine engine(std::move(dependencies));
        EngineConfig config;
        config.jobWorkerCount = 1;
        config.resourceManager.asyncThreadCount = 0;
        config.initialRenderFrameSettings.renderScale = 0.0f;
        engine.SetConfig(config);
        auto* window = engine.AddSubsystem<WindowSubsystem>();
        ASSERT_NE(window, nullptr);
        WindowConfig background;
        background.focusOnShow = false;
        window->SetConfig(background);
        ASSERT_NE(engine.AddSubsystem<Resource::ResourceSubsystem>(), nullptr);
        ASSERT_NE(engine.AddSubsystem<RenderSubsystem>(), nullptr);

        EXPECT_NO_THROW({ EXPECT_FALSE(engine.Initialize()); });
        EXPECT_FALSE(engine.IsInitialized());
        EXPECT_FALSE(jobs.IsInitialized());
        const auto& diagnostics = engine.GetLastShutdownDiagnostics();
        EXPECT_TRUE(diagnostics.available);
        EXPECT_TRUE(diagnostics.initializationAttempted);
        EXPECT_FALSE(diagnostics.initializationSucceeded);
        EXPECT_TRUE(diagnostics.clean);
        engine.Shutdown();
        EXPECT_FALSE(jobs.IsInitialized());
    }
    EXPECT_FALSE(jobs.IsInitialized());
}

class FailingResourceDependentSubsystem final : public EngineSubsystem
{
public:
    const char* GetName() const override { return "FailingResourceDependentSubsystem"; }
    std::vector<SubsystemDependency> GetTypedDependencies() const override
    {
        return MakeDependencies<Resource::ResourceSubsystem>();
    }
    void Initialize() override
    {
        ++attempts;
        throw std::runtime_error("Injected failure after Resource initialization");
    }
    int attempts = 0;
};

TEST(EngineEcsWorldOwnershipValidation, R07ResourceRollbackObservesOnlyTheCurrentAttempt)
{
    EngineRuntimeDependencies dependencies;
    dependencies.resourceManager.emplace();
    Engine engine(std::move(dependencies));
    EngineConfig config;
    config.enableJobSystem = false;
    config.resourceManager.asyncThreadCount = 0;
    engine.SetConfig(config);
    auto* dependent = engine.AddSubsystem<FailingResourceDependentSubsystem>();
    auto* resources = engine.AddSubsystem<Resource::ResourceSubsystem>();
    ASSERT_NE(dependent, nullptr);
    ASSERT_NE(resources, nullptr);

    ASSERT_FALSE(engine.Initialize());
    ASSERT_EQ(dependent->attempts, 1);
    const auto& resourceShutdown = resources->GetLastShutdownDiagnostics();
    ASSERT_TRUE(resourceShutdown.available);
    ASSERT_TRUE(resourceShutdown.clean);
    const auto first = engine.GetLastShutdownDiagnostics();
    EXPECT_TRUE(first.resourceSubsystemObserved);
    EXPECT_EQ(first.resourceSubsystemClean, resourceShutdown.clean);
    EXPECT_TRUE(first.clean);

    // The dependency bundle was consumed. Resource still exposes the old
    // receipt but did not start or stop during this second attempt.
    ASSERT_FALSE(engine.Initialize());
    EXPECT_EQ(dependent->attempts, 1);
    EXPECT_TRUE(resources->GetLastShutdownDiagnostics().available);
    EXPECT_FALSE(engine.GetLastShutdownDiagnostics().resourceSubsystemObserved);
}

TEST(EngineEcsWorldOwnershipValidation, R07ConsumedResourceDependenciesRequireFreshEngine)
{
    auto& jobs = JobSystem::Get();
    ASSERT_FALSE(jobs.IsInitialized());
    JobSystemCleanup cleanup;
    EngineRuntimeDependencies dependencies;
    dependencies.resourceManager.emplace();
    Engine engine(std::move(dependencies));
    EngineConfig config;
    config.jobWorkerCount = 1;
    engine.SetConfig(config);
    ASSERT_NE(engine.AddSubsystem<Resource::ResourceSubsystem>(), nullptr);
    auto* subsystem = engine.AddSubsystem<ThrowingDependencySubsystem>();
    ASSERT_NE(subsystem, nullptr);
    EXPECT_FALSE(engine.Initialize());
    EXPECT_FALSE(jobs.IsInitialized());
    subsystem->failDiscovery = false;
    EXPECT_FALSE(engine.Initialize());
    EXPECT_FALSE(jobs.IsInitialized());
    EXPECT_TRUE(engine.GetLastShutdownDiagnostics().clean);
}

TEST(EngineEcsWorldOwnershipValidation, EveryRuntimeFeatureParticipatesInWorldReuse)
{
    const WorldFeatureConfig defaults{};
    EXPECT_EQ(defaults, (WorldFeatureConfig{true, true, true, true, true}));
    for (auto feature : {&WorldFeatureConfig::physics, &WorldFeatureConfig::animation,
                         &WorldFeatureConfig::particles, &WorldFeatureConfig::water,
                         &WorldFeatureConfig::terrain})
    {
        WorldFeatureConfig custom = defaults;
        custom.*feature = false;
        EXPECT_NE(custom, defaults);
    }
}

TEST(EngineEcsWorldOwnershipValidation,
     RejectsAResourceSubsystemWithoutRuntimeDependencies)
{
    Engine engine(EngineRuntimeDependencies{});
    EngineConfig config;
    config.enableJobSystem = false;
    engine.SetConfig(config);
    ASSERT_NE(engine.AddSubsystem<Resource::ResourceSubsystem>(), nullptr);

    EXPECT_FALSE(engine.Initialize());
    EXPECT_FALSE(engine.IsInitialized());
}

TEST(EngineEcsWorldOwnershipValidation,
     RefusesToPublishAWorldWithoutTheSingleGlobalEcsRenderComposition)
{
    Engine engine(EngineRuntimeDependencies{});
    EngineConfig config;
    config.enableJobSystem = false;
    engine.SetConfig(config);
    ASSERT_TRUE(engine.Initialize());

    WorldConfig worldConfig;
    worldConfig.name = "NoGlobalRenderOwner";
    EXPECT_EQ(engine.CreateWorld(worldConfig), nullptr);
    EXPECT_EQ(engine.GetWorld(worldConfig.name), nullptr);
    EXPECT_EQ(engine.GetWorldEcsRuntimeServices(nullptr), nullptr);

    worldConfig.features = {false, false, false, false, false};
    EXPECT_EQ(engine.CreateWorld(worldConfig), nullptr);
    EXPECT_EQ(engine.GetWorld(worldConfig.name), nullptr);

    const uint64 frameBeforeSimulationTick = engine.GetFrameNumber();
    engine.TickWithoutRender(0.0f);
    // TickWithoutRender is simulation-oriented but remains an Engine-owned
    // ECS publication/proof path whenever a global render owner is present.
    // This no-render fixture still verifies that it advances the normal owner
    // frame path instead of providing a legacy direct-render escape hatch.
    EXPECT_EQ(engine.GetFrameNumber(), frameBeforeSimulationTick + 1u);
    engine.Shutdown();
    EXPECT_TRUE(engine.GetLastShutdownDiagnostics().clean);
}
} // namespace
