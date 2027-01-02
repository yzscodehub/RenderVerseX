#include "OpenGLSwapChain.h"
#include "OpenGLDevice.h"
#include "Core/Log.h"

#include <exception>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace RVX
{
    OpenGLSwapChain::OpenGLSwapChain(OpenGLDevice* device, const RHISwapChainDesc& desc)
        : m_device(device)
        , m_width(desc.surface.width)
        , m_height(desc.surface.height)
        , m_format(desc.config.format)
        , m_bufferCount(desc.bufferCount)
        , m_vsync(desc.config.vsync)
    {
        if (!IsNativeSurfaceValidFor(desc.surface, RHIBackendType::OpenGL) ||
            !IsSwapChainConfigValid(desc.config))
        {
            RVX_RHI_ERROR("OpenGLSwapChain: Invalid GLFW backend surface");
            return;
        }

        m_window = reinterpret_cast<GLFWwindow*>(desc.surface.backendWindow);
        // Set VSync
        glfwSwapInterval(m_vsync ? 1 : 0);

        // Create proxy textures for the back buffers
        CreateBackBufferProxies(m_width, m_height);

        if (desc.debugName)
        {
            SetDebugName(desc.debugName);
        }

        RVX_RHI_INFO("Created OpenGL SwapChain: {}x{}, format={}, buffers={}, vsync={}",
                    m_width, m_height, static_cast<int>(m_format), m_bufferCount, m_vsync);
    }

    OpenGLSwapChain::~OpenGLSwapChain()
    {
        DestroyBackBufferProxies();
        RVX_RHI_DEBUG("Destroyed OpenGL SwapChain");
    }

    void OpenGLSwapChain::CreateBackBufferProxies(uint32 width, uint32 height)
    {
        std::vector<Ref<OpenGLTexture>> textures;
        std::vector<Ref<OpenGLTextureView>> views;
        textures.reserve(m_bufferCount);
        views.reserve(m_bufferCount);

        RHITextureDesc texDesc;
        texDesc.width = width;
        texDesc.height = height;
        texDesc.depth = 1;
        texDesc.mipLevels = 1;
        texDesc.arraySize = 1;
        texDesc.format = m_format;
        texDesc.dimension = RHITextureDimension::Texture2D;
        texDesc.usage = RHITextureUsage::RenderTarget;
        texDesc.sampleCount = RHISampleCount::Count1;

        // For OpenGL, we don't actually have separate back buffer textures
        // The default framebuffer (FBO 0) IS the back buffer
        // We create a single proxy texture that represents it
        for (uint32 i = 0; i < m_bufferCount; ++i)
        {
            texDesc.debugName = "SwapChain_BackBuffer";
            
            // Create a "fake" texture that represents the default framebuffer
            // In OpenGL, we render to FBO 0 for the swap chain
            // Note: OpenGLTexture with handle 0 represents the default framebuffer
            auto texture = OpenGLTexture::CreateFromExisting(m_device, 0, GL_TEXTURE_2D, texDesc);
            textures.push_back(texture);

            RHITextureViewDesc viewDesc;
            viewDesc.format = m_format;
            viewDesc.type = RHITextureViewType::RenderTarget;
            viewDesc.debugName = "SwapChain_BackBufferView";
            
            // Create a view that just wraps the texture
            auto view = MakeRef<OpenGLTextureView>(m_device, texture.Get(), viewDesc);
            views.push_back(view);
        }

        m_backBufferTextures.swap(textures);
        m_backBufferViews.swap(views);
    }

    void OpenGLSwapChain::DestroyBackBufferProxies()
    {
        m_backBufferViews.clear();
        m_backBufferTextures.clear();
    }

    RHITexture* OpenGLSwapChain::GetCurrentBackBuffer()
    {
        if (m_currentBufferIndex < m_backBufferTextures.size())
        {
            return m_backBufferTextures[m_currentBufferIndex].Get();
        }
        return nullptr;
    }

    RHITextureView* OpenGLSwapChain::GetCurrentBackBufferView()
    {
        if (m_currentBufferIndex < m_backBufferViews.size())
        {
            return m_backBufferViews[m_currentBufferIndex].Get();
        }
        return nullptr;
    }

    RHIPresentResult OpenGLSwapChain::Present()
    {
        GL_DEBUG_SCOPE("Present");

        if (!m_window)
        {
            RVX_RHI_ERROR("SwapChain::Present: No window");
            return RHIPresentResult::Failed;
        }

        // Swap buffers (this is where the actual present happens).
        static_cast<void>(glfwGetError(nullptr));
        glfwSwapBuffers(m_window);
        const char* glfwDescription = nullptr;
        const int glfwError = glfwGetError(&glfwDescription);
        if (glfwError != GLFW_NO_ERROR)
        {
            m_device->ReportRuntimeFailure(
                static_cast<uint32>(glfwError),
                RHIDeviceRuntimeStatus::FatalError,
                RHIDeviceFaultOperation::Present,
                glfwDescription != nullptr
                    ? glfwDescription
                    : "GLFW buffer swap failed");
            return RHIPresentResult::Failed;
        }

        const GLenum glError = glGetError();
#if defined(GL_CONTEXT_LOST)
        if (glError == GL_CONTEXT_LOST)
        {
            m_device->ReportRuntimeFailure(
                static_cast<uint32>(glError),
                RHIDeviceRuntimeStatus::DeviceLost,
                RHIDeviceFaultOperation::Context,
                "OpenGL context was lost during present");
            return RHIPresentResult::Failed;
        }
#else
        static_cast<void>(glError);
#endif

        // Advance to next buffer (for tracking purposes)
        m_currentBufferIndex = (m_currentBufferIndex + 1) % m_bufferCount;
        return RHIPresentResult::Presented;
    }

    RHISwapChainResizeResult OpenGLSwapChain::Resize(uint32 width, uint32 height)
    {
        if (!IsValid() || m_device == nullptr ||
            m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            return RHISwapChainResizeResult::Failed;
        }

        if (!m_device->IsOnGLThread() || glfwGetCurrentContext() != m_window)
        {
            RVX_RHI_ERROR("OpenGL swap chain resize requires its current context on the GL thread");
            return RHISwapChainResizeResult::Failed;
        }

        if (width == 0 || height == 0)
        {
            return RHISwapChainResizeResult::Retry;
        }

#if defined(_WIN32)
        // A complete default framebuffer does not prove the requested extent.
        // Check the client area of the current WGL drawable without invoking
        // any window-owner-only GLFW functions on the render thread.
        const HDC dc = wglGetCurrentDC();
        const HWND window = dc != nullptr ? WindowFromDC(dc) : nullptr;
        RECT client{};
        if (!window || !GetClientRect(window, &client))
        {
            return RHISwapChainResizeResult::Failed;
        }
        if (IsIconic(window) ||
            client.right - client.left != static_cast<int64>(width) ||
            client.bottom - client.top != static_cast<int64>(height))
        {
            return RHISwapChainResizeResult::Retry;
        }
#endif
        // The proxy still uses the extent captured by HAL.
        const GLenum status = glCheckNamedFramebufferStatus(0, GL_DRAW_FRAMEBUFFER);
        if (status == GL_FRAMEBUFFER_UNDEFINED)
        {
            return RHISwapChainResizeResult::Retry;
        }
        if (status != GL_FRAMEBUFFER_COMPLETE)
        {
            RVX_RHI_ERROR("OpenGL default framebuffer is incomplete during resize ({})", status);
            return RHISwapChainResizeResult::Failed;
        }

        if (width == m_width && height == m_height)
        {
            return RHISwapChainResizeResult::Applied;
        }

        try
        {
            CreateBackBufferProxies(width, height);
        }
        catch (const std::exception& error)
        {
            RVX_RHI_ERROR("OpenGL back buffer proxy resize failed: {}", error.what());
            return RHISwapChainResizeResult::Failed;
        }

        m_width = width;
        m_height = height;
        m_currentBufferIndex = 0;
        RVX_RHI_INFO("Resized OpenGL SwapChain to {}x{}", width, height);
        return RHISwapChainResizeResult::Applied;
    }

} // namespace RVX
