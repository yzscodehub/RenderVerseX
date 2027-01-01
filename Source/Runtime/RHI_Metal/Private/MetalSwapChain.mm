#include "MetalSwapChain.h"
#include "MetalCommandContext.h"
#include "MetalDevice.h"
#include "MetalResources.h"
#include "MetalConversions.h"

#include <algorithm>
#include <exception>
#include <utility>

namespace RVX
{
    MetalSwapChain::MetalSwapChain(MetalDevice* device, const RHISwapChainDesc& desc)
        : m_device(device)
        , m_width(desc.surface.width)
        , m_height(desc.surface.height)
        , m_format(desc.config.format)
        , m_bufferCount(std::clamp(desc.bufferCount, 2u, 3u))
        , m_vsync(desc.config.vsync)
    {
        if (!IsNativeSurfaceValidFor(desc.surface, RHIBackendType::Metal) ||
            !IsSwapChainConfigValid(desc.config))
        {
            RVX_RHI_ERROR("MetalSwapChain: Invalid HAL-owned presentation layer");
            return;
        }

        m_metalLayer = (__bridge CAMetalLayer*)
            reinterpret_cast<void*>(desc.surface.nativeLayer);
        m_metalLayer.device = device->GetMTLDevice();
        m_metalLayer.pixelFormat =
            ToMTLPixelFormat(desc.config.format);
        m_metalLayer.drawableSize =
            CGSizeMake(desc.surface.width, desc.surface.height);
        m_metalLayer.maximumDrawableCount = m_bufferCount;
        m_metalLayer.framebufferOnly = YES;
#if RVX_PLATFORM_MACOS
        m_metalLayer.displaySyncEnabled = desc.config.vsync;
#endif

        CreateBackBuffers();

        RVX_RHI_INFO("Created Metal SwapChain: {}x{}, {} buffers, format {}",
            m_width, m_height, m_bufferCount, static_cast<int>(m_format));
    }

    MetalSwapChain::~MetalSwapChain()
    {
        m_backBufferViews.clear();
        m_backBuffers.clear();
        m_currentDrawable = nil;
        m_metalLayer = nil;
    }

    void MetalSwapChain::CreateBackBuffers()
    {
        m_backBuffers.clear();
        m_backBufferViews.clear();

        // Metal's drawable textures are obtained dynamically in AcquireNextImage
        // We'll create placeholder texture objects that wrap the drawable textures
        m_backBuffers.resize(m_bufferCount);
        m_backBufferViews.resize(m_bufferCount);
    }

    RHITexture* MetalSwapChain::GetCurrentBackBuffer()
    {
        // Acquire drawable on demand if needed
        if (!m_currentDrawable)
        {
            @autoreleasepool
            {
                m_currentDrawable = [m_metalLayer nextDrawable];
                if (!m_currentDrawable)
                {
                    RVX_RHI_WARN("Failed to acquire Metal drawable");
                    return nullptr;
                }

                // Check the drawable delivered by the compositor. Retain an
                // incompatible acquisition for the frame's abort/retirement.
                auto& buffer = m_backBuffers[m_currentBackBufferIndex];
                auto& view = m_backBufferViews[m_currentBackBufferIndex];
                view.Reset();
                buffer.Reset();
                const id<MTLTexture> texture = [m_currentDrawable texture];
                if (texture == nil || texture.width != m_width || texture.height != m_height)
                {
                    return nullptr;
                }

                // Create texture wrapper for current drawable
                RHITextureDesc texDesc;
                texDesc.width = m_width;
                texDesc.height = m_height;
                texDesc.depth = 1;
                texDesc.format = m_format;
                texDesc.dimension = RHITextureDimension::Texture2D;
                texDesc.usage = RHITextureUsage::RenderTarget;
                texDesc.mipLevels = 1;
                texDesc.arraySize = 1;

                // Wrap drawable texture
                auto candidate = MakeRef<MetalTexture>(texture, texDesc);

                // Create view
                RHITextureViewDesc viewDesc;
                viewDesc.format = m_format;
                viewDesc.type = RHITextureViewType::RenderTarget;
                auto candidateView = m_device->CreateTextureView(candidate.Get(), viewDesc);
                if (!candidateView)
                {
                    return nullptr;
                }
                buffer = std::move(candidate);
                view = std::move(candidateView);
            }
        }

        if (m_currentBackBufferIndex < m_backBuffers.size() && m_backBuffers[m_currentBackBufferIndex])
        {
            return m_backBuffers[m_currentBackBufferIndex].Get();
        }
        return nullptr;
    }

    RHITextureView* MetalSwapChain::GetCurrentBackBufferView()
    {
        if (!GetCurrentBackBuffer())
        {
            return nullptr;
        }

        if (m_currentBackBufferIndex < m_backBufferViews.size() && m_backBufferViews[m_currentBackBufferIndex])
        {
            return m_backBufferViews[m_currentBackBufferIndex].Get();
        }
        return nullptr;
    }

    RHISwapChainResizeResult MetalSwapChain::Resize(uint32 width, uint32 height)
    {
        if (!IsValid() || m_device == nullptr ||
            m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready ||
            m_device->GetMTLDevice() == nil || m_metalLayer.device != m_device->GetMTLDevice())
        {
            return RHISwapChainResizeResult::Failed;
        }

        if (width == 0 || height == 0 || HasAcquiredPresentationImage())
        {
            return RHISwapChainResizeResult::Retry;
        }

        const CGSize requestedSize = CGSizeMake(width, height);
        if (width == m_width && height == m_height &&
            CGSizeEqualToSize(m_metalLayer.drawableSize, requestedSize))
        {
            return RHISwapChainResizeResult::Applied;
        }

        // Build the replacement slots first. Drawable acquisition belongs to
        // the normal frame path and can still be temporarily unavailable.
        try
        {
            std::vector<RHITextureRef> buffers(m_bufferCount);
            std::vector<RHITextureViewRef> views(m_bufferCount);
            m_metalLayer.drawableSize = requestedSize;
            if (!CGSizeEqualToSize(m_metalLayer.drawableSize, requestedSize))
            {
                return RHISwapChainResizeResult::Retry;
            }
            m_backBuffers.swap(buffers);
            m_backBufferViews.swap(views);
        }
        catch (const std::exception& error)
        {
            RVX_RHI_ERROR("Metal back buffer slot resize failed: {}", error.what());
            return RHISwapChainResizeResult::Failed;
        }

        m_width = width;
        m_height = height;
        m_currentBackBufferIndex = 0;
        RVX_RHI_INFO("Resized Metal SwapChain to {}x{}", width, height);
        return RHISwapChainResizeResult::Applied;
    }

    RHIPresentResult MetalSwapChain::Present()
    {
        if (!m_currentDrawable)
        {
            return RHIPresentResult::NotPresented;
        }

        // Presentation remains command-buffer owned and follows queued render work.
        MetalCommandContext presentationContext(
            m_device, RHICommandQueueType::Graphics);
        presentationContext.Begin();
        if (presentationContext.GetCommandBuffer() == nil)
        {
            m_device->ObserveCommandBuffer(nil, RHIDeviceFaultOperation::Present);
            AdvanceFrame();
            return RHIPresentResult::Failed;
        }
        presentationContext.SetPresentationDrawable(m_currentDrawable);
        m_device->SubmitCommandContext(&presentationContext, nullptr);
        AdvanceFrame();
        return m_device->QueryRuntimeStatus() == RHIDeviceRuntimeStatus::Ready
            ? RHIPresentResult::Presented : RHIPresentResult::Failed;
    }

    bool MetalSwapChain::RecordAbortPresentationImageRetirement(
        RHICommandContext& context) noexcept
    {
        static_cast<void>(context);
        // Releasing an acquired CAMetalDrawable is command-buffer/presentation
        // ordered but needs no explicit image-layout transition.
        return m_currentDrawable != nil;
    }

    void MetalSwapChain::AdvanceFrame()
    {
        // Clear current drawable reference and advance to next frame
        m_currentDrawable = nil;
        m_currentBackBufferIndex = (m_currentBackBufferIndex + 1) % m_bufferCount;
    }

} // namespace RVX
