#include "DX11Device.h"
#include "DX11BindingRemapper.h"
#include "DX11Resources.h"
#include "DX11Pipeline.h"
#include "DX11CommandContext.h"
#include "DX11Conversions.h"
#include "DX11SwapChain.h"
#include "DX11Upload.h"
#include "RHI/RHIPipelineValidation.h"

#include <array>

namespace RVX
{
    static_assert(sizeof(IndirectDrawIndexedCommand) ==
                      sizeof(D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS),
                  "DX11 indexed indirect execution must use the shared command layout.");

    // =============================================================================
    // Factory Function
    // =============================================================================
    std::unique_ptr<IRHIDevice> CreateDX11Device(const RHIDeviceDesc& desc)
    {
        auto device = std::make_unique<DX11Device>();
        if (!device->Initialize(desc))
        {
            RVX_RHI_ERROR("Failed to create DX11 Device");
            return nullptr;
        }
        return device;
    }

    bool IsDX11Available()
    {
        // Try to create a minimal DXGI factory to check DX11 availability
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        {
            return false;
        }

        // Try to find a DX11-capable adapter
        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
        {
            DXGI_ADAPTER_DESC1 desc;
            adapter->GetDesc1(&desc);

            // Skip software adapters
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            {
                adapter.Reset();
                continue;
            }

            // Check if adapter supports D3D11
            ComPtr<ID3D11Device> testDevice;
            D3D_FEATURE_LEVEL featureLevel;
            if (SUCCEEDED(D3D11CreateDevice(
                adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                nullptr, 0, D3D11_SDK_VERSION,
                &testDevice, &featureLevel, nullptr)))
            {
                if (featureLevel >= D3D_FEATURE_LEVEL_11_0)
                {
                    return true;
                }
            }

            adapter.Reset();
        }

        return false;
    }

    // =============================================================================
    // Constructor / Destructor
    // =============================================================================
    DX11Device::DX11Device()
    {
    }

    DX11Device::~DX11Device()
    {
        Shutdown();
    }

    // =============================================================================
    // Initialization
    // =============================================================================
    bool DX11Device::Initialize(const RHIDeviceDesc& desc)
    {
        m_runtimeStatus.store(RHIDeviceRuntimeStatus::Ready,
                              std::memory_order_release);
        m_faultClaimed.store(false, std::memory_order_release);
        m_lastFaultNativeError.store(0, std::memory_order_release);
        m_lastFaultOperation.store(RHIDeviceFaultOperation::None,
                                   std::memory_order_release);
        m_faultSequence.store(0, std::memory_order_release);
        {
            std::lock_guard lock(m_deviceFaultMutex);
            m_deviceFaultMessage.clear();
        }
        RVX_RHI_INFO("Initializing DX11 Device...");

        if (!CreateFactory())
        {
            return false;
        }

        if (!SelectAdapter(desc.preferredAdapterIndex))
        {
            return false;
        }

        if (!CreateDevice(desc.enableDebugLayer))
        {
            return false;
        }

        // Initialize debug system
        DX11Debug::Get().Initialize(m_device.Get(), desc.enableDebugLayer);

        QueryCapabilities();

        // Initialize state cache
        m_stateCache = std::make_unique<DX11StateCache>(this);

        m_initialized = true;
        RVX_RHI_INFO("DX11 Device initialized successfully");
        RVX_RHI_INFO("  Adapter: {}", m_capabilities.adapterName);
        RVX_RHI_INFO("  Feature Level: 0x{:X}", static_cast<uint32>(m_featureLevel));
        RVX_RHI_INFO("  VRAM: {} MB", m_capabilities.dedicatedVideoMemory / (1024 * 1024));

        return true;
    }

    void DX11Device::Shutdown()
    {
        if (!m_initialized) return;

        WaitIdle();

        // Clear state cache before releasing device
        if (m_stateCache)
        {
            m_stateCache->Clear();
            m_stateCache.reset();
        }

        DX11Debug::Get().Shutdown();

        m_immediateContext1.Reset();
        m_immediateContext.Reset();
        m_device5.Reset();
        m_device1.Reset();
        m_device.Reset();
        m_adapter.Reset();
        m_factory.Reset();

        m_initialized = false;
        RVX_RHI_INFO("DX11 Device shutdown complete");
    }

    // =============================================================================
    // Factory Creation
    // =============================================================================
    bool DX11Device::CreateFactory()
    {
        HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&m_factory));
        if (FAILED(hr))
        {
            RVX_RHI_ERROR("Failed to create DXGI Factory: {}", HRESULTToString(hr));
            return false;
        }
        return true;
    }

    // =============================================================================
    // Adapter Selection
    // =============================================================================
    bool DX11Device::SelectAdapter(uint32 preferredIndex)
    {
        std::vector<ComPtr<IDXGIAdapter1>> adapters;

        ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; m_factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
        {
            DXGI_ADAPTER_DESC1 desc;
            adapter->GetDesc1(&desc);

            // Skip software adapters
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            {
                adapter.Reset();
                continue;
            }

            // Check if adapter supports D3D11
            ComPtr<ID3D11Device> testDevice;
            D3D_FEATURE_LEVEL featureLevel;
            if (SUCCEEDED(D3D11CreateDevice(
                adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                nullptr, 0, D3D11_SDK_VERSION,
                &testDevice, &featureLevel, nullptr)))
            {
                if (featureLevel >= D3D_FEATURE_LEVEL_11_0)
                {
                    adapters.push_back(adapter);

                    char name[256];
                    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
                    RVX_RHI_DEBUG("Found GPU {}: {} (VRAM: {} MB)",
                        adapters.size() - 1, name, desc.DedicatedVideoMemory / (1024 * 1024));
                }
            }

            adapter.Reset();
        }

        if (adapters.empty())
        {
            RVX_RHI_ERROR("No DX11-capable GPU found");
            return false;
        }

        // Select adapter
        uint32 selectedIndex = 0;
        if (preferredIndex > 0 && preferredIndex < static_cast<uint32>(adapters.size()))
        {
            selectedIndex = preferredIndex;
        }

        m_adapter = adapters[selectedIndex];

        DXGI_ADAPTER_DESC1 selectedDesc;
        m_adapter->GetDesc1(&selectedDesc);

        char name[256];
        WideCharToMultiByte(CP_UTF8, 0, selectedDesc.Description, -1, name, sizeof(name), nullptr, nullptr);
        RVX_RHI_INFO("Selected GPU: {}", name);

        return true;
    }

    // =============================================================================
    // Device Creation
    // =============================================================================
    bool DX11Device::CreateDevice(bool enableDebugLayer)
    {
        UINT createDeviceFlags = 0;

        if (enableDebugLayer)
        {
            createDeviceFlags |= D3D11_CREATE_DEVICE_DEBUG;
            m_debugLayerEnabled = true;
            RVX_RHI_INFO("DX11 Debug Layer requested");
        }

        D3D_FEATURE_LEVEL featureLevels[] =
        {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
        };

        HRESULT hr = D3D11CreateDevice(
            m_adapter.Get(),
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            createDeviceFlags,
            featureLevels,
            _countof(featureLevels),
            D3D11_SDK_VERSION,
            &m_device,
            &m_featureLevel,
            &m_immediateContext
        );

        if (FAILED(hr) && (createDeviceFlags & D3D11_CREATE_DEVICE_DEBUG))
        {
            // Debug layer might not be installed, retry without it
            RVX_RHI_WARN("Failed to create device with debug layer, retrying without...");
            createDeviceFlags &= ~D3D11_CREATE_DEVICE_DEBUG;
            m_debugLayerEnabled = false;

            hr = D3D11CreateDevice(
                m_adapter.Get(),
                D3D_DRIVER_TYPE_UNKNOWN,
                nullptr,
                createDeviceFlags,
                featureLevels,
                _countof(featureLevels),
                D3D11_SDK_VERSION,
                &m_device,
                &m_featureLevel,
                &m_immediateContext
            );
        }

        if (FAILED(hr))
        {
            RVX_RHI_ERROR("Failed to create D3D11 device: {}", HRESULTToString(hr));
            return false;
        }

        // Get optional interfaces
        m_device->QueryInterface(IID_PPV_ARGS(&m_device1));
        m_device->QueryInterface(IID_PPV_ARGS(&m_device5));
        m_immediateContext->QueryInterface(IID_PPV_ARGS(&m_immediateContext1));

        RVX_RHI_INFO("Created D3D11 device with feature level: 0x{:X}", static_cast<uint32>(m_featureLevel));

        return true;
    }

    // =============================================================================
    // Capabilities Query
    // =============================================================================
    void DX11Device::QueryCapabilities()
    {
        m_capabilities.backendType = RHIBackendType::DX11;

        // Adapter info
        DXGI_ADAPTER_DESC1 adapterDesc;
        m_adapter->GetDesc1(&adapterDesc);

        char name[256];
        WideCharToMultiByte(CP_UTF8, 0, adapterDesc.Description, -1, name, sizeof(name), nullptr, nullptr);
        m_capabilities.adapterName = name;
        m_capabilities.dedicatedVideoMemory = adapterDesc.DedicatedVideoMemory;
        m_capabilities.sharedSystemMemory = adapterDesc.SharedSystemMemory;

        // Feature level
        m_capabilities.dx11.featureLevel = static_cast<uint32>(m_featureLevel);

        // Threading support
        D3D11_FEATURE_DATA_THREADING threadingSupport = {};
        if (SUCCEEDED(m_device->CheckFeatureSupport(
            D3D11_FEATURE_THREADING, &threadingSupport, sizeof(threadingSupport))))
        {
            m_capabilities.dx11.supportsDeferredContext = threadingSupport.DriverCommandLists == TRUE;
            RVX_RHI_DEBUG("DX11 Deferred Context support: {}",
                m_capabilities.dx11.supportsDeferredContext ? "yes" : "no");
        }

        // Common limits
        m_capabilities.maxTextureSize = 16384;
        m_capabilities.maxTextureSize2D = 16384;
        m_capabilities.maxTextureSize3D = 2048;
        m_capabilities.maxTextureSizeCube = 16384;
        m_capabilities.maxTextureArrayLayers = 2048;
        m_capabilities.maxTextureLayers = 2048;
        m_capabilities.maxColorAttachments = 8;
        m_capabilities.maxPushConstantSize = 256;

        // Feature level 11.0 is required during adapter selection, so native
        // independent MRT blend state is part of this backend baseline.
        m_capabilities.supportsIndependentColorAttachmentBlend = true;
        for (uint32 value = 1;
             value < static_cast<uint32>(RHIFormat::Count);
             ++value)
        {
            const RHIFormat format = static_cast<RHIFormat>(value);
            const DXGI_FORMAT nativeFormat = ToDXGIFormat(format);
            if (nativeFormat == DXGI_FORMAT_UNKNOWN)
            {
                continue;
            }

            UINT support = 0;
            if (FAILED(m_device->CheckFormatSupport(nativeFormat, &support)))
            {
                continue;
            }

            RHIFormatCapabilities& published =
                m_capabilities.formatCapabilities[value];
            published.colorAttachment =
                (support & D3D11_FORMAT_SUPPORT_RENDER_TARGET) != 0;
            published.colorAttachmentBlend =
                published.colorAttachment &&
                (support & D3D11_FORMAT_SUPPORT_BLENDABLE) != 0;
        }

        // Compute shader limits (DX11.0)
        m_capabilities.maxComputeWorkGroupSize[0] = 1024;
        m_capabilities.maxComputeWorkGroupSize[1] = 1024;
        m_capabilities.maxComputeWorkGroupSize[2] = 64;
        m_capabilities.maxComputeWorkGroupCount = 65535;

        // DX11 doesn't support these advanced features
        m_capabilities.supportsBindless = false;
        m_capabilities.supportsRaytracing = false;
        m_capabilities.supportsMeshShaders = false;
        m_capabilities.supportsVariableRateShading = false;
        m_capabilities.supportsComputePipeline = true;
        m_capabilities.supportsAsyncCompute = false;  // Single queue

        // Dynamic state and advanced features
        m_capabilities.supportsDepthBounds = false;             // DX11 doesn't support depth bounds
        m_capabilities.supportsDynamicLineWidth = false;        // DX11 doesn't support dynamic line width
        m_capabilities.supportsSeparateStencilRef = false;      // DX11 doesn't support separate stencil refs
        m_capabilities.supportsSplitBarrier = false;            // DX11 doesn't have explicit barriers
        m_capabilities.supportsSecondaryCommandBuffer = false;  // DX11 uses deferred context instead
        m_capabilities.indexedIndirectExecution.supportsFixedCount = true;
        m_capabilities.indexedIndirectExecution.supportsCountBuffer = false;
        m_capabilities.indexedIndirectExecution.supportsFirstInstance = true;
        m_capabilities.indexedIndirectExecution.requiresExactCommandStride = false;
        m_capabilities.indexedIndirectExecution.indexedCommandSize = sizeof(IndirectDrawIndexedCommand);
        m_capabilities.indexedIndirectExecution.minCommandStride = sizeof(IndirectDrawIndexedCommand);
        m_capabilities.indexedIndirectExecution.commandStrideAlignment = 4;
        m_capabilities.indexedIndirectExecution.argumentOffsetAlignment = 4;
        m_capabilities.indexedIndirectExecution.countOffsetAlignment = 4;
        m_capabilities.indexedIndirectExecution.maxDrawCount = UINT32_MAX;
        m_capabilities.indexedIndirectExecution.countValueSize = sizeof(uint32);
        m_capabilities.indexedIndirectExecution.requiredArgumentState = RHIResourceState::IndirectArgument;
        m_capabilities.indexedIndirectExecution.requiredCountState = RHIResourceState::IndirectArgument;
        m_capabilities.supportsIndirectDrawCount =
            m_capabilities.indexedIndirectExecution.supportsCountBuffer;
        m_capabilities.supportsDescriptorSets = true;           // Implemented through DX11 binding remapping
        m_capabilities.supportsDynamicDescriptorOffsets = m_immediateContext1 != nullptr;
        m_capabilities.maxDescriptorSets = 4;
        m_capabilities.supportsExplicitResourceBarriers = false;
        m_capabilities.emulatesResourceBarriers = true;
        m_capabilities.supportsMemoryBudgetQuery = false;       // DX11 doesn't support memory budget
        m_capabilities.supportsPersistentMapping = false;       // DX11 doesn't support persistent mapping
        m_capabilities.supportsExplicitHeapManagement = false;  // DX11 backend has no explicit heap API
        // D3D11 exposes the timestamp frequency through a disjoint query that
        // must execute on the immediate (Graphics) context.  Device startup
        // cannot publish that observation without submitting work, so retain
        // the query implementation but do not make a device-wide capability
        // claim or fabricate a frequency.
        m_capabilities.supportsTimestampQueries = false;
        m_capabilities.timestampFrequency = 0;
        m_capabilities.supportsOcclusionQueries = true;
        m_capabilities.supportsPipelineStatisticsQueries = true;
        m_capabilities.supportsHostFenceSignal = false;
        m_capabilities.supportsDefaultQueueFenceSignal = true;
        m_capabilities.supportsExplicitQueueFenceSignal = false;
        m_capabilities.supportsQueueFenceWait = false;
        m_capabilities.supportsMultiQueueBatchSubmit = false;
        m_capabilities.emulatesQueueFences = true;
        m_capabilities.queueTopology.completionMode = RHIQueueCompletionMode::CompatibilityWaitIdle;
        m_capabilities.queueTopology.logicalQueueDomains = {
            GPUQueueDomain::Graphics,
            GPUQueueDomain::Graphics,
            GPUQueueDomain::Graphics,
        };
        m_capabilities.queueTopology.activeDomainCount = 1;

        // Set threading mode
        m_capabilities.dx11.threadingMode = DX11ThreadingMode::SingleThreaded;
        m_capabilities.dx11.minDrawCallsForMultithread = 500;
        m_threadingMode = DX11ThreadingMode::SingleThreaded;
    }

    // =============================================================================
    // Frame Management
    // =============================================================================
    void DX11Device::BeginFrame()
    {
        if (QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            return;
        }
        DX11Debug::Get().BeginFrame(m_totalFrameCount);
    }

    void DX11Device::EndFrame()
    {
        if (QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            return;
        }
        DX11Debug::Get().EndFrame();

        m_frameIndex = (m_frameIndex + 1) % DX11_MAX_FRAME_COUNT;
        m_totalFrameCount++;
    }

    void DX11Device::WaitIdle()
    {
        if (m_immediateContext &&
            QueryRuntimeStatus() == RHIDeviceRuntimeStatus::Ready)
        {
            m_immediateContext->Flush();
        }
    }

    RHIDeviceRuntimeStatus DX11Device::QueryRuntimeStatus() const noexcept
    {
        const RHIDeviceRuntimeStatus published =
            m_runtimeStatus.load(std::memory_order_acquire);
        if (published != RHIDeviceRuntimeStatus::Ready)
        {
            return published;
        }
        if (m_device)
        {
            const HRESULT reason = m_device->GetDeviceRemovedReason();
            if (FAILED(reason))
            {
                const_cast<DX11Device*>(this)->ReportRuntimeFailure(
                    reason,
                    RHIDeviceFaultOperation::Context,
                    "DX11 device removal detected while polling runtime status");
                return m_runtimeStatus.load(std::memory_order_acquire);
            }
        }
        return RHIDeviceRuntimeStatus::Ready;
    }

    RHIDeviceFault DX11Device::GetLastDeviceFault() const
    {
        RHIDeviceFault fault;
        fault.status = QueryRuntimeStatus();
        fault.operation =
            m_lastFaultOperation.load(std::memory_order_acquire);
        fault.backend = RHIBackendType::DX11;
        fault.nativeError =
            m_lastFaultNativeError.load(std::memory_order_acquire);
        fault.sequence = m_faultSequence.load(std::memory_order_acquire);
        {
            std::lock_guard lock(m_deviceFaultMutex);
            fault.message = m_deviceFaultMessage;
        }
        if (fault.IsFailure() && fault.nativeError == 0 && m_device)
        {
            fault.nativeError = static_cast<uint32>(
                m_device->GetDeviceRemovedReason());
        }
        return fault;
    }

    void DX11Device::ReportRuntimeFailure(
        HRESULT reason,
        RHIDeviceFaultOperation operation,
        const char* message) noexcept
    {
        bool expected = false;
        const RHIDeviceRuntimeStatus terminalStatus =
            reason == DXGI_ERROR_DEVICE_REMOVED ||
                    reason == DXGI_ERROR_DEVICE_RESET ||
                    reason == DXGI_ERROR_DEVICE_HUNG
                ? RHIDeviceRuntimeStatus::DeviceLost
                : RHIDeviceRuntimeStatus::FatalError;
        if (!m_faultClaimed.compare_exchange_strong(
                expected,
                true,
                std::memory_order_acq_rel))
        {
            return;
        }
        m_lastFaultNativeError.store(static_cast<uint32>(reason),
                                     std::memory_order_release);
        m_lastFaultOperation.store(operation, std::memory_order_release);
        m_faultSequence.store(1, std::memory_order_release);
        try
        {
            std::lock_guard lock(m_deviceFaultMutex);
            m_deviceFaultMessage = message != nullptr
                                       ? message
                                       : "DX11 device or immediate context failed";
        }
        catch (...)
        {
            // Failure publication must remain noexcept even if diagnostic
            // storage cannot allocate. The numeric fault remains authoritative.
        }
        m_runtimeStatus.store(terminalStatus, std::memory_order_release);
    }

    // =============================================================================
    // Deferred Context
    // =============================================================================
    ComPtr<ID3D11DeviceContext> DX11Device::CreateDeferredContext()
    {
        ComPtr<ID3D11DeviceContext> deferredContext;
        HRESULT hr = m_device->CreateDeferredContext(0, &deferredContext);
        if (FAILED(hr))
        {
            RVX_RHI_ERROR("Failed to create deferred context: {}", HRESULTToString(hr));
            return nullptr;
        }
        return deferredContext;
    }

    // =============================================================================
    // Resource Creation
    // =============================================================================
    RHIBufferRef DX11Device::CreateBuffer(const RHIBufferDesc& desc)
    {
        auto buffer = MakeRef<DX11Buffer>(this, desc);
        if (!buffer->GetBuffer())
        {
            return nullptr;
        }
        return buffer;
    }

    RHITextureRef DX11Device::CreateTexture(const RHITextureDesc& desc)
    {
        auto texture = MakeRef<DX11Texture>(this, desc);
        if (!texture->GetResource())
        {
            return nullptr;
        }
        return texture;
    }

    RHITextureViewRef DX11Device::CreateTextureView(RHITexture* texture, const RHITextureViewDesc& desc)
    {
        if (!texture)
        {
            RVX_RHI_ERROR("DX11: Cannot create texture view from null texture");
            return nullptr;
        }
        if (!IsTextureViewTypeCompatible(texture->GetUsage(), texture->GetFormat(), desc))
        {
            RVX_RHI_ERROR("DX11: Cannot create {} texture view for texture usage {} format {}",
                          GetTextureViewTypeName(desc.type),
                          static_cast<uint32>(texture->GetUsage()),
                          static_cast<uint32>(desc.format == RHIFormat::Unknown ? texture->GetFormat() : desc.format));
            return nullptr;
        }

        auto view = MakeRef<DX11TextureView>(this, texture, desc);
        const bool nativeViewCreated =
            (desc.type == RHITextureViewType::ShaderResource && view->GetSRV()) ||
            (desc.type == RHITextureViewType::RenderTarget && view->GetRTV()) ||
            (desc.type == RHITextureViewType::DepthStencil && view->GetDSV()) ||
            (desc.type == RHITextureViewType::UnorderedAccess && view->GetUAV());
        if (!nativeViewCreated)
        {
            RVX_RHI_ERROR("DX11: Failed to create native {} texture view",
                          GetTextureViewTypeName(desc.type));
            return nullptr;
        }

        return view;
    }

    RHISamplerRef DX11Device::CreateSampler(const RHISamplerDesc& desc)
    {
        auto sampler = MakeRef<DX11Sampler>(this, desc);
        if (!sampler->GetSampler())
        {
            return nullptr;
        }
        return sampler;
    }

    RHIShaderRef DX11Device::CreateShader(const RHIShaderDesc& desc)
    {
        auto shader = MakeRef<DX11Shader>(this, desc);
        // Check if shader was created based on stage
        bool valid = false;
        switch (desc.stage)
        {
            case RHIShaderStage::Vertex:   valid = shader->GetVertexShader() != nullptr; break;
            case RHIShaderStage::Pixel:    valid = shader->GetPixelShader() != nullptr; break;
            case RHIShaderStage::Geometry: valid = shader->GetGeometryShader() != nullptr; break;
            case RHIShaderStage::Hull:     valid = shader->GetHullShader() != nullptr; break;
            case RHIShaderStage::Domain:   valid = shader->GetDomainShader() != nullptr; break;
            case RHIShaderStage::Compute:  valid = shader->GetComputeShader() != nullptr; break;
            default: break;
        }
        if (!valid)
        {
            return nullptr;
        }
        return shader;
    }

    // =============================================================================
    // Heap Management - DX11 doesn't support this
    // =============================================================================
    RHIHeapRef DX11Device::CreateHeap(const RHIHeapDesc& desc)
    {
        RVX_RHI_WARN("DX11 does not support explicit heap management");
        (void)desc;
        return nullptr;
    }

    RHITextureRef DX11Device::CreatePlacedTexture(RHIHeap* heap, uint64 offset, const RHITextureDesc& desc)
    {
        RVX_RHI_WARN("DX11 does not support placed textures, creating standalone texture");
        (void)heap;
        (void)offset;
        return CreateTexture(desc);
    }

    RHIBufferRef DX11Device::CreatePlacedBuffer(RHIHeap* heap, uint64 offset, const RHIBufferDesc& desc)
    {
        RVX_RHI_WARN("DX11 does not support placed buffers, creating standalone buffer");
        (void)heap;
        (void)offset;
        return CreateBuffer(desc);
    }

    IRHIDevice::MemoryRequirements DX11Device::GetTextureMemoryRequirements(const RHITextureDesc& desc)
    {
        // DX11 doesn't expose memory requirements, estimate based on format
        uint64 size = desc.width * desc.height * GetFormatBytesPerPixel(desc.format);
        size *= desc.arraySize * desc.mipLevels;
        return { size, 256 };
    }

    IRHIDevice::MemoryRequirements DX11Device::GetBufferMemoryRequirements(const RHIBufferDesc& desc)
    {
        return { desc.size, 16 };
    }

    // =============================================================================
    // Pipeline Creation
    // =============================================================================
    RHIDescriptorSetLayoutRef DX11Device::CreateDescriptorSetLayout(const RHIDescriptorSetLayoutDesc& desc)
    {
        auto validation = ValidateRHIDescriptorSetLayoutCapabilities(
            desc,
            GetCapabilities());
        if (!validation)
        {
            RVX_RHI_ERROR("DX11 descriptor set layout creation failed: {} (binding {})",
                          validation.message,
                          validation.binding);
            return nullptr;
        }
        return MakeRef<DX11DescriptorSetLayout>(this, desc);
    }

    namespace
    {
        // FXC flattens SRV arrays into neighboring registers within a set.
        // The shared layout validator accepts independent binding numbers, so
        // check physical ranges here, where the set and remapper are known.
        bool ValidateSampledArraySlots(const RHIPipelineLayoutDesc& desc)
        {
            bool hasArray = false;
            for (const auto* layout : desc.setLayouts)
                for (const auto& entry : layout->GetEntries())
                    hasArray |= entry.type == RHIBindingType::SampledTexture && entry.count > 1;
            if (!hasArray)
                return true;

            // A scalar outside its partition could otherwise fall back to
            // an absolute register number in a different set's array.
            const auto& remapper = DX11BindingRemapper::Get();
            std::array<bool, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> used{};
            for (uint32 set = 0; set < desc.setLayouts.size(); ++set)
            {
                const auto& range = remapper.GetSlotAssignment(set);
                for (const auto& entry : desc.setLayouts[set]->GetEntries())
                {
                    if (entry.type != RHIBindingType::SampledTexture &&
                        entry.type != RHIBindingType::ShaderResourceBuffer &&
                        entry.type != RHIBindingType::CombinedTextureSampler &&
                        entry.type != RHIBindingType::StorageBuffer &&
                        entry.type != RHIBindingType::DynamicStorageBuffer)
                        continue;

                    const uint64 end = uint64{entry.binding} + entry.count;
                    if (end > range.srvSlotCount || uint64{range.srvSlotBase} + end > used.size())
                        return false;
                    // Storage buffers normally bind a UAV. Only an actual
                    // SRV fallback can collide with a texture in this set.
                    if (entry.type == RHIBindingType::StorageBuffer ||
                        entry.type == RHIBindingType::DynamicStorageBuffer)
                        continue;
                    for (uint32 i = 0; i < entry.count; ++i)
                    {
                        const uint32 slot = remapper.GetSRVSlot(set, entry.binding + i);
                        if (slot >= used.size() || used[slot])
                            return false;
                        used[slot] = true;
                    }
                }
            }
            return true;
        }
    }

    RHIPipelineLayoutRef DX11Device::CreatePipelineLayout(const RHIPipelineLayoutDesc& desc)
    {
        auto validation = ValidateRHIPipelineLayoutDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR("DX11 pipeline layout creation failed: {}", validation.message);
            return nullptr;
        }
        if (!ValidateSampledArraySlots(desc))
        {
            RVX_RHI_ERROR("DX11: sampled texture array overlaps an SRV or exceeds its set range");
            return nullptr;
        }
        return MakeRef<DX11PipelineLayout>(this, desc);
    }

    RHIPipelineRef DX11Device::CreateGraphicsPipeline(const RHIGraphicsPipelineDesc& desc)
    {
        const RHIPipelineValidationResult validation =
            ValidateRHIGraphicsPipelineDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR(
                "DX11 graphics pipeline preflight failed: {}",
                FormatRHIPipelineValidationResult(validation));
            return nullptr;
        }
        const RHIPipelineValidationResult capabilityValidation =
            ValidateRHIGraphicsPipelineCapabilities(desc, m_capabilities);
        if (!capabilityValidation)
        {
            RVX_RHI_ERROR(
                "DX11 graphics pipeline capability preflight failed: {}",
                FormatRHIPipelineValidationResult(capabilityValidation));
            return nullptr;
        }
        auto pipeline = MakeRef<DX11GraphicsPipeline>(this, desc);
        if (!pipeline->IsValid())
        {
            RVX_RHI_ERROR(
                "DX11 graphics pipeline creation failed because one or more native state objects are unavailable");
            return nullptr;
        }
        return pipeline;
    }

    RHIPipelineRef DX11Device::CreateComputePipeline(const RHIComputePipelineDesc& desc)
    {
        return MakeRef<DX11ComputePipeline>(this, desc);
    }

    RHIDescriptorSetRef DX11Device::CreateDescriptorSet(const RHIDescriptorSetDesc& desc)
    {
        auto validation = ValidateRHIDescriptorSetDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR("DX11 descriptor set creation failed: {} (binding {})",
                          validation.message,
                          validation.binding);
            return nullptr;
        }
        for (const auto& entry : desc.layout->GetEntries())
        {
            if (entry.type != RHIBindingType::SampledTexture || entry.count <= 1)
                continue;
            const uint64 end = uint64{entry.binding} + entry.count;
            for (const auto& binding : desc.bindings)
            {
                if (!binding.buffer || binding.binding < entry.binding || binding.binding >= end)
                    continue;
                const auto* bufferEntry = FindRHIBindingLayoutEntry(*desc.layout, binding.binding);
                if (bufferEntry->type == RHIBindingType::StorageBuffer ||
                    bufferEntry->type == RHIBindingType::DynamicStorageBuffer)
                {
                    const auto* buffer = dynamic_cast<const DX11Buffer*>(binding.buffer);
                    if (!buffer || !buffer->GetUAV())
                    {
                        RVX_RHI_ERROR("DX11: storage fallback would overwrite a sampled texture array");
                        return nullptr;
                    }
                }
            }
        }
        return MakeRef<DX11DescriptorSet>(this, desc);
    }

    // =============================================================================
    // Query Pool
    // =============================================================================
    RHIQueryPoolRef DX11Device::CreateQueryPool(const RHIQueryPoolDesc& desc)
    {
        const RHIQueryValidationResult validation = ValidateRHIQueryPoolDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR("DX11 query pool creation rejected: {}", validation.message);
            return nullptr;
        }

        if (desc.type == RHIQueryType::Timestamp &&
            !m_capabilities.supportsTimestampQueries)
        {
            RVX_RHI_ERROR("DX11 timestamp query creation rejected because Graphics timestamp support is not published");
            return nullptr;
        }

        return MakeRef<DX11QueryPool>(this, desc);
    }

    // =============================================================================
    // Command Context
    // =============================================================================
    RHICommandContextRef DX11Device::CreateCommandContext(RHICommandQueueType type)
    {
        // DX11 only has one queue, all work goes through immediate/deferred context
        return MakeRef<DX11CommandContext>(this, type);
    }

    uint64 DX11Device::SubmitCommandContext(RHICommandContext* context, RHIFence* signalFence)
    {
        if (!context) return 0;

        auto* dx11Context = static_cast<DX11CommandContext*>(context);
        dx11Context->Submit();

        uint64 submittedValue = 0;
        if (signalFence)
        {
            auto* dx11Fence = static_cast<DX11Fence*>(signalFence);
            submittedValue = dx11Fence->AllocateSignalValue();
            dx11Fence->Signal(submittedValue);
        }
        const HRESULT status = m_device->GetDeviceRemovedReason();
        if (FAILED(status))
        {
            ReportRuntimeFailure(
                status,
                RHIDeviceFaultOperation::CommandSubmission,
                "DX11 device was removed during command submission");
            return 0;
        }
        return submittedValue;
    }

    uint64 DX11Device::SubmitCommandContexts(std::span<RHICommandContext* const> contexts, RHIFence* signalFence)
    {
        bool submittedAny = false;
        for (auto* context : contexts)
        {
            if (context)
            {
                auto* dx11Context = static_cast<DX11CommandContext*>(context);
                dx11Context->Submit();
                submittedAny = true;
            }
        }

        if (!submittedAny)
        {
            return 0;
        }

        uint64 submittedValue = 0;
        if (signalFence)
        {
            auto* dx11Fence = static_cast<DX11Fence*>(signalFence);
            submittedValue = dx11Fence->AllocateSignalValue();
            dx11Fence->Signal(submittedValue);
        }
        const HRESULT status = m_device->GetDeviceRemovedReason();
        if (FAILED(status))
        {
            ReportRuntimeFailure(
                status,
                RHIDeviceFaultOperation::CommandSubmission,
                "DX11 device was removed during batched command submission");
            return 0;
        }
        return submittedValue;
    }

    // =============================================================================
    // SwapChain
    // =============================================================================
    RHISwapChainRef DX11Device::CreateSwapChain(const RHISwapChainDesc& desc)
    {
        auto swapChain = MakeRef<DX11SwapChain>(this, desc);
        if (!swapChain->GetSwapChain())
        {
            return nullptr;
        }
        return swapChain;
    }

    // =============================================================================
    // Synchronization
    // =============================================================================
    RHIFenceRef DX11Device::CreateFence(uint64 initialValue)
    {
        return MakeRef<DX11Fence>(this, initialValue);
    }

    void DX11Device::WaitForFence(RHIFence* fence, uint64 value)
    {
        if (fence)
        {
            fence->Wait(value, UINT64_MAX);
        }
    }

    // =============================================================================
    // Upload Resources
    // =============================================================================
    RHIStagingBufferRef DX11Device::CreateStagingBuffer(const RHIStagingBufferDesc& desc)
    {
        return CreateDX11StagingBuffer(this, desc);
    }

    RHIRingBufferRef DX11Device::CreateRingBuffer(const RHIRingBufferDesc& desc)
    {
        return CreateDX11RingBuffer(this, desc);
    }

    // =============================================================================
    // Memory Statistics
    // =============================================================================
    RHIMemoryStats DX11Device::GetMemoryStats() const
    {
        RHIMemoryStats stats = {};
        // DX11 doesn't provide detailed memory statistics
        // Return capabilities-based estimates
        stats.budgetBytes = m_capabilities.dedicatedVideoMemory;
        return stats;
    }

    // =============================================================================
    // Debug Resource Groups
    // =============================================================================
    void DX11Device::BeginResourceGroup(const char* name)
    {
        (void)name;
        // DX11 doesn't have native resource grouping
    }

    void DX11Device::EndResourceGroup()
    {
        // No-op for DX11
    }

} // namespace RVX
