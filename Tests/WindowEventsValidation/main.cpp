#include "Core/Log.h"
#include "Runtime/Window/WindowSubsystem.h"
#include "UI/UI.h"

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace RVX
{
    struct WindowSubsystemTestAccess
    {
        static void Attach(WindowSubsystem& subsystem, std::unique_ptr<HAL::IWindow> window)
        {
            subsystem.m_window = std::move(window);
        }
    };

    namespace
    {
        using namespace std::chrono_literals;

        class WindowEventsValidation : public ::testing::Test
        {
        protected:
            static void SetUpTestSuite() { Log::Initialize(); }
            static void TearDownTestSuite() { Log::Shutdown(); }
        };

        class ScriptedWindow final : public HAL::IWindow
        {
        public:
            void PollEvents() override {}
            bool ShouldClose() const override { return false; }
            void GetFramebufferSize(uint32& width, uint32& height) const override
            {
                width = observed.width;
                height = observed.height;
            }
            bool RequestResize(uint32, uint32) override { return false; }
            float GetDpiScale() const override { return observed.contentScale; }
            void* GetNativeHandle() const override { return nullptr; }
            void* GetInternalHandle() const override { return nullptr; }
            HAL::WindowRenderSurfaceHandles CaptureRenderSurfaceHandles() override { return observed; }
            void ReleaseGraphicsContextFromCurrentThread() override {}

            HAL::WindowRenderSurfaceHandles observed{
                .nativeWindow = 1, .backendWindow = 1, .width = 320, .height = 200
            };
        };

        struct ResizeObservation
        {
            uint32 width;
            uint32 height;
            HAL::NativeSurfaceDesc snapshot;
            float dpiScale;
        };
    }

    TEST_F(WindowEventsValidation, ManagedResizePublishesCommittedSurfaceOnce)
    {
        WindowSubsystem window;
        WindowConfig config;
        config.width = 320;
        config.height = 200;
        config.title = "RenderVerseX managed resize validation";
        config.focusOnShow = false;
        window.SetConfig(config);
        window.Initialize();
        ASSERT_NE(window.GetWindow(), nullptr);

        window.Tick(0.0f);
        const auto initial = window.CaptureRenderSurface();
        ASSERT_TRUE(initial.IsValid());
        std::vector<ResizeObservation> observations;
        const auto subscription = EventBus::Get().SubscribeScoped<HAL::WindowResizedEvent>(
            [&](const HAL::WindowResizedEvent& event)
            {
                observations.push_back({
                    event.width, event.height, window.CaptureRenderSurface(), window.GetDpiScale()
                });
            });

        ASSERT_TRUE(window.RequestResize(416, 256));
        EXPECT_TRUE(observations.empty());
        EXPECT_EQ(window.CaptureRenderSurface().generation, initial.generation);

        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (window.GetRenderSurfaceGeneration() == initial.generation &&
               std::chrono::steady_clock::now() < deadline)
        {
            window.Tick(0.0f);
            std::this_thread::sleep_for(1ms);
        }
        window.Tick(0.0f);

        const auto committed = window.CaptureRenderSurface();
        ASSERT_TRUE(committed.IsValid());
        EXPECT_GT(committed.width, initial.width);
        EXPECT_GT(committed.height, initial.height);
        EXPECT_EQ(committed.generation, initial.generation + 1);
        ASSERT_EQ(observations.size(), 1u);
        const auto& resize = observations.front();
        EXPECT_EQ(resize.width, committed.width);
        EXPECT_EQ(resize.height, committed.height);
        EXPECT_EQ(resize.snapshot.width, committed.width);
        EXPECT_EQ(resize.snapshot.height, committed.height);
        EXPECT_EQ(resize.snapshot.generation, committed.generation);
        EXPECT_FLOAT_EQ(resize.snapshot.contentScale, committed.contentScale);
        EXPECT_FLOAT_EQ(resize.dpiScale, committed.contentScale);
    }

    TEST_F(WindowEventsValidation, StandaloneHalResizeStillPublishes)
    {
        HAL::WindowDesc config;
        config.width = 320;
        config.height = 200;
        config.title = "RenderVerseX standalone resize validation";
        config.focusOnShow = false;
        auto window = HAL::CreateWindow(config);
        ASSERT_NE(window, nullptr);
        window->PollEvents();
        uint32 initialWidth = 0;
        uint32 initialHeight = 0;
        window->GetFramebufferSize(initialWidth, initialHeight);

        uint32 notifiedWidth = 0;
        uint32 notifiedHeight = 0;
        const auto subscription = EventBus::Get().SubscribeScoped<HAL::WindowResizedEvent>(
            [&](const HAL::WindowResizedEvent& event)
            {
                notifiedWidth = event.width;
                notifiedHeight = event.height;
            });

        ASSERT_TRUE(window->RequestResize(416, 256));
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (notifiedWidth <= initialWidth &&
               std::chrono::steady_clock::now() < deadline)
        {
            window->PollEvents();
            std::this_thread::sleep_for(1ms);
        }
        EXPECT_GT(notifiedWidth, initialWidth);
        EXPECT_GT(notifiedHeight, initialHeight);
    }

    TEST_F(WindowEventsValidation, ContentScaleNotificationUpdatesUiLayoutAndHitTesting)
    {
        WindowSubsystem window;
        auto scripted = std::make_unique<ScriptedWindow>();
        auto& native = *scripted;
        WindowSubsystemTestAccess::Attach(window, std::move(scripted));
        window.Tick(0.0f);
        const auto initial = window.CaptureRenderSurface();

        UI::UIContext ui;
        ASSERT_TRUE(ui.Initialize({.width = initial.width, .height = initial.height}));
        uint32 clicks = 0;
        auto button = UI::Button::Create("Scale");
        button->SetSize(40.0f, 30.0f);
        button->SetOnClick([&](const UI::UIEvent&) { ++clicks; });
        ui.GetCanvas().AddWidget(button);
        UI::UIFrameDesc frame;
        frame.width = initial.width;
        frame.height = initial.height;
        frame.deltaTime = 0.5f;
        frame.scaleFactor = initial.contentScale;
        frame.input.mousePosition = Vec2(60.0f, 20.0f);
        const auto click = [&] {
            for (bool pressed : {true, false})
            {
                frame.input.SetMouseButtonDown(UI::UIMouseButton::Left, pressed);
                ASSERT_TRUE(ui.BeginFrame(frame));
                ui.EndFrame();
            }
        };
        click();
        EXPECT_EQ(clicks, 0u);
        const float initialHeight = ui.GetTheme().metrics.controlHeight;

        // A host owning both modules routes only its own surface to its
        // UI context. The UI module itself remains independent of the HAL.
        uint32 notifications = 0;
        const auto binding = EventBus::Get().SubscribeScoped<HAL::WindowContentScaleChangedEvent>(
            [&](const HAL::WindowContentScaleChangedEvent& event) {
                if (event.backendWindow != initial.backendWindow)
                    return;
                ++notifications;
                EXPECT_EQ(event.generation, window.GetRenderSurfaceGeneration());
                EXPECT_FLOAT_EQ(event.contentScale, window.GetDpiScale());
                frame.scaleFactor = event.contentScale;
            });
        native.observed.contentScale = 2.0f;
        window.Tick(0.0f);
        window.Tick(0.0f);
        ASSERT_EQ(notifications, 1u);
        click();
        EXPECT_EQ(clicks, 1u);
        EXPECT_EQ(ui.GetWidth(), initial.width);
        EXPECT_EQ(ui.GetHeight(), initial.height);
        EXPECT_FLOAT_EQ(ui.GetInputScaleFactor(), 2.0f);
        EXPECT_FLOAT_EQ(ui.GetTheme().metrics.controlHeight, initialHeight * 2.0f);
        native.observed.width += 16;
        native.observed.contentScale = 1.5f;
        window.Tick(0.0f);
        EXPECT_EQ(notifications, 1u); // The size event carries the combined change.
        ui.Shutdown();
    }

    TEST_F(WindowEventsValidation, ScaleAndBindingCommitWithoutSpuriousResize)
    {
        WindowSubsystem window;
        auto scripted = std::make_unique<ScriptedWindow>();
        auto& native = *scripted;
        WindowSubsystemTestAccess::Attach(window, std::move(scripted));
        window.Tick(0.0f);
        const auto initial = window.CaptureRenderSurface();
        ASSERT_TRUE(initial.IsValid());

        std::vector<ResizeObservation> observations;
        const auto subscription = EventBus::Get().SubscribeScoped<HAL::WindowResizedEvent>(
            [&](const HAL::WindowResizedEvent& event)
            {
                observations.push_back({
                    event.width, event.height, window.CaptureRenderSurface(), window.GetDpiScale()
                });
            });

        native.observed.contentScale = 2.0f;
        EXPECT_FLOAT_EQ(window.CaptureRenderSurface().contentScale, initial.contentScale);
        window.Tick(0.0f);
        const auto scaled = window.CaptureRenderSurface();
        EXPECT_EQ(scaled.width, initial.width);
        EXPECT_EQ(scaled.height, initial.height);
        EXPECT_EQ(scaled.generation, initial.generation + 1);
        EXPECT_FLOAT_EQ(scaled.contentScale, 2.0f);
        EXPECT_FLOAT_EQ(window.GetDpiScale(), 2.0f);
        EXPECT_TRUE(observations.empty());

        native.observed.nativeWindow = 2;
        window.Tick(0.0f);
        const auto rebound = window.CaptureRenderSurface();
        EXPECT_EQ(rebound.nativeWindow, 2u);
        EXPECT_EQ(rebound.generation, scaled.generation + 1);
        EXPECT_TRUE(observations.empty());

        native.observed.width = 416;
        native.observed.height = 256;
        native.observed.contentScale = 1.5f;
        window.Tick(0.0f);
        const auto resized = window.CaptureRenderSurface();
        EXPECT_EQ(resized.generation, rebound.generation + 1);
        EXPECT_FLOAT_EQ(resized.contentScale, 1.5f);
        ASSERT_EQ(observations.size(), 1u);
        EXPECT_EQ(observations.front().snapshot.generation, resized.generation);
        EXPECT_EQ(observations.front().width, 416u);
        EXPECT_EQ(observations.front().height, 256u);
        EXPECT_FLOAT_EQ(observations.front().dpiScale, 1.5f);

        window.Tick(0.0f);
        EXPECT_EQ(window.GetRenderSurfaceGeneration(), resized.generation);
        EXPECT_EQ(observations.size(), 1u);
    }
} // namespace RVX
