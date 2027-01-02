#include "DX12SwapChain.h"
#include "DX12Device.h"

#include <chrono>
#include <thread>

namespace RVX
{
    DX12SwapChain::DX12SwapChain(DX12Device* device, const RHISwapChainDesc& desc)
        : m_device(device)
        , m_width(desc.surface.width)
        , m_height(desc.surface.height)
        , m_format(desc.config.format)
        , m_bufferCount(desc.bufferCount)
        , m_vsync(desc.config.vsync)
    {
        if (desc.debugName)
        {
            SetDebugName(desc.debugName);
        }

        if (!IsNativeSurfaceValidFor(desc.surface, RHIBackendType::DX12) ||
            !IsSwapChainConfigValid(desc.config))
        {
            RVX_RHI_ERROR("Invalid Win32 surface for DX12 swap chain");
            return;
        }
        HWND hwnd = reinterpret_cast<HWND>(desc.surface.nativeWindow);

        ComPtr<IDXGIFactory5> factory5;
        if (SUCCEEDED(device->GetDXGIFactory()->QueryInterface(
                IID_PPV_ARGS(&factory5))))
        {
            BOOL allowTearing = FALSE;
            if (SUCCEEDED(factory5->CheckFeatureSupport(
                    DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                    &allowTearing,
                    sizeof(allowTearing))))
            {
                m_tearingSupported = allowTearing == TRUE;
            }
        }

        DXGI_SWAP_CHAIN_DESC1 swapChainDesc = {};
        swapChainDesc.Width = desc.surface.width;
        swapChainDesc.Height = desc.surface.height;
        swapChainDesc.Format = ToDXGIFormat(desc.config.format);
        swapChainDesc.Stereo = FALSE;
        swapChainDesc.SampleDesc.Count = 1;
        swapChainDesc.SampleDesc.Quality = 0;
        swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        swapChainDesc.BufferCount = desc.bufferCount;
        swapChainDesc.Scaling = DXGI_SCALING_STRETCH;
        swapChainDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        swapChainDesc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
        swapChainDesc.Flags = ResolveCreationFlags(
            m_vsync, m_tearingSupported);

        ComPtr<IDXGISwapChain1> swapChain1;
        HRESULT hr = device->GetDXGIFactory()->CreateSwapChainForHwnd(
            device->GetGraphicsQueue(),
            hwnd,
            &swapChainDesc,
            nullptr,
            nullptr,
            &swapChain1);
        if (FAILED(hr))
        {
            // Some drivers reject sRGB swapchains; fall back to UNORM.
            if (desc.config.format == RHIFormat::BGRA8_UNORM_SRGB)
            {
                RVX_RHI_WARN("DX12 swapchain sRGB not supported (0x{:08X}), falling back to UNORM",
                    static_cast<uint32>(hr));
                swapChainDesc.Format = ToDXGIFormat(RHIFormat::BGRA8_UNORM);
                hr = device->GetDXGIFactory()->CreateSwapChainForHwnd(
                    device->GetGraphicsQueue(),
                    hwnd,
                    &swapChainDesc,
                    nullptr,
                    nullptr,
                    &swapChain1);
                if (SUCCEEDED(hr))
                {
                    m_format = RHIFormat::BGRA8_UNORM;
                }
            }
        }
        DX12_CHECK(hr);

        // Disable Alt+Enter fullscreen toggle
        device->GetDXGIFactory()->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

        DX12_CHECK(swapChain1.As(&m_swapChain));

        const HRESULT resourceResult = CreateBackBufferResources(m_width, m_height);
        if (FAILED(resourceResult))
        {
            static_cast<void>(ClassifyResizeFailure(resourceResult, "Could not create DX12 back buffers"));
            return;
        }

        RVX_RHI_INFO("DX12 SwapChain created: {}x{}, {} buffers, format {}",
            desc.surface.width, desc.surface.height, desc.bufferCount,
            static_cast<int>(desc.config.format));
    }

    DX12SwapChain::~DX12SwapChain()
    {
        ReleaseBackBufferResources();
    }

    HRESULT DX12SwapChain::CreateBackBufferResources(uint32 width, uint32 height)
    {
        std::vector<RHITextureRef> backBuffers(m_bufferCount);
        std::vector<RHITextureViewRef> backBufferViews(m_bufferCount);

        for (uint32 i = 0; i < m_bufferCount; ++i)
        {
            ComPtr<ID3D12Resource> backBuffer;
            const HRESULT result = m_swapChain->GetBuffer(i, IID_PPV_ARGS(&backBuffer));
            if (FAILED(result))
            {
                return result;
            }
            if (!backBuffer)
            {
                return E_FAIL;
            }

            const D3D12_RESOURCE_DESC nativeDesc = backBuffer->GetDesc();
            if (nativeDesc.Width != width || nativeDesc.Height != height)
            {
                return E_UNEXPECTED;
            }

            RHITextureDesc textureDesc;
            textureDesc.width = width;
            textureDesc.height = height;
            textureDesc.depth = 1;
            textureDesc.mipLevels = 1;
            textureDesc.arraySize = 1;
            textureDesc.format = m_format;
            textureDesc.usage = RHITextureUsage::RenderTarget;
            textureDesc.dimension = RHITextureDimension::Texture2D;
            textureDesc.sampleCount = RHISampleCount::Count1;

            char debugName[64];
            snprintf(debugName, sizeof(debugName), "SwapChain BackBuffer %u", i);
            textureDesc.debugName = debugName;

            backBuffers[i] = CreateDX12TextureFromResource(m_device, backBuffer, textureDesc);
            if (!backBuffers[i])
            {
                return E_FAIL;
            }

            RHITextureViewDesc viewDesc;
            viewDesc.format = m_format;
            viewDesc.type = RHITextureViewType::RenderTarget;
            backBufferViews[i] = m_device->CreateTextureView(backBuffers[i].Get(), viewDesc);
            if (!backBufferViews[i])
            {
                return E_FAIL;
            }
        }

        const uint32 index = m_swapChain->GetCurrentBackBufferIndex();
        if (index >= m_bufferCount)
        {
            return E_UNEXPECTED;
        }
        m_backBuffers.swap(backBuffers);
        m_backBufferViews.swap(backBufferViews);
        m_currentBackBufferIndex = index;
        return S_OK;
    }

    void DX12SwapChain::ReleaseBackBufferResources()
    {
        m_backBufferViews.clear();
        m_backBuffers.clear();
    }

    RHITexture* DX12SwapChain::GetCurrentBackBuffer()
    {
        return m_currentBackBufferIndex < m_backBuffers.size()
            ? m_backBuffers[m_currentBackBufferIndex].Get() : nullptr;
    }

    RHITextureView* DX12SwapChain::GetCurrentBackBufferView()
    {
        return m_currentBackBufferIndex < m_backBufferViews.size()
            ? m_backBufferViews[m_currentBackBufferIndex].Get() : nullptr;
    }

    UINT DX12SwapChain::ResolveCreationFlags(
        bool vsync,
        bool tearingSupported) noexcept
    {
        UINT flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        if (!vsync && tearingSupported)
        {
            flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }
        return flags;
    }

    UINT DX12SwapChain::ResolvePresentFlags(
        bool vsync,
        bool tearingSupported) noexcept
    {
        return !vsync && tearingSupported
            ? DXGI_PRESENT_ALLOW_TEARING
            : 0U;
    }

    RHIPresentResult DX12SwapChain::ClassifyPresentResult(HRESULT result) noexcept
    {
        // Occluded is a success code. DXGI took the frame, but the window is covered
        // or the display is off. Nothing that waits for frames may stop for that.
        return result == S_OK || result == DXGI_STATUS_OCCLUDED ? RHIPresentResult::Presented
                                                                : RHIPresentResult::Failed;
    }

    void DX12SwapChain::LogPresentIssue(
        spdlog::logger& logger, HWND window, HRESULT result, UINT syncInterval,
        UINT flags, uint64 frameSequence, uint64 surfaceGeneration,
        uint32 width, uint32 height)
    {
        // A post-call snapshot, not proof that a window caused the disposition.
        WINDOWINFO info{};
        info.cbSize = sizeof(info);
        const bool known = window && GetWindowInfo(window, &info);
        logger.log(spdlog::level::err,
                   "DX12 Present failed frame={} surfaceGeneration={} hr=0x{:08X} "
                   "syncInterval={} flags=0x{:08X} buffers={}x{} "
                   "windowKnown={} styleVisible={} minimized={} client={}x{}",
                   frameSequence, surfaceGeneration, static_cast<uint32>(result), syncInterval, flags, width, height,
                   known, known ? ((info.dwStyle & WS_VISIBLE) ? 1 : 0) : -1,
                   known ? ((info.dwStyle & WS_MINIMIZE) ? 1 : 0) : -1,
                   known ? info.rcClient.right - info.rcClient.left : -1L,
                   known ? info.rcClient.bottom - info.rcClient.top : -1L);
    }

    RHIPresentResult DX12SwapChain::Present()
    {
        return PresentForFrame(0, 0);
    }

    RHIPresentResult DX12SwapChain::PresentForFrame(
        uint64 frameSequence, uint64 surfaceGeneration)
    {
        if (!m_swapChain || !GetCurrentBackBufferView())
        {
            return RHIPresentResult::Failed;
        }

        const UINT syncInterval = m_vsync ? 1 : 0;
        const UINT presentFlags = ResolvePresentFlags(
            m_vsync, m_tearingSupported);

        const HRESULT hr = m_swapChain->Present(syncInterval, presentFlags);

        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
            m_device->HandleDeviceLost(hr, RHIDeviceFaultOperation::Present);

        const bool occluded = hr == DXGI_STATUS_OCCLUDED;
        if (occluded != m_occluded)
        {
            m_occluded = occluded;
            RVX_RHI_INFO("DX12: the window is {}", occluded ? "covered or the display is off" : "visible again");
        }
        if (occluded && m_vsync)
        {
            // Present returns at once in this state. Keep the pace that vsync would give.
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
        }

        if (FAILED(hr))
        {
            try
            {
                if (const auto logger = Log::GetRHILogger())
                {
                    HWND window = nullptr;
                    if (FAILED(m_swapChain->GetHwnd(&window)))
                        window = nullptr;
                    LogPresentIssue(*logger, window, hr, syncInterval, presentFlags,
                                    frameSequence, surfaceGeneration, m_width, m_height);
                }
            }
            catch (...)
            {
                // Diagnostics must not change the native disposition or retirement.
            }
        }

        const RHIPresentResult result = ClassifyPresentResult(hr);
        if (result == RHIPresentResult::Failed)
        {
            return result;
        }
        m_currentBackBufferIndex = m_swapChain->GetCurrentBackBufferIndex();
        return result;
    }

    RHISwapChainResizeResult DX12SwapChain::ClassifyResizeFailure(HRESULT error,
                                                                 const char* message)
    {
        const HRESULT removedReason = m_device->GetDeviceRemovedReason();
        // INVALID_CALL from ResizeBuffers is also returned for a held buffer.
        // Only the device's removal reason can classify that case as loss.
        if (FAILED(removedReason) ||
            (error != DXGI_ERROR_INVALID_CALL && IsDX12TerminalDeviceLossReason(error)))
        {
            m_device->HandleDeviceLost(FAILED(removedReason) ? removedReason : error,
                                       RHIDeviceFaultOperation::SurfaceResize);
            return RHISwapChainResizeResult::Failed;
        }

        if (error == DXGI_ERROR_INVALID_CALL ||
            error == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE ||
            error == DXGI_STATUS_MODE_CHANGE_IN_PROGRESS)
        {
            RVX_RHI_DEBUG("{}: 0x{:08X}", message, static_cast<uint32>(error));
            return RHISwapChainResizeResult::Retry;
        }

        RVX_RHI_ERROR("{}: 0x{:08X}", message, static_cast<uint32>(error));
        return RHISwapChainResizeResult::Failed;
    }

    RHISwapChainResizeResult DX12SwapChain::Resize(uint32 width, uint32 height)
    {
        if (!m_swapChain || m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready ||
            width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        {
            return RHISwapChainResizeResult::Failed;
        }

        HWND window = nullptr;
        if (FAILED(m_swapChain->GetHwnd(&window)) || !::IsWindow(window))
        {
            return RHISwapChainResizeResult::Failed;
        }
        if (width == 0 || height == 0 || ::IsIconic(window))
        {
            return RHISwapChainResizeResult::Retry;
        }

        DXGI_SWAP_CHAIN_DESC1 nativeDesc{};
        const HRESULT descResult = m_swapChain->GetDesc1(&nativeDesc);
        if (FAILED(descResult))
        {
            return ClassifyResizeFailure(descResult, "Could not query DX12 swap chain");
        }
        const bool nativeExtentMatches = width == nativeDesc.Width && height == nativeDesc.Height;
        if (nativeExtentMatches && width == m_width && height == m_height && IsValid())
        {
            return RHISwapChainResizeResult::Applied;
        }

        // RenderContext has already resolved the old surface-generation token.
        ReleaseBackBufferResources();
        if (!nativeExtentMatches)
        {
            const HRESULT resize = m_swapChain->ResizeBuffers(
                0, width, height, DXGI_FORMAT_UNKNOWN, nativeDesc.Flags);
            if (resize != S_OK)
            {
                const auto failure = ClassifyResizeFailure(resize, "Could not resize DX12 swap chain");
                if (failure != RHISwapChainResizeResult::Retry)
                {
                    return failure;
                }
                if (nativeDesc.Width == m_width && nativeDesc.Height == m_height)
                {
                    const HRESULT restore = CreateBackBufferResources(m_width, m_height);
                    if (FAILED(restore))
                    {
                        return ClassifyResizeFailure(restore, "Could not restore DX12 back buffers");
                    }
                }
                return RHISwapChainResizeResult::Retry;
            }
        }

        const HRESULT resources = CreateBackBufferResources(width, height);
        if (FAILED(resources))
        {
            return ClassifyResizeFailure(resources, "Could not create resized DX12 back buffers");
        }
        m_width = width;
        m_height = height;
        return RHISwapChainResizeResult::Applied;
    }

    // =============================================================================
    // Factory Function
    // =============================================================================
    RHISwapChainRef CreateDX12SwapChain(DX12Device* device, const RHISwapChainDesc& desc)
    {
        Ref<DX12SwapChain> swapChain(new DX12SwapChain(device, desc));
        if (!swapChain->IsValid())
        {
            return nullptr;
        }
        return swapChain;
    }

} // namespace RVX
