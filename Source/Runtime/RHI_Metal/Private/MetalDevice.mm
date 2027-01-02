#include "MetalDevice.h"
#include "MetalConversions.h"
#include "MetalResources.h"
#include "MetalCommandContext.h"
#include "MetalPipeline.h"
#include "MetalSwapChain.h"
#include "MetalSynchronization.h"
#include "MetalQuery.h"
#include "MetalUpload.h"
#include "RHI/RHIPipelineValidation.h"

#include <algorithm>
#include <thread>
#include <utility>

namespace RVX
{
    namespace
    {
        [[nodiscard]] bool IsConservativeMetalColorAttachmentFormat(
            RHIFormat format) noexcept
        {
            return ToMTLPixelFormat(format) != MTLPixelFormatInvalid &&
                   !IsDepthFormat(format) && !IsCompressedFormat(format) &&
                   format != RHIFormat::RGB32_FLOAT &&
                   format != RHIFormat::RGB32_UINT &&
                   format != RHIFormat::RGB32_SINT;
        }

        [[nodiscard]] bool IsConservativeMetalBlendableFormat(
            RHIFormat format) noexcept
        {
            switch (format)
            {
                case RHIFormat::R8_UNORM:
                case RHIFormat::R8_SNORM:
                case RHIFormat::R16_FLOAT:
                case RHIFormat::R16_UNORM:
                case RHIFormat::RG8_UNORM:
                case RHIFormat::RG8_SNORM:
                case RHIFormat::RG16_FLOAT:
                case RHIFormat::RG16_UNORM:
                case RHIFormat::RGBA8_UNORM:
                case RHIFormat::RGBA8_UNORM_SRGB:
                case RHIFormat::RGBA8_SNORM:
                case RHIFormat::BGRA8_UNORM:
                case RHIFormat::BGRA8_UNORM_SRGB:
                case RHIFormat::RGB10A2_UNORM:
                case RHIFormat::RG11B10_FLOAT:
                case RHIFormat::RGBA16_FLOAT:
                case RHIFormat::RGBA16_UNORM:
                    return true;
                default:
                    return false;
            }
        }
    } // namespace

    // =============================================================================
    // Factory Function
    // =============================================================================
    std::unique_ptr<IRHIDevice> CreateMetalDevice(const RHIDeviceDesc& desc)
    {
        return std::make_unique<MetalDevice>(desc);
    }

    // =============================================================================
    // MetalDevice Implementation
    // =============================================================================
    MetalDevice::MetalDevice(const RHIDeviceDesc& desc)
    {
        m_faultState->fenceWait.status.store(RHIDeviceRuntimeStatus::Ready,
                                   std::memory_order_release);
        m_faultState->claimed.store(false, std::memory_order_release);
        // Get the default Metal device
        m_device = MTLCreateSystemDefaultDevice();
        if (!m_device)
        {
            RVX_RHI_ERROR("Failed to create Metal device - no Metal-capable GPU found");
            return;
        }

        RVX_RHI_INFO("Created Metal device: {}", [[m_device name] UTF8String]);

        // Create command queue
        m_commandQueue = [m_device newCommandQueue];
        if (!m_commandQueue)
        {
            RVX_RHI_ERROR("Failed to create Metal command queue");
            m_device = nil;
            return;
        }

        // Query device capabilities
        QueryCapabilities();

        // Create frame synchronization semaphore for triple buffering
        m_frameSemaphore = dispatch_semaphore_create(kMetalMaxFramesInFlight);

        RVX_RHI_INFO("Metal backend initialized successfully (max {} frames in flight)", kMetalMaxFramesInFlight);
    }

    MetalDevice::~MetalDevice()
    {
        EndFrame();
        WaitIdle();

        // Each installed completion handler owns a reference to the semaphore.
        m_frameSemaphore = nullptr;

        m_commandQueue = nil;
        m_device = nil;
    }

    void MetalDevice::QueryCapabilities()
    {
        m_capabilities.backendType = RHIBackendType::Metal;
        m_capabilities.adapterName = [[m_device name] UTF8String];

        // Basic limits
        m_capabilities.maxTextureSize = 16384;
        m_capabilities.maxTextureSize2D = 16384;
        m_capabilities.maxTextureSize3D = 2048;
        m_capabilities.maxTextureSizeCube = 16384;
        m_capabilities.maxTextureArrayLayers = 2048;
        m_capabilities.maxColorAttachments = 8;
        m_capabilities.supportsIndependentColorAttachmentBlend = true;
        for (uint32 value = 1;
             value < static_cast<uint32>(RHIFormat::Count);
             ++value)
        {
            const RHIFormat format = static_cast<RHIFormat>(value);
            RHIFormatCapabilities& published =
                m_capabilities.formatCapabilities[value];
            published.colorAttachment =
                IsConservativeMetalColorAttachmentFormat(format);
            published.colorAttachmentBlend =
                published.colorAttachment &&
                IsConservativeMetalBlendableFormat(format);
        }

        // Compute limits
        m_capabilities.maxComputeWorkGroupSize[0] = 1024;
        m_capabilities.maxComputeWorkGroupSize[1] = 1024;
        m_capabilities.maxComputeWorkGroupSize[2] = 1024;

        // Feature detection
        m_capabilities.supportsComputePipeline = true;
        m_capabilities.supportsAsyncCompute = false;

        // Check for raytracing support (Apple Silicon)
        if (@available(macOS 11.0, iOS 14.0, *))
        {
            m_capabilities.supportsRaytracing = [m_device supportsRaytracing];
        }

        // Dynamic state and advanced features
        m_capabilities.supportsDepthBounds = false;             // Metal doesn't support depth bounds
        m_capabilities.supportsDynamicLineWidth = false;        // Metal doesn't support dynamic line width
        m_capabilities.supportsSeparateStencilRef = true;       // Metal supports separate stencil refs
        m_capabilities.supportsSplitBarrier = false;            // Metal uses automatic barriers
        m_capabilities.supportsSecondaryCommandBuffer = true;   // Metal supports parallel encoders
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
        m_capabilities.supportsDescriptorSets = true;           // Implemented through Metal binding metadata
        m_capabilities.supportsDynamicDescriptorOffsets = true;
        m_capabilities.maxDescriptorSets = 4;
        m_capabilities.supportsExplicitResourceBarriers = true;
        m_capabilities.emulatesResourceBarriers = false;
        m_capabilities.supportsMemoryBudgetQuery = true;        // Metal supports memory budget
        m_capabilities.supportsPersistentMapping = true;        // Metal supports persistent mapping
        m_capabilities.supportsExplicitHeapManagement = true;   // Metal heaps are implemented
        m_capabilities.supportsHostFenceSignal = true;
        m_capabilities.supportsDefaultQueueFenceSignal = true;
        m_capabilities.supportsExplicitQueueFenceSignal = false;
        m_capabilities.supportsQueueFenceWait = false;
        m_capabilities.supportsMultiQueueBatchSubmit = false;
        m_capabilities.emulatesQueueFences = false;
        m_capabilities.queueTopology.completionMode = RHIQueueCompletionMode::NativeTimeline;
        m_capabilities.queueTopology.logicalQueueDomains = {
            GPUQueueDomain::Graphics,
            GPUQueueDomain::Graphics,
            GPUQueueDomain::Graphics,
        };
        m_capabilities.queueTopology.activeDomainCount = 1;

        RVX_RHI_INFO("Metal Capabilities:");
        RVX_RHI_INFO("  Adapter: {}", m_capabilities.adapterName);
        RVX_RHI_INFO("  Raytracing: {}", m_capabilities.supportsRaytracing ? "Yes" : "No");
    }

    // =============================================================================
    // Resource Creation
    // =============================================================================
    RHIBufferRef MetalDevice::CreateBuffer(const RHIBufferDesc& desc)
    {
        return MakeRef<MetalBuffer>(m_device, desc);
    }

    RHITextureRef MetalDevice::CreateTexture(const RHITextureDesc& desc)
    {
        return MakeRef<MetalTexture>(m_device, desc);
    }

    RHITextureViewRef MetalDevice::CreateTextureView(RHITexture* texture, const RHITextureViewDesc& desc)
    {
        if (!texture)
        {
            RVX_RHI_ERROR("Metal: Cannot create texture view from null texture");
            return nullptr;
        }
        if (!IsTextureViewTypeCompatible(texture->GetUsage(), texture->GetFormat(), desc))
        {
            RVX_RHI_ERROR("Metal: Cannot create {} texture view for texture usage {} format {}",
                          GetTextureViewTypeName(desc.type),
                          static_cast<uint32>(texture->GetUsage()),
                          static_cast<uint32>(desc.format == RHIFormat::Unknown ? texture->GetFormat() : desc.format));
            return nullptr;
        }

        auto view = MakeRef<MetalTextureView>(static_cast<MetalTexture*>(texture), desc);
        if (!view->GetMTLTexture())
        {
            RVX_RHI_ERROR("Metal: Failed to create native {} texture view",
                          GetTextureViewTypeName(desc.type));
            return nullptr;
        }
        return view;
    }

    RHIDeviceRuntimeStatus MetalDevice::QueryRuntimeStatus() const noexcept
    {
        return m_faultState->fenceWait.status.load(std::memory_order_acquire);
    }

    RHIDeviceFault MetalDevice::GetLastDeviceFault() const
    {
        RHIDeviceFault fault;
        fault.status = QueryRuntimeStatus();
        fault.operation =
            m_faultState->operation.load(std::memory_order_acquire);
        fault.backend = RHIBackendType::Metal;
        fault.nativeError =
            m_faultState->nativeError.load(std::memory_order_acquire);
        fault.sequence =
            m_faultState->sequence.load(std::memory_order_acquire);
        if (fault.IsFailure())
        {
            fault.message =
                "Metal command buffer completed with a terminal GPU error";
        }
        return fault;
    }

    void MetalDevice::ObserveCommandBuffer(
        id<MTLCommandBuffer> commandBuffer,
        RHIDeviceFaultOperation operation) noexcept
    {
        if (commandBuffer == nil)
        {
            PublishRuntimeFault(m_faultState,
                                RHIDeviceRuntimeStatus::FatalError,
                                0,
                                operation);
            return;
        }

        // Register only after preflight and immediately before commit. Non-nil
        // command buffers are observed while the submit lock is held.
        const auto faultState = m_faultState;
        const auto frameSlot = m_frameSlot;
        const dispatch_group_t pending = m_pendingSubmissions;
        dispatch_group_enter(pending);
        const dispatch_semaphore_t semaphore = frameSlot ? m_frameSemaphore : nullptr;
        if (frameSlot)
        {
            frameSlot->TrackSubmission();
        }
        [commandBuffer addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
            if (buffer.status == MTLCommandBufferStatusError)
            {
                const NSInteger nativeCode =
                    buffer.error != nil ? buffer.error.code : 0;
                PublishRuntimeFault(
                    faultState,
                    RHIDeviceRuntimeStatus::DeviceLost,
                    static_cast<uint32>(nativeCode),
                    operation);
            }
            else
            {
                faultState->fenceWait.changed.notify_all();
            }

            // Publish the fault before a successor can acquire this slot.
            if (frameSlot && frameSlot->CompleteSubmission())
            {
                dispatch_semaphore_signal(semaphore);
            }
            dispatch_group_leave(pending);
        }];
    }

    void MetalDevice::PublishRuntimeFault(
        const std::shared_ptr<RuntimeFaultState>& faultState,
        RHIDeviceRuntimeStatus status,
        uint32 nativeError,
        RHIDeviceFaultOperation operation) noexcept
    {
        if (faultState == nullptr)
        {
            return;
        }
        bool expected = false;
        if (!faultState->claimed.compare_exchange_strong(
                expected, true, std::memory_order_acq_rel))
        {
            // The winner publishes only atomics. A competing error callback
            // must not return a slot before the first fault is visible.
            while (faultState->fenceWait.status.load(std::memory_order_acquire) ==
                   RHIDeviceRuntimeStatus::Ready)
            {
                std::this_thread::yield();
            }
            return;
        }

        // Completion handlers publish only compact lock-free state. Rich
        // diagnostics are materialized later by GetLastDeviceFault().
        faultState->nativeError.store(nativeError,
                                      std::memory_order_release);
        faultState->operation.store(operation,
                                    std::memory_order_release);
        faultState->sequence.store(1, std::memory_order_release);
        faultState->fenceWait.status.store(status, std::memory_order_release);
        faultState->fenceWait.changed.notify_all();
    }

    RHISamplerRef MetalDevice::CreateSampler(const RHISamplerDesc& desc)
    {
        return MakeRef<MetalSampler>(m_device, desc);
    }

    RHIShaderRef MetalDevice::CreateShader(const RHIShaderDesc& desc)
    {
        return MakeRef<MetalShader>(m_device, desc);
    }

    // =============================================================================
    // Heap Management
    // =============================================================================
    RHIHeapRef MetalDevice::CreateHeap(const RHIHeapDesc& desc)
    {
        return MakeRef<MetalHeap>(m_device, desc);
    }

    RHITextureRef MetalDevice::CreatePlacedTexture(RHIHeap* heap, uint64 offset, const RHITextureDesc& desc)
    {
        auto* metalHeap = static_cast<MetalHeap*>(heap);
        if (!metalHeap || !metalHeap->GetMTLHeap())
        {
            RVX_RHI_ERROR("CreatePlacedTexture: Invalid heap");
            return nullptr;
        }
        return MakeRef<MetalTexture>(metalHeap->GetMTLHeap(), offset, desc);
    }

    RHIBufferRef MetalDevice::CreatePlacedBuffer(RHIHeap* heap, uint64 offset, const RHIBufferDesc& desc)
    {
        auto* metalHeap = static_cast<MetalHeap*>(heap);
        if (!metalHeap || !metalHeap->GetMTLHeap())
        {
            RVX_RHI_ERROR("CreatePlacedBuffer: Invalid heap");
            return nullptr;
        }
        return MakeRef<MetalBuffer>(metalHeap->GetMTLHeap(), offset, desc);
    }

    IRHIDevice::MemoryRequirements MetalDevice::GetTextureMemoryRequirements(const RHITextureDesc& desc)
    {
        MemoryRequirements reqs;

        // Create a temporary texture descriptor to query actual requirements
        MTLTextureDescriptor* texDesc = [[MTLTextureDescriptor alloc] init];

        // Set texture type
        switch (desc.dimension)
        {
            case RHITextureDimension::Texture1D:
                texDesc.textureType = MTLTextureType1D;
                break;
            case RHITextureDimension::Texture2D:
                if (desc.arraySize > 1)
                    texDesc.textureType = MTLTextureType2DArray;
                else if (static_cast<uint32>(desc.sampleCount) > 1)
                    texDesc.textureType = MTLTextureType2DMultisample;
                else
                    texDesc.textureType = MTLTextureType2D;
                break;
            case RHITextureDimension::Texture3D:
                texDesc.textureType = MTLTextureType3D;
                break;
            case RHITextureDimension::TextureCube:
                texDesc.textureType = desc.arraySize > 1 ? MTLTextureTypeCubeArray : MTLTextureTypeCube;
                break;
        }

        texDesc.pixelFormat = ToMTLPixelFormat(desc.format);
        texDesc.width = desc.width;
        texDesc.height = desc.height;
        texDesc.depth = desc.depth;
        texDesc.mipmapLevelCount = desc.mipLevels;
        texDesc.arrayLength = desc.arraySize;
        texDesc.sampleCount = static_cast<NSUInteger>(desc.sampleCount);
        texDesc.storageMode = MTLStorageModePrivate;

        // Query actual size and alignment from Metal (available since macOS 10.13, iOS 10.0)
        MTLSizeAndAlign sizeAndAlign = [m_device heapTextureSizeAndAlignWithDescriptor:texDesc];

        reqs.size = sizeAndAlign.size;
        reqs.alignment = sizeAndAlign.align;
        return reqs;
    }

    IRHIDevice::MemoryRequirements MetalDevice::GetBufferMemoryRequirements(const RHIBufferDesc& desc)
    {
        MemoryRequirements reqs;

        // Determine storage mode based on memory type
        MTLResourceOptions options = MTLResourceStorageModePrivate;
        switch (desc.memoryType)
        {
            case RHIMemoryType::Default:
                options = MTLResourceStorageModePrivate;
                break;
            case RHIMemoryType::Upload:
                options = MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined;
                break;
            case RHIMemoryType::Readback:
                options = MTLResourceStorageModeShared;
                break;
        }

        // Query actual size and alignment from Metal (available since macOS 10.13, iOS 10.0)
        MTLSizeAndAlign sizeAndAlign = [m_device heapBufferSizeAndAlignWithLength:desc.size options:options];

        reqs.size = sizeAndAlign.size;
        reqs.alignment = sizeAndAlign.align;
        return reqs;
    }

    // =============================================================================
    // Pipeline Creation
    // =============================================================================
    RHIDescriptorSetLayoutRef MetalDevice::CreateDescriptorSetLayout(const RHIDescriptorSetLayoutDesc& desc)
    {
        auto validation = ValidateRHIDescriptorSetLayoutCapabilities(
            desc,
            GetCapabilities());
        if (!validation)
        {
            RVX_RHI_ERROR("Metal descriptor set layout creation failed: {} (binding {})",
                          validation.message,
                          validation.binding);
            return nullptr;
        }
        return MakeRef<MetalDescriptorSetLayout>(desc);
    }

    RHIPipelineLayoutRef MetalDevice::CreatePipelineLayout(const RHIPipelineLayoutDesc& desc)
    {
        auto validation = ValidateRHIPipelineLayoutDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR("Metal pipeline layout creation failed: {}", validation.message);
            return nullptr;
        }
        return MakeRef<MetalPipelineLayout>(desc);
    }

    RHIPipelineRef MetalDevice::CreateGraphicsPipeline(const RHIGraphicsPipelineDesc& desc)
    {
        const RHIPipelineValidationResult validation =
            ValidateRHIGraphicsPipelineDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR(
                "Metal graphics pipeline preflight failed: {}",
                FormatRHIPipelineValidationResult(validation));
            return nullptr;
        }
        const RHIPipelineValidationResult capabilityValidation =
            ValidateRHIGraphicsPipelineCapabilities(desc, m_capabilities);
        if (!capabilityValidation)
        {
            RVX_RHI_ERROR(
                "Metal graphics pipeline capability preflight failed: {}",
                FormatRHIPipelineValidationResult(capabilityValidation));
            return nullptr;
        }
        auto pipeline = MakeRef<MetalGraphicsPipeline>(m_device, desc);
        if (!pipeline->IsValid())
        {
            RVX_RHI_ERROR(
                "Metal graphics pipeline creation failed because the native pipeline state is unavailable");
            return nullptr;
        }
        return pipeline;
    }

    RHIPipelineRef MetalDevice::CreateComputePipeline(const RHIComputePipelineDesc& desc)
    {
        return MakeRef<MetalComputePipeline>(m_device, desc);
    }

    // =============================================================================
    // Descriptor Set
    // =============================================================================
    RHIDescriptorSetRef MetalDevice::CreateDescriptorSet(const RHIDescriptorSetDesc& desc)
    {
        auto validation = ValidateRHIDescriptorSetDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR("Metal descriptor set creation failed: {} (binding {})",
                          validation.message,
                          validation.binding);
            return nullptr;
        }
        auto descriptorSet = MakeRef<MetalDescriptorSet>(desc);
        if (!descriptorSet->IsReadyForBinding())
        {
            RVX_RHI_ERROR("Metal descriptor set creation failed: native snapshot initialization failed");
            return nullptr;
        }
        return descriptorSet;
    }

    // =============================================================================
    // Query Pool
    // =============================================================================
    RHIQueryPoolRef MetalDevice::CreateQueryPool(const RHIQueryPoolDesc& desc)
    {
        const RHIQueryValidationResult validation = ValidateRHIQueryPoolDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR("Metal query pool creation rejected: {}", validation.message);
            return nullptr;
        }

        if (desc.type == RHIQueryType::Timestamp &&
            !m_capabilities.supportsTimestampQueries)
        {
            RVX_RHI_ERROR("Metal timestamp query creation rejected because verified Graphics timestamp metadata is unavailable");
            return nullptr;
        }

        auto queryPool = MakeRef<MetalQueryPool>(m_device, desc);
        if (!queryPool->IsSupported())
        {
            RVX_RHI_WARN("Metal: Query pool type {} not supported on this device", 
                        static_cast<int>(desc.type));
            return nullptr;
        }
        return queryPool;
    }

    // =============================================================================
    // Command Context
    // =============================================================================
    RHICommandContextRef MetalDevice::CreateCommandContext(RHICommandQueueType type)
    {
        return MakeRef<MetalCommandContext>(this, type);
    }

    bool MetalDevice::PrepareFrameSubmission()
    {
        if (!m_frameInFlight)
        {
            return true;
        }
        if (!m_frameSlot)
        {
            try
            {
                m_frameSlot = std::make_shared<MetalFrameSlot>();
            }
            catch (...)
            {
                PublishRuntimeFault(m_faultState, RHIDeviceRuntimeStatus::FatalError,
                                    0, RHIDeviceFaultOperation::CommandSubmission);
                return false;
            }
        }

        return true;
    }

    uint64 MetalDevice::SubmitCommandContext(RHICommandContext* context, RHIFence* signalFence)
    {
        return SubmitCommandContexts(std::span<RHICommandContext* const>(&context, 1), signalFence);
    }

    uint64 MetalDevice::SubmitCommandContexts(std::span<RHICommandContext* const> contexts, RHIFence* signalFence)
    {
        std::lock_guard<std::mutex> lock(m_submitMutex);
        if (contexts.empty() || QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            return 0;
        }

        const auto reject = [&] {
            PublishRuntimeFault(m_faultState, RHIDeviceRuntimeStatus::FatalError,
                                0, RHIDeviceFaultOperation::CommandSubmission);
            return uint64{0};
        };

        if (signalFence && static_cast<MetalFence*>(signalFence)->GetMTLSharedEvent() == nil)
        {
            RVX_RHI_ERROR("Metal submission requires an allocated shared event");
            return reject();
        }

        for (size_t i = 0; i < contexts.size(); ++i)
        {
            auto* context = static_cast<MetalCommandContext*>(contexts[i]);
            const id<MTLCommandBuffer> buffer = context ? context->GetCommandBuffer() : nil;
            const auto earlier = contexts.first(i);
            if (buffer == nil || buffer.status != MTLCommandBufferStatusNotEnqueued ||
                buffer.commandQueue != m_commandQueue ||
                std::find(earlier.begin(), earlier.end(), contexts[i]) != earlier.end())
            {
                RVX_RHI_ERROR("Metal submission has an invalid or duplicate command buffer at index {}", i);
                return reject();
            }
        }

        if (!PrepareFrameSubmission())
        {
            return 0;
        }
        uint64 submittedValue = 0;
        for (size_t i = 0; i < contexts.size(); ++i)
        {
            auto* context = static_cast<MetalCommandContext*>(contexts[i]);
            submittedValue = context->Submit(i == contexts.size() - 1 ? signalFence : nullptr);
        }
        return submittedValue;
    }

    // =============================================================================
    // SwapChain
    // =============================================================================
    RHISwapChainRef MetalDevice::CreateSwapChain(const RHISwapChainDesc& desc)
    {
        auto swapChain = MakeRef<MetalSwapChain>(this, desc);
        if (!swapChain->IsValid())
        {
            return nullptr;
        }
        return swapChain;
    }

    // =============================================================================
    // Synchronization
    // =============================================================================
    RHIFenceRef MetalDevice::CreateFence(uint64 initialValue)
    {
        auto fence = MakeRef<MetalFence>(
            m_device, initialValue,
            std::shared_ptr<MetalFenceWaitState>(m_faultState, &m_faultState->fenceWait));
        if (fence->GetMTLSharedEvent() == nil)
        {
            PublishRuntimeFault(m_faultState, RHIDeviceRuntimeStatus::FatalError,
                                0, RHIDeviceFaultOperation::ResourceCreation);
            return nullptr;
        }
        return fence;
    }

    void MetalDevice::WaitForFence(RHIFence* fence, uint64 value)
    {
        if (fence)
        {
            static_cast<MetalFence*>(fence)->Wait(value);
        }
    }

    void MetalDevice::WaitIdle()
    {
        std::lock_guard<std::mutex> lock(m_submitMutex);
        // A rejected batch may have published a fault with older buffers
        // still in flight. Never equate a terminal status with their retirement.
        dispatch_group_wait(m_pendingSubmissions, DISPATCH_TIME_FOREVER);
    }

    // =============================================================================
    // Frame Management
    // =============================================================================
    void MetalDevice::BeginFrame()
    {
        const dispatch_semaphore_t semaphore = m_frameSemaphore;
        {
            std::lock_guard<std::mutex> lock(m_submitMutex);
            if (QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
            {
                return;
            }
            if (!semaphore || m_frameInFlight)
            {
                PublishRuntimeFault(m_faultState, RHIDeviceRuntimeStatus::FatalError,
                                    0, RHIDeviceFaultOperation::Context);
                return;
            }
        }

        // Completion can occur while this thread waits for an available slot.
        dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);
        std::lock_guard<std::mutex> lock(m_submitMutex);
        if (m_frameInFlight || QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            dispatch_semaphore_signal(semaphore);
            if (m_frameInFlight)
            {
                PublishRuntimeFault(m_faultState, RHIDeviceRuntimeStatus::FatalError,
                                    0, RHIDeviceFaultOperation::Context);
            }
            return;
        }
        m_frameInFlight = true;
    }

    void MetalDevice::EndFrame()
    {
        std::shared_ptr<MetalFrameSlot> slot;
        {
            std::lock_guard<std::mutex> lock(m_submitMutex);
            if (!std::exchange(m_frameInFlight, false))
            {
                return;
            }
            slot = std::move(m_frameSlot);
            m_currentFrameIndex = (m_currentFrameIndex + 1) % kMetalMaxFramesInFlight;
        }
        // An abort with no submission still owns the token. Otherwise,
        // the last outstanding completion or this EndFrame returns it.
        if (!slot || slot->EndFrame())
        {
            dispatch_semaphore_signal(m_frameSemaphore);
        }
    }

    // =============================================================================
    // Upload Resources
    // =============================================================================
    RHIStagingBufferRef MetalDevice::CreateStagingBuffer(const RHIStagingBufferDesc& desc)
    {
        auto stagingBuffer = MakeRef<MetalStagingBuffer>(m_device, desc);
        if (!stagingBuffer->GetMTLBuffer())
        {
            RVX_RHI_ERROR("Metal: Failed to create staging buffer");
            return nullptr;
        }
        return stagingBuffer;
    }

    RHIRingBufferRef MetalDevice::CreateRingBuffer(const RHIRingBufferDesc& desc)
    {
        auto ringBuffer = MakeRef<MetalRingBuffer>(m_device, desc);
        if (!ringBuffer->GetMTLBuffer())
        {
            RVX_RHI_ERROR("Metal: Failed to create ring buffer");
            return nullptr;
        }
        return ringBuffer;
    }

    // =============================================================================
    // Memory Statistics
    // =============================================================================
    RHIMemoryStats MetalDevice::GetMemoryStats() const
    {
        RHIMemoryStats stats = {};

        // Query Metal device memory info
        if (@available(macOS 10.13, iOS 11.0, *))
        {
            stats.currentUsageBytes = [m_device currentAllocatedSize];
        }

        // Metal doesn't provide explicit budget, use recommended working set
        if (@available(macOS 10.13, iOS 11.0, *))
        {
            stats.budgetBytes = [m_device recommendedMaxWorkingSetSize];
        }

        stats.totalAllocated = stats.currentUsageBytes;
        stats.totalUsed = stats.currentUsageBytes;

        return stats;
    }

    // =============================================================================
    // Debug Resource Groups
    // =============================================================================
    void MetalDevice::BeginResourceGroup(const char* name)
    {
        (void)name;
        // Metal doesn't have native resource grouping
    }

    void MetalDevice::EndResourceGroup()
    {
        // No-op for Metal
    }

} // namespace RVX
