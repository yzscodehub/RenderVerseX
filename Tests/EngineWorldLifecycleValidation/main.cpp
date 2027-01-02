#include "Common/GpuTestUtils.h"
#include "Common/MarkerModule.h"
#include "Core/Job/JobSystem.h"
#include "Engine/Engine.h"
#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
#include "MarkerRenderFeature.h"
#include "Render/RenderSubsystem.h"
#include "Resource/ResourceSubsystem.h"
#include "Runtime/Window/WindowSubsystem.h"
#include "World/World.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <thread>

namespace RVX
{
namespace
{
using namespace std::chrono_literals;

#if defined(RVX_NATIVE_BACKEND_DX12)
constexpr auto RVX_REQUIRED_BACKEND = RHIBackendType::DX12;
#elif defined(RVX_NATIVE_BACKEND_VULKAN)
constexpr auto RVX_REQUIRED_BACKEND = RHIBackendType::Vulkan;
#else
#error EngineWorldLifecycleValidation requires a native backend
#endif

class EngineWorldLifecycleValidation : public ::testing::Test
{
protected:
    using Clock = std::chrono::steady_clock;
    // One budget for setup and every wait in this CTest case. Leave room for
    // both cleanup loops, a final blocking stop in each, and process overhead
    // before the native lane's 180 s timeout.
    static constexpr auto RVX_STOP_BUDGET = 20s;
    const Clock::time_point m_deadline = Clock::now() + 170s;

    // Declared before the Engine so its checks run after Engine destruction.
    struct ScopeExitCheck
    {
        bool armed = false;

        ~ScopeExitCheck()
        {
            if (armed)
            {
                EXPECT_EQ(Engine::Get(), nullptr);
                EXPECT_FALSE(JobSystem::Get().IsInitialized());
            }
        }
    } m_scopeExit;

    Engine m_engine{CreateDevelopmentEngineRuntimeDependencies()};
    RenderSubsystem* m_render = nullptr;

    void SetUp() override
    {
        EngineConfig config;
        // A step that is exactly representable, so that no rounding hides an error.
        config.fixedStepSeconds = 1.0f / 64.0f;
        config.windowWidth = 160;
        config.windowHeight = 96;
        config.jobWorkerCount = 1;
        config.renderRuntime.backendType = RVX_REQUIRED_BACKEND;
        config.renderRuntime.shutdownWatchdog = RVX_STOP_BUDGET;
        config.renderRuntime.swapChain.vsync = false;
        config.renderRuntime.enableValidation = false;
        config.renderRuntime.enableGPUValidation = false;
        config.renderRuntime.allowSoftwareAdapter = RVX::Test::NativeAllowsSoftwareAdapter();
        config.initialRenderFrameSettings.pipelineRequest.quality = RenderQualityTier::Low;
        config.initialRenderFrameSettings.gpuCulling.mode = RenderGPUDrivenMode::ForceDisabled;
        config.initialRenderFrameSettings.shadows.enabled = false;
        config.initialRenderFrameSettings.rayTracing.enabled = false;
        m_engine.SetConfig(config);
        AddModules();

        auto* window = m_engine.AddSubsystem<WindowSubsystem>();
        ASSERT_NE(window, nullptr);
        WindowConfig surface;
        surface.title = "RenderVerseX World lifecycle validation";
        surface.width = config.windowWidth;
        surface.height = config.windowHeight;
        surface.resizable = false;
        surface.focusOnShow = false;
        window->SetConfig(surface);
        ASSERT_NE(m_engine.AddSubsystem<Resource::ResourceSubsystem>(), nullptr);
        m_render = m_engine.AddSubsystem<RenderSubsystem>();
        ASSERT_NE(m_render, nullptr);
        ASSERT_TRUE(m_engine.Initialize());
    }

    virtual void AddModules() {}

    template<typename Predicate>
    bool TickUntil(Predicate done)
    {
        return TickUntil(done, [this] { m_engine.Tick(1.0f / 60.0f); });
    }

    template<typename Predicate, typename Advance>
    bool TickUntil(Predicate done, Advance advance)
    {
        const auto deadline = std::min(Clock::now() + 20s, m_deadline - 4 * RVX_STOP_BUDGET);
        while (Clock::now() < deadline)
        {
            advance();
            if (done())
            {
                return true;
            }
            std::this_thread::sleep_for(2ms);
        }
        return false;
    }

    void TearDown() override
    {
        if (!m_scopeExit.armed)
        {
            DrainEngine();
        }
    }

    void DrainEngine()
    {
        if (!m_engine.IsInitialized())
        {
            return;
        }
        const auto deadline = std::min(Clock::now() + RVX_STOP_BUDGET,
                                       m_deadline - 3 * RVX_STOP_BUDGET);
        while (Clock::now() < deadline)
        {
            m_engine.Shutdown();
            if (!m_engine.IsInitialized())
            {
                EXPECT_TRUE(m_engine.GetLastShutdownDiagnostics().clean);
                return;
            }
            std::this_thread::sleep_for(2ms);
        }
        FAIL() << "Engine did not drain all remaining Worlds during fixture cleanup";
    }

    void CreateAndPresent(const char* name)
    {
        World* world = m_engine.CreateWorld(name);
        ASSERT_NE(world, nullptr) << name;
        m_engine.SetActiveWorld(world);
        ASSERT_EQ(m_engine.GetActiveWorld(), world);
        ASSERT_TRUE(world->GetCameraService().CreateMainCamera().IsValid());
        const auto previous = m_engine.GetRenderRuntimeDiagnostics().requiredSceneFrameSequence;
        ASSERT_TRUE(TickUntil([&] {
            return m_render->GetDiagnosticsSnapshot().lastPresentedFrameSequence > previous;
        })) << name;
        const auto diagnostics = m_render->GetDiagnosticsSnapshot();
        ASSERT_EQ(diagnostics.backend, RVX_REQUIRED_BACKEND);
        if (!RVX::Test::NativeAllowsSoftwareAdapter())
        {
            ASSERT_FALSE(RVX::Test::IsSoftwareAdapterName(diagnostics.adapterName));
        }
    }
};

class EngineModuleValidation : public EngineWorldLifecycleValidation
{
protected:
    void AddModules() override
    {
        m_engine.AddModule(std::make_unique<RVX::Test::MarkerModule>(&RVX::Test::CreateMarkerRenderFeature));
    }

    /** One finished frame. */
    RenderFrameCaptureResult TakePicture()
    {
        const EngineConfig& config = m_engine.GetConfig();
        RenderFrameCaptureRequest request;
        request.requestId = ++m_requestId;
        request.kind = RenderFrameCaptureKind::Color;
        request.width = config.windowWidth;
        request.height = config.windowHeight;
        EXPECT_TRUE(m_engine.RequestRenderFrameCapture(request));
        RenderFrameCaptureResult picture;
        EXPECT_TRUE(TickUntil(
            [&]
            {
                picture = m_render->GetDiagnosticsSnapshot().lastCapture;
                return picture.requestId == m_requestId && picture.IsComplete();
            }))
            << picture.message;
        return picture;
    }

    /** How much more red than blue a pixel is. The position goes from 0 to 1. */
    static int GetRedness(const RenderFrameCaptureResult& picture, float32 x, float32 y)
    {
        const auto column = static_cast<size_t>(x * static_cast<float32>(picture.width - 1));
        const auto row = static_cast<size_t>(y * static_cast<float32>(picture.height - 1));
        const uint8* pixel = picture.bytes.data() + row * picture.rowPitch + column * picture.bytesPerPixel;
        const bool redFirst = picture.format == RHIFormat::RGBA8_UNORM || picture.format == RHIFormat::RGBA8_UNORM_SRGB;
        return redFirst ? pixel[0] - pixel[2] : pixel[2] - pixel[0];
    }

private:
    uint64 m_requestId = 0;
};

// The renderer, the scene and the engine know nothing about markers, not even their name.
TEST_F(EngineModuleValidation, AModuleDrawsItsOwnObjects)
{
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("WithMarkers"));
    SceneECS::SceneEcsRuntime& scene = m_engine.GetActiveWorld()->GetSceneEcsRuntime();
    const RenderFrameCaptureResult empty = TakePicture();
    ASSERT_TRUE(empty.IsComplete());
    EXPECT_LT(GetRedness(empty, 0.5f, 0.5f), 40);

    SceneECS::RuntimeEntityDesc box;
    box.localTransform.translation = Vec3(0.0f, 0.0f, -4.0f);
    const ECS::EntityHandle entity = scene.CreateEntity(box);
    ASSERT_TRUE(scene.AddFragment<RVX::Test::Marker>(entity, {.color = Vec4(1.0f, 0.0f, 0.0f, 1.0f)}));
    const RenderFrameCaptureResult drawn = TakePicture();
    ASSERT_TRUE(drawn.IsComplete());
    EXPECT_GT(GetRedness(drawn, 0.5f, 0.5f), 80);
    EXPECT_LT(GetRedness(drawn, 0.05f, 0.05f), 40);

    RenderFrameSettings settings = m_engine.GetRenderFrameSettings();
    settings.pipelineRequest.recipe = RenderPipelineRecipe::DeferredQuality;
    ASSERT_TRUE(m_engine.SetRenderFrameSettings(settings));
    const RenderFrameCaptureResult deferred = TakePicture();
    ASSERT_TRUE(deferred.IsComplete());
    EXPECT_GT(GetRedness(deferred, 0.5f, 0.5f), 80);
    EXPECT_EQ(m_render->GetDiagnosticsSnapshot().frameFeatures.executionReceipt.resolvedRecipe,
              RenderPipelineRecipe::DeferredQuality);

    const auto* counter = m_engine.GetModuleServices().Find<RVX::Test::IMarkerCounter>();
    ASSERT_NE(counter, nullptr);
    EXPECT_EQ(counter->GetMarkerCount(), 1u);
    ASSERT_EQ(scene.RequestDestroy(entity), SceneECS::DestroyRequestResult::Accepted);
    ASSERT_TRUE(TickUntil([&] { return !scene.GetRegistry().IsAlive(entity); }));
    EXPECT_EQ(counter->GetMarkerCount(), 0u);
    const RenderFrameCaptureResult gone = TakePicture();
    ASSERT_TRUE(gone.IsComplete());
    EXPECT_LT(GetRedness(gone, 0.5f, 0.5f), 40);
}

// Use an exactly representable step. Zero-delta recovery distinguishes
// previously consumed simulation time from a newly requested substep.
TEST_F(EngineWorldLifecycleValidation, RepairStepRetainsOnlyUnadvancedTime)
{
    constexpr float dt = 1.0f / 64.0f;
    struct Case
    {
        const char* name;
        ECS::ProcessorPhase fault;
        uint32 requested;
        uint32 failAt;
        uint32 consumed;
    };
    constexpr Case cases[] = {
        {"Before", ECS::ProcessorPhase::BeforeFixedStep, 1, 1, 0},
        {"Second", ECS::ProcessorPhase::BeforeFixedStep, 3, 2, 1},
        {"AfterSimulation", ECS::ProcessorPhase::FixedTransformResolve, 1, 1, 1},
        {"Late", ECS::ProcessorPhase::EndFixedStep, 3, 2, 2},
    };
    for (const auto& sample : cases)
    {
        SCOPED_TRACE(sample.name);
        WorldConfig config;
        config.name = sample.name;
        config.features.animation = false;
        World* const world = m_engine.CreateWorld(config);
        ASSERT_NE(world, nullptr);
        m_engine.SetActiveWorld(world);
        ASSERT_TRUE(world->GetCameraService().CreateMainCamera().IsValid());
        auto* services = m_engine.GetWorldEcsRuntimeServices(world);
        ASSERT_NE(services, nullptr);
        auto& scene = world->GetSceneEcsRuntime();
        auto scope = scene.BeginProcessorRegistrationScope();
        ASSERT_TRUE(scope.has_value());
        ASSERT_TRUE(scene.RegisterProcessor({
            .name = "clock-fault",
            .phase = sample.fault,
            .stepMode = ECS::ProcessorStepMode::Fixed,
            .runWithContext = [failAt = sample.failAt](ECS::ProcessorExecutionContext& ctx)
            {
                if (ctx.fixedStepSequence == failAt)
                {
                    ctx.ReportFailure("controlled fixed-step failure");
                }
            },
        }));
        ASSERT_TRUE(scene.CompileProcessors());
        ASSERT_TRUE(scene.CloseProcessorRegistrationScope(*scope));

        m_engine.TickWithoutRender(0.0f);
        m_engine.TickWithoutRender(dt * static_cast<float>(sample.requested));
        const auto failed = services->GetRuntimeDiagnostics();
        EXPECT_FALSE(failed.lastTickSucceeded);
        EXPECT_EQ(failed.lastRequestedFixedStepCount, sample.requested);
        EXPECT_EQ(failed.lastExecutedFixedStepCount, sample.consumed);
        EXPECT_EQ(failed.sceneFixedStepSequence, sample.failAt);

        m_engine.TickWithoutRender(0.0f);
        const auto retry = services->GetRuntimeDiagnostics();
        const uint32 remaining = sample.requested - sample.consumed;
        EXPECT_TRUE(retry.lastTickSucceeded);
        EXPECT_EQ(retry.lastRequestedFixedStepCount, remaining);
        EXPECT_EQ(retry.lastExecutedFixedStepCount, remaining);
        EXPECT_EQ(retry.sceneFixedStepSequence, sample.failAt + remaining);

        m_engine.TickWithoutRender(0.0f);
        EXPECT_EQ(services->GetRuntimeDiagnostics().lastRequestedFixedStepCount, 0u);
        ASSERT_TRUE(scene.RemoveProcessorRegistrationScope(*scope));
        m_engine.DestroyWorld(sample.name);
        ASSERT_TRUE(TickUntil([&] { return m_engine.GetWorld(sample.name) == nullptr; }));
    }
}

TEST_F(EngineWorldLifecycleValidation, WorldReportsGatewayComposition)
{
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("DefaultGatewayComposition"));
    World* const world = m_engine.GetActiveWorld();
    ASSERT_NE(world, nullptr);
    const auto* services = m_engine.GetWorldEcsRuntimeServices(world);
    ASSERT_NE(services, nullptr);

    const auto diagnostics = services->GetRuntimeDiagnostics();
    EXPECT_TRUE(diagnostics.available);
    EXPECT_TRUE(diagnostics.initialized);
    EXPECT_EQ(diagnostics.sceneRuntimeId, world->GetSceneEcsRuntime().GetSceneRuntimeId().GetValue());

    auto& scene = world->GetSceneEcsRuntime();
    const auto entity = scene.CreateEntity();
    ASSERT_TRUE(entity.IsValid());
    EXPECT_FALSE(scene.AddFragment<SceneECS::TerrainRuntimeTag>(entity));
}

TEST_F(EngineWorldLifecycleValidation, TickWithoutRenderPreservesRemovalProgress)
{
    constexpr const char* name = "TickWithoutRenderRemoval";
    for (const bool explicitDelta : {false, true})
    {
        SCOPED_TRACE(explicitDelta ? "explicit delta" : "internal time");
        ASSERT_NO_FATAL_FAILURE(CreateAndPresent(name));
        World* const world = m_engine.GetActiveWorld();
        ASSERT_NE(world, nullptr);
        // The presentation camera remains alive until the generic entity retires.
        ASSERT_TRUE(world->GetSceneEcsRuntime().CreateEntity().IsValid());

        m_engine.DestroyWorld(name);
        ASSERT_EQ(m_engine.GetWorld(name), world);
        ASSERT_TRUE(TickUntil([&] { return m_engine.GetWorld(name) == nullptr; }, [&] {
            if (explicitDelta)
            {
                m_engine.TickWithoutRender(1.0f / 60.0f);
            }
            else
            {
                m_engine.TickWithoutRender();
            }
        }));
    }
}

TEST_F(EngineWorldLifecycleValidation, R05ConsecutiveDestroyRequestsRestoreOriginalWorld)
{
    // A live lexicographically earlier World prevents first-live selection
    // from masquerading as restoration of the original active World.
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("A-Other"));
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("B"));
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("C"));
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("Z-Original"));
    World* const original = m_engine.GetActiveWorld();

    for (const bool reverse : {false, true})
    {
        const char* first = reverse ? "C" : "B";
        const char* second = reverse ? "B" : "C";
        SCOPED_TRACE(first);
        m_engine.DestroyWorld(first);
        m_engine.DestroyWorld(second);
        EXPECT_EQ(m_engine.GetActiveWorld(), m_engine.GetWorld(first));
        EXPECT_EQ(m_engine.CreateWorld(first), nullptr);
        EXPECT_EQ(m_engine.CreateWorld(second), nullptr);
        ASSERT_TRUE(TickUntil([&] {
            return !m_engine.GetWorld(first) && !m_engine.GetWorld(second);
        })) << "First retained: " << (m_engine.GetWorld(first) != nullptr)
            << ", second retained: " << (m_engine.GetWorld(second) != nullptr);
        EXPECT_EQ(m_engine.GetActiveWorld(), original);
        ASSERT_NO_FATAL_FAILURE(CreateAndPresent(first));
        ASSERT_NO_FATAL_FAILURE(CreateAndPresent(second));
        m_engine.SetActiveWorld(original);
    }

    for (const char* name : {"B", "C"})
    {
        m_engine.DestroyWorld(name);
        m_engine.DestroyWorld(name);
        ASSERT_TRUE(TickUntil([&] { return !m_engine.GetWorld(name); }));
        EXPECT_EQ(m_engine.GetActiveWorld(), original);
    }
}

TEST_F(EngineWorldLifecycleValidation, R05DestroyedOriginalCannotResumeThroughNameReuse)
{
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("A-Survivor"));
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("D-First"));
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("C-Last"));
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("B-Original"));
    World* const first = m_engine.GetWorld("D-First");
    World* const survivor = m_engine.GetWorld("A-Survivor");
    m_engine.DestroyWorld("D-First");
    m_engine.DestroyWorld("C-Last");
    m_engine.DestroyWorld("B-Original");
    m_engine.DestroyWorld("C-Last");
    m_engine.SetActiveWorld(nullptr);
    m_engine.SetActiveWorld(survivor);
    EXPECT_EQ(m_engine.GetActiveWorld(), first);
    auto* queued = m_engine.GetWorldEcsRuntimeServices(m_engine.GetWorld("C-Last"));
    ASSERT_NE(queued, nullptr);
    EXPECT_FALSE(queued->GetRuntimeDiagnostics().shutdownBegun);
    ASSERT_TRUE(TickUntil([&] { return !m_engine.GetWorld("D-First"); }));
    EXPECT_EQ(m_engine.GetActiveWorld(), m_engine.GetWorld("B-Original"));
    ASSERT_TRUE(TickUntil([&] { return !m_engine.GetWorld("B-Original"); }));
    ASSERT_NE(m_engine.GetWorld("C-Last"), nullptr);
    ASSERT_NE(m_engine.CreateWorld("B-Original"), nullptr);
    EXPECT_EQ(m_engine.GetActiveWorld(), m_engine.GetWorld("C-Last"));
    ASSERT_TRUE(TickUntil([&] { return !m_engine.GetWorld("C-Last"); }));
    EXPECT_EQ(m_engine.GetActiveWorld(), survivor);
}

TEST_F(EngineWorldLifecycleValidation, R05ShutdownDrainsExistingRequestsAndRemainingWorlds)
{
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("A"));
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("B"));
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("C"));
    m_engine.DestroyWorld("B");
    m_engine.DestroyWorld("A");
    m_engine.Shutdown();
    EXPECT_EQ(m_engine.CreateWorld("Late"), nullptr);
    if (m_engine.GetWorld("B") != nullptr)
    {
        EXPECT_EQ(m_engine.GetActiveWorld(), m_engine.GetWorld("B"));
    }
    ASSERT_NO_FATAL_FAILURE(DrainEngine());
    EXPECT_FALSE(m_engine.IsInitialized());
    EXPECT_EQ(m_engine.GetActiveWorld(), nullptr);
    const auto& shutdown = m_engine.GetLastShutdownDiagnostics();
    EXPECT_TRUE(shutdown.clean);
    EXPECT_EQ(shutdown.worldCountAfterShutdown, 0u);
}

TEST_F(EngineWorldLifecycleValidation, R05ScopeExitCompletesSingleShutdownWithThreeWorlds)
{
    ASSERT_EQ(Engine::Get(), &m_engine);
    ASSERT_EQ(JobSystem::Get().GetWorkerCount(), 1u);
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("A"));
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("B"));
    ASSERT_NO_FATAL_FAILURE(CreateAndPresent("C"));

    // Mirror the public usage example. Do not let the fixture's normal retry
    // loop finish a drain that the owner must complete on scope exit.
    m_engine.Shutdown();
    m_scopeExit.armed = true;
}
} // namespace
} // namespace RVX
