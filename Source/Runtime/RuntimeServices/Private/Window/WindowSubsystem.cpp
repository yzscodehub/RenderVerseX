/**
 * @file WindowSubsystem.cpp
 * @brief WindowSubsystem implementation
 */

#include "Runtime/Window/WindowSubsystem.h"
#include "HAL/HAL.h"
#include "Core/Log.h"

namespace RVX
{

void WindowSubsystem::Initialize()
{
    RVX_CORE_INFO("WindowSubsystem initializing...");

    HAL::WindowDesc desc;
    desc.width = m_config.width;
    desc.height = m_config.height;
    desc.title = m_config.title;
    desc.resizable = m_config.resizable;
    desc.fullscreen = m_config.fullscreen;
    desc.graphicsApi = m_config.graphicsApi;
    desc.decorated = m_config.decorated;
    desc.focusOnShow = m_config.focusOnShow;
    desc.publishFramebufferResizeEvents = false;

    m_window = HAL::CreateWindow(desc);

    if (!m_window)
    {
        m_renderSurface = {};
        RVX_CORE_ERROR("Failed to create window");
        return;
    }

    m_renderSurface = ReadNativeRenderSurface();
    m_renderSurface.generation = 1;

    RVX_CORE_INFO("WindowSubsystem initialized: {}x{}", m_renderSurface.width, m_renderSurface.height);
}

void WindowSubsystem::Deinitialize()
{
    RVX_CORE_DEBUG("WindowSubsystem deinitializing...");
    m_renderSurface = {};
    m_window.reset();
    RVX_CORE_INFO("WindowSubsystem deinitialized");
}

void WindowSubsystem::Tick(float deltaTime)
{
    (void)deltaTime;

    if (!m_window)
        return;

    m_window->PollEvents();
    if (!m_window)
        return;

    auto observed = ReadNativeRenderSurface();
    const bool resized = observed.width != m_renderSurface.width ||
                         observed.height != m_renderSurface.height;
    if (HAL::HasSameNativeSurfaceProperties(observed, m_renderSurface))
    {
        return;
    }

    const bool scaleChanged = observed.contentScale != m_renderSurface.contentScale;
    observed.generation = m_renderSurface.generation + 1;
    m_renderSurface = observed;

    if (resized)
    {
        EventBus::Get().Publish(HAL::WindowResizedEvent(observed.width, observed.height));
    }
    else if (scaleChanged)
    {
        EventBus::Get().Publish(HAL::WindowContentScaleChangedEvent(
            observed.backendWindow, observed.generation, observed.contentScale));
    }
}

bool WindowSubsystem::ShouldClose() const
{
    return m_window ? m_window->ShouldClose() : true;
}

void WindowSubsystem::GetFramebufferSize(uint32_t& width, uint32_t& height) const
{
    if (m_window)
    {
        uint32 w, h;
        m_window->GetFramebufferSize(w, h);
        width = w;
        height = h;
    }
    else
    {
        width = 0;
        height = 0;
    }
}

bool WindowSubsystem::RequestResize(uint32 width, uint32 height)
{
    if (!m_window)
    {
        RVX_CORE_ERROR("Window resize requested before WindowSubsystem initialization");
        return false;
    }

    if (!m_window->RequestResize(width, height))
    {
        RVX_CORE_ERROR("Native window resize request failed: {}x{}", width, height);
        return false;
    }

    return true;
}

float WindowSubsystem::GetDpiScale() const
{
    return m_renderSurface.contentScale;
}

void* WindowSubsystem::GetNativeHandle() const
{
    return m_window ? m_window->GetNativeHandle() : nullptr;
}

void* WindowSubsystem::GetInternalHandle() const
{
    return m_window ? m_window->GetInternalHandle() : nullptr;
}

HAL::NativeSurfaceDesc WindowSubsystem::CaptureRenderSurface() const
{
    return m_renderSurface;
}

HAL::NativeSurfaceDesc WindowSubsystem::ReadNativeRenderSurface() const
{
    HAL::NativeSurfaceDesc surface;
    if (!m_window)
    {
        return surface;
    }

    const HAL::WindowRenderSurfaceHandles handles =
        m_window->CaptureRenderSurfaceHandles();
#if defined(_WIN32)
    surface.platform = HAL::NativeSurfacePlatform::Win32;
#elif defined(__APPLE__)
    surface.platform = HAL::NativeSurfacePlatform::Cocoa;
#else
    surface.platform = HAL::NativeSurfacePlatform::GLFW;
#endif
    surface.nativeWindow = handles.nativeWindow;
    surface.nativeDisplay = handles.nativeDisplay;
    surface.nativeLayer = handles.nativeLayer;
    surface.backendWindow = handles.backendWindow;
    surface.width = handles.width;
    surface.height = handles.height;
    surface.contentScale = handles.contentScale;
    return surface;
}

void WindowSubsystem::ReleaseGraphicsContextFromCurrentThread()
{
    if (m_window)
    {
        m_window->ReleaseGraphicsContextFromCurrentThread();
    }
}

} // namespace RVX
