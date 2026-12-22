#include "Common/GpuTestUtils.h"
#include "Core/Job/JobSystem.h"
#include "Engine/Engine.h"
#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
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
#elif defined(RVX_NATIVE_BACKEND_METAL)
constexpr auto RVX_REQUIRED_BACKEND = RHIBackendType::Metal;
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

    template<typename Predicate>
    bool TickUntil(Predicate done)
    {
        const auto deadline = std::min(Clock::now() + 20s, m_deadline - 4 * RVX_STOP_BUDGET);
        while (Clock::now() < deadline)
        {
            m_engine.Tick(1.0f / 60.0f);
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
