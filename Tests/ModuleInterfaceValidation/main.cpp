#include "Common/MarkerModule.h"
#include "ECS/WorldEcsRuntimeComposition.h"
#include "Engine/Engine.h"
#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
#include "Modules/ModuleHost.h"

#include "Core/Log.h"

#include <gtest/gtest.h>

#include <string>
#include <utility>
#include <vector>

namespace RVX
{
namespace
{
    using Test::IMarkerCounter;
    using Test::Marker;
    using Test::MarkerBox;
    using Test::MarkerModule;

    class LogEnvironment final : public ::testing::Environment
    {
    public:
        void SetUp() override { Log::Initialize(); }
        void TearDown() override { Log::Shutdown(); }
    };
    [[maybe_unused]] ::testing::Environment* const g_logEnvironment =
        ::testing::AddGlobalTestEnvironment(new LogEnvironment());

    /** Writes down when it starts and stops. */
    class RecordingModule final : public IModule
    {
    public:
        RecordingModule(ModuleInfo info, std::vector<std::string>& events, bool starts = true)
            : m_info(std::move(info)), m_events(events), m_starts(starts)
        {
        }
        ModuleInfo GetInfo() const override { return m_info; }
        void Register(ModuleRegistry&) override {}
        bool Start(const ModuleServices&) override
        {
            m_events.push_back("start " + m_info.name);
            return m_starts;
        }
        void Stop() override { m_events.push_back("stop " + m_info.name); }

    private:
        ModuleInfo m_info;
        std::vector<std::string>& m_events;
        bool m_starts = true;
    };

    class NoTransport final : public IEcsRenderFrameTransport
    {
    public:
        EcsRenderFrameTransportReceipt TryPublish(EcsRenderFrameTransportCandidate) noexcept override { return {}; }
    };

    /** One World without a renderer, built the way the engine does it. */
    class TestWorld
    {
    public:
        explicit TestWorld(const ModuleHost& modules)
            : composition(scene, m_pipeline, nullptr, {.enableAnimation = false, .modules = &modules})
        {
        }
        ~TestWorld()
        {
            for (int i = 0; i < 8 && composition.IsInitialized(); ++i)
            {
                static_cast<void>(composition.PrepareForShutdown(OneStep()));
            }
        }

        [[nodiscard]] bool Tick() { return composition.Tick(OneStep()).succeeded; }
        [[nodiscard]] static WorldEcsRuntimeCompositionTickRequest OneStep()
        {
            WorldEcsRuntimeCompositionTickRequest request;
            request.sceneTick.fixedStepCount = 1;
            return request;
        }

        SceneECS::SceneEcsRuntime scene;

    private:
        NoTransport m_transport;
        EcsRenderFramePipeline m_pipeline{m_transport};

    public:
        WorldEcsRuntimeComposition composition;
    };

    /** A host with one marker module. */
    struct MarkerHost
    {
        MarkerHost()
        {
            auto created = std::make_unique<MarkerModule>();
            marker = created.get();
            std::string error;
            EXPECT_TRUE(host.Add(std::move(created)));
            EXPECT_TRUE(host.Register(error)) << error;
            EXPECT_TRUE(host.Start(error)) << error;
        }
        ModuleHost host;
        MarkerModule* marker = nullptr;
    };
} // namespace

TEST(ModuleInterfaceValidation, ModulesStartAfterTheOnesTheyNeedAndStopInReverse)
{
    std::vector<std::string> events;
    ModuleHost host;
    ASSERT_TRUE(host.Add(std::make_unique<RecordingModule>(ModuleInfo{"C", {"B"}, {"NotThere"}}, events)));
    ASSERT_TRUE(host.Add(std::make_unique<RecordingModule>(ModuleInfo{"A", {}, {"D"}}, events)));
    ASSERT_TRUE(host.Add(std::make_unique<RecordingModule>(ModuleInfo{"B", {"A"}, {}}, events)));
    ASSERT_TRUE(host.Add(std::make_unique<RecordingModule>(ModuleInfo{"D", {}, {}}, events)));

    std::string error;
    ASSERT_TRUE(host.Register(error)) << error;
    EXPECT_FALSE(host.Add(std::make_unique<RecordingModule>(ModuleInfo{"Late", {}, {}}, events)));
    ASSERT_TRUE(host.Start(error)) << error;
    host.Stop();
    host.Stop();
    EXPECT_EQ(
        events,
        (std::vector<std::string>{"start D", "start A", "start B", "start C", "stop C", "stop B", "stop A", "stop D"}));
}

TEST(ModuleInterfaceValidation, WrongDependenciesAreNamed)
{
    std::vector<std::string> events;
    const auto registerModules = [&events](std::vector<ModuleInfo> infos)
    {
        ModuleHost host;
        for (ModuleInfo& info : infos)
        {
            EXPECT_TRUE(host.Add(std::make_unique<RecordingModule>(std::move(info), events)));
        }
        std::string error;
        EXPECT_FALSE(host.Register(error));
        return error;
    };
    EXPECT_EQ(registerModules({{"A", {"Missing"}, {}}}), "Module 'A' needs the module 'Missing', which was not added");
    EXPECT_EQ(registerModules({{"A", {}, {}}, {"A", {}, {}}}), "Module 'A' was added twice");
    EXPECT_EQ(registerModules({{"Free", {}, {}}, {"A", {"B"}, {}}, {"B", {}, {"A"}}}),
              "These modules need each other: A B");
    EXPECT_TRUE(events.empty());
}

TEST(ModuleInterfaceValidation, AFailedStartStopsTheModulesThatRun)
{
    std::vector<std::string> events;
    ModuleHost host;
    ASSERT_TRUE(host.Add(std::make_unique<RecordingModule>(ModuleInfo{"A", {}, {}}, events)));
    ASSERT_TRUE(host.Add(std::make_unique<RecordingModule>(ModuleInfo{"B", {}, {}}, events, false)));
    std::string error;
    ASSERT_TRUE(host.Register(error));
    EXPECT_FALSE(host.Start(error));
    EXPECT_EQ(error, "Module 'B' did not start");
    EXPECT_EQ(events, (std::vector<std::string>{"start A", "start B", "stop A"}));
}

TEST(ModuleInterfaceValidation, OnlyOneModuleOffersAService)
{
    class Copy final : public IModule, public IMarkerCounter
    {
    public:
        ModuleInfo GetInfo() const override { return {.name = "Copy"}; }
        void Register(ModuleRegistry& registry) override { registry.Provide<IMarkerCounter>(*this); }
        uint32 GetMarkerCount() const override { return 0; }
    };
    ModuleHost host;
    ASSERT_TRUE(host.Add(std::make_unique<MarkerModule>()));
    ASSERT_TRUE(host.Add(std::make_unique<Copy>()));
    std::string error;
    EXPECT_FALSE(host.Register(error));
    EXPECT_NE(error.find("'Copy'"), std::string::npos) << error;
}

TEST(ModuleInterfaceValidation, AFragmentWithoutItsModuleIsRejectedAtOnce)
{
    const ModuleHost empty;
    TestWorld world(empty);
    ASSERT_TRUE(world.composition.Initialize());

    const ECS::EntityHandle entity = world.scene.CreateEntity();
    EXPECT_FALSE(world.scene.AddFragment<Marker>(entity));
    auto spawn = world.scene.BeginSpawnTransaction();
    EXPECT_FALSE(spawn.Add<Marker>(spawn.Create()));
    EXPECT_TRUE(world.Tick());
}

TEST(ModuleInterfaceValidation, ObjectsFollowTheirEntities)
{
    MarkerHost modules;
    TestWorld world(modules.host);
    ASSERT_TRUE(world.composition.Initialize()) << world.composition.GetDiagnostics().lastDiagnostic;
    const ECS::EntityHandle first = world.scene.CreateEntity();
    const ECS::EntityHandle second = world.scene.CreateEntity();
    ASSERT_TRUE(world.scene.AddFragment<Marker>(first));
    ASSERT_TRUE(world.scene.AddFragment<Marker>(second));

    const IMarkerCounter* counter = modules.host.GetServices().Find<IMarkerCounter>();
    ASSERT_NE(counter, nullptr);
    ASSERT_TRUE(world.Tick());
    EXPECT_EQ(counter->GetMarkerCount(), 2u);
    EXPECT_EQ(modules.marker->fixedStepCount, 1u);

    ASSERT_TRUE(world.scene.RemoveFragment<Marker>(first));
    ASSERT_TRUE(world.Tick());
    EXPECT_EQ(counter->GetMarkerCount(), 1u);
}

TEST(ModuleInterfaceValidation, FramesShareAChannelUntilAValueChanges)
{
    MarkerHost modules;
    TestWorld world(modules.host);
    ASSERT_TRUE(world.composition.Initialize());
    const ECS::EntityHandle red = world.scene.CreateEntity();
    const ECS::EntityHandle blue = world.scene.CreateEntity();
    ASSERT_TRUE(world.scene.AddFragment<Marker>(red, {.color = Vec4(1.0f, 0.0f, 0.0f, 1.0f)}));
    ASSERT_TRUE(world.scene.AddFragment<Marker>(blue, {.color = Vec4(0.0f, 0.0f, 1.0f, 1.0f)}));
    const auto getFrame = [&world]
    {
        EXPECT_TRUE(world.Tick());
        return world.scene.GetLatestFrozenSnapshot()->channels;
    };

    const RenderChannelSet first = getFrame();
    const auto items = first.Get<MarkerBox>();
    ASSERT_EQ(items.size(), 2u);
    EXPECT_EQ(items[0].source.entitySlot, red.GetIndex());
    EXPECT_EQ(items[0].value.color.x, 1.0f);
    EXPECT_EQ(items[1].value.color.z, 1.0f);
    EXPECT_TRUE(first.Get<int>().empty());

    const RenderChannelSet unchanged = getFrame();
    EXPECT_EQ(unchanged.Get<MarkerBox>().data(), items.data());

    ASSERT_TRUE(world.scene.SetFragment(blue, Marker{.color = Vec4(0.0f, 1.0f, 0.0f, 1.0f)}));
    const RenderChannelSet changed = getFrame();
    ASSERT_EQ(changed.Get<MarkerBox>().size(), 2u);
    EXPECT_EQ(changed.Get<MarkerBox>()[0].revision, items[0].revision);
    EXPECT_GT(changed.Get<MarkerBox>()[1].revision, items[1].revision);
    EXPECT_EQ(changed.Get<MarkerBox>()[1].value.color.y, 1.0f);
    EXPECT_EQ(items[1].value.color.z, 1.0f) << "an older frame must keep its values";

    ASSERT_TRUE(world.scene.RemoveFragment<Marker>(red));
    const RenderChannelSet fewer = getFrame();
    ASSERT_EQ(fewer.Get<MarkerBox>().size(), 1u);
    EXPECT_EQ(fewer.Get<MarkerBox>()[0].source.entitySlot, blue.GetIndex());

    ASSERT_EQ(world.scene.RequestDestroy(blue, SceneECS::ToCleanupDomainMask(SceneECS::CleanupDomain::None)),
              SceneECS::DestroyRequestResult::Accepted);
    EXPECT_TRUE(getFrame().Get<MarkerBox>().empty());
}

TEST(ModuleInterfaceValidation, AnEntityStaysUntilItsModuleHasReleasedIt)
{
    MarkerHost modules;
    TestWorld world(modules.host);
    ASSERT_TRUE(world.composition.Initialize());
    const ECS::EntityHandle entity = world.scene.CreateEntity();
    ASSERT_TRUE(world.scene.AddFragment<Marker>(entity));
    ASSERT_TRUE(world.Tick());

    modules.marker->canFree = false;
    // There is no renderer here that could confirm anything, so only ask the owners of the fragments.
    ASSERT_EQ(world.scene.RequestDestroy(entity, SceneECS::ToCleanupDomainMask(SceneECS::CleanupDomain::None)),
              SceneECS::DestroyRequestResult::Accepted);
    for (int i = 0; i < 3; ++i)
    {
        ASSERT_TRUE(world.Tick());
        EXPECT_TRUE(world.scene.GetRegistry().IsAlive(entity));
        EXPECT_EQ(world.scene.GetAwaitedFragmentOwners(), "Marker");
    }

    modules.marker->canFree = true;
    ASSERT_TRUE(world.Tick());
    ASSERT_TRUE(world.Tick());
    EXPECT_FALSE(world.scene.GetRegistry().IsAlive(entity));
    EXPECT_EQ(modules.marker->GetMarkerCount(), 0u);
}

TEST(ModuleInterfaceValidation, AWorldWaitsForItsModulesAndSaysForWhich)
{
    MarkerHost modules;
    TestWorld world(modules.host);
    ASSERT_TRUE(world.composition.Initialize());
    ASSERT_TRUE(world.scene.AddFragment<Marker>(world.scene.CreateEntity()));
    ASSERT_TRUE(world.Tick());

    modules.marker->canFree = false;
    for (int i = 0; i < 4; ++i)
    {
        EXPECT_FALSE(world.composition.PrepareForShutdown(TestWorld::OneStep()));
    }
    EXPECT_EQ(world.composition.GetDiagnostics().lastDiagnostic,
              "Entities wait until these modules release them: Marker");

    modules.marker->canFree = true;
    bool complete = false;
    for (int i = 0; i < 4 && !complete; ++i)
    {
        complete = world.composition.PrepareForShutdown(TestWorld::OneStep());
    }
    EXPECT_TRUE(complete) << world.composition.GetDiagnostics().lastDiagnostic;
    EXPECT_EQ(modules.marker->GetMarkerCount(), 0u);
}

TEST(ModuleInterfaceValidation, TwoWorldsDoNotShareObjects)
{
    MarkerHost modules;
    TestWorld stays(modules.host);
    ASSERT_TRUE(stays.composition.Initialize());
    ASSERT_TRUE(stays.scene.AddFragment<Marker>(stays.scene.CreateEntity()));
    ASSERT_TRUE(stays.Tick());
    {
        TestWorld goes(modules.host);
        ASSERT_TRUE(goes.composition.Initialize());
        ASSERT_TRUE(goes.scene.AddFragment<Marker>(goes.scene.CreateEntity()));
        ASSERT_TRUE(goes.Tick());
        EXPECT_EQ(modules.marker->GetMarkerCount(), 2u);
    }
    EXPECT_EQ(modules.marker->GetMarkerCount(), 1u);
    EXPECT_TRUE(stays.Tick());
}

TEST(ModuleInterfaceValidation, AProcessorCannotNameTheProcessorOfAnotherModule)
{
    class Curious final : public IModule
    {
    public:
        class WorldPart final : public IWorldModule
        {
        public:
            void RegisterProcessors(ProcessorRegistrar& processors) override
            {
                processors.Add({.name = "Peek",
                                .phase = ECS::ProcessorPhase::Feature,
                                .after = {"Marker.Synchronize"},
                                .run = [](ECS::Registry&) {}});
            }
            void Release(std::span<const ECS::EntityHandle>, ReleaseReceipt&) override {}
        };
        ModuleInfo GetInfo() const override { return {.name = "Curious"}; }
        void Register(ModuleRegistry&) override {}
        std::unique_ptr<IWorldModule> CreateWorldModule(const WorldModuleContext&) override
        {
            return std::make_unique<WorldPart>();
        }
    };
    ModuleHost host;
    ASSERT_TRUE(host.Add(std::make_unique<MarkerModule>()));
    ASSERT_TRUE(host.Add(std::make_unique<Curious>()));
    std::string error;
    ASSERT_TRUE(host.Register(error));
    TestWorld world(host);
    EXPECT_FALSE(world.composition.Initialize());
    EXPECT_NE(world.composition.GetDiagnostics().lastDiagnostic.find("Curious.Marker.Synchronize"), std::string::npos)
        << world.composition.GetDiagnostics().lastDiagnostic;
}

TEST(ModuleInterfaceValidation, TheEngineChecksAndRunsItsModules)
{
    std::vector<std::string> events;
    {
        Engine engine(CreateDevelopmentEngineRuntimeDependencies());
        engine.AddModule(std::make_unique<RecordingModule>(ModuleInfo{"A", {"Missing"}, {}}, events));
        EXPECT_FALSE(engine.Initialize());
    }
    EXPECT_TRUE(events.empty());

    Engine engine(CreateDevelopmentEngineRuntimeDependencies());
    engine.AddModule(std::make_unique<RecordingModule>(ModuleInfo{"A", {"Marker"}, {}}, events));
    engine.AddModule(std::make_unique<MarkerModule>());
    ASSERT_TRUE(engine.Initialize());
    EXPECT_NE(engine.GetModuleServices().Find<IMarkerCounter>(), nullptr);
    EXPECT_EQ(events, std::vector<std::string>{"start A"});
    engine.Shutdown();
    EXPECT_FALSE(engine.IsInitialized());
    EXPECT_EQ(events, (std::vector<std::string>{"start A", "stop A"}));
}
} // namespace RVX
