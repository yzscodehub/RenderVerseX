#pragma once

/**
 * @file WindowSubsystem.h
 * @brief Window management subsystem
 */

#include "Core/Subsystem/EngineSubsystem.h"
#include "Core/Event/EventBus.h"
#include "HAL/Window/IWindow.h"
#include "HAL/Window/NativeSurface.h"
#include "HAL/Window/WindowEvents.h"
#include <memory>
#include <functional>

namespace RVX
{
    /**
     * @brief Window configuration
     */
    struct WindowConfig
    {
        uint32_t width = 1280;
        uint32_t height = 720;
        const char* title = "RenderVerseX";
        bool resizable = true;
        bool fullscreen = false;
        WindowGraphicsApi graphicsApi = WindowGraphicsApi::None;
        bool decorated = true;
        bool focusOnShow = true;
    };

    /**
     * @brief Window subsystem - manages application window lifecycle
     * 
     * This subsystem wraps the platform-specific Window implementation
     * and provides event-based notifications for window state changes.
     * 
     * Usage:
     * @code
     * auto* windowSys = engine.GetSubsystem<WindowSubsystem>();
     * 
     * // Get window handle
     * Window* window = windowSys->GetWindow();
     * 
     * // Check if should close
     * if (windowSys->ShouldClose()) {
     *     engine.RequestShutdown();
     * }
     * @endcode
     */
    class WindowSubsystem : public EngineSubsystem
    {
    public:
        const char* GetName() const override { return "WindowSubsystem"; }
        
        void Initialize() override;
        void Deinitialize() override;
        void Tick(float deltaTime) override;
        bool ShouldTick() const override { return true; }

        /// Set window configuration (call before Initialize)
        void SetConfig(const WindowConfig& config) { m_config = config; }
        const WindowConfig& GetConfig() const { return m_config; }

        /// Get the underlying window
        HAL::IWindow* GetWindow() const { return m_window.get(); }

        /// Check if window should close
        bool ShouldClose() const;

        /// Query the live framebuffer size. Use CaptureRenderSurface for a committed snapshot.
        void GetFramebufferSize(uint32_t& width, uint32_t& height) const;

        /// Request a native resize; Tick publishes the observed framebuffer generation.
        bool RequestResize(uint32 width, uint32 height);

        /// Get the scale from the last committed surface snapshot.
        float GetDpiScale() const;

        /// Get native window handle
        void* GetNativeHandle() const;

        /// Get backend implementation handle (for APIs that need the windowing object)
        void* GetInternalHandle() const;

        /// Return the surface snapshot committed by Initialize or the last Tick.
        HAL::NativeSurfaceDesc CaptureRenderSurface() const;

        /** @brief Current monotonically increasing native-surface generation. */
        [[nodiscard]] uint64 GetRenderSurfaceGeneration() const noexcept
        {
            return m_renderSurface.generation;
        }

        /// Release an OpenGL context from the main/update thread before Render claims it.
        void ReleaseGraphicsContextFromCurrentThread();

    private:
        friend struct WindowSubsystemTestAccess;

        HAL::NativeSurfaceDesc ReadNativeRenderSurface() const;

        WindowConfig m_config;
        std::unique_ptr<HAL::IWindow> m_window;
        HAL::NativeSurfaceDesc m_renderSurface{};
    };

} // namespace RVX
