#pragma once

#include "VulkanCommon.h"
#include "VulkanRayTracing.h"
#include "RHI/RHIDevice.h"
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace RVX
{
    class VulkanSwapChain;
    class VulkanDescriptorSetLayout;

    /** The current wait or final proof on the first terminal-failure path. */
    enum class VulkanFailureDrainStage : uint8
    {
        Idle = 0,
        DeviceIdle,
        QueueIdle,
        Acquires,
        RetryDelay,
        Drained,
        DeviceLost,
    };

    struct VulkanFailureDrainSnapshot
    {
        VulkanFailureDrainStage stage = VulkanFailureDrainStage::Idle;
        uint32 attempts = 0;
        VkResult firstFailure = VK_SUCCESS;
        RHIDeviceFaultOperation firstOperation = RHIDeviceFaultOperation::None;
        VkResult lastWaitFailure = VK_SUCCESS;
    };

    /** Each page serves sets with identical descriptor counts per native type. */
    struct VulkanDescriptorPoolPage
    {
        VkDescriptorPool pool = VK_NULL_HANDLE;
        std::vector<VkDescriptorPoolSize> sizes;
        uint32 liveSets = 0;
    };

    /** @brief Native Vulkan entry point selected for indexed indirect-count draws. */
    enum class VulkanIndexedIndirectCountDispatch : uint8
    {
        None = 0,
        Core12,
        KHR,
    };

    /** @brief Inputs used to select the already-enabled native count path. */
    struct VulkanIndexedIndirectCountDispatchInput
    {
        uint32 apiVersion = 0;
        bool drawIndirectCountFeatureEnabled = false;
        bool khrExtensionEnabled = false;
        bool coreEntryPointLoaded = false;
        bool khrEntryPointLoaded = false;
    };

    /**
     * @brief Select a count-dispatch path from logical-device state only.
     *
     * A Vulkan 1.2+ device must use its explicitly enabled core feature and
     * entry point.  Do not use the KHR extension to bypass a disabled core
     * feature on such a device.
     */
    inline VulkanIndexedIndirectCountDispatch SelectVulkanIndexedIndirectCountDispatch(
        const VulkanIndexedIndirectCountDispatchInput& input)
    {
        if (input.apiVersion >= VK_API_VERSION_1_2)
        {
            return input.drawIndirectCountFeatureEnabled && input.coreEntryPointLoaded
                ? VulkanIndexedIndirectCountDispatch::Core12
                : VulkanIndexedIndirectCountDispatch::None;
        }

        return input.khrExtensionEnabled && input.khrEntryPointLoaded
            ? VulkanIndexedIndirectCountDispatch::KHR
            : VulkanIndexedIndirectCountDispatch::None;
    }

    /** @brief Physical-device requirements imposed by the Vulkan backend implementation. */
    struct VulkanRequiredDeviceFeatureSupport
    {
        uint32 apiVersion = 0;
        bool independentBlend = false;
        bool timelineSemaphore = false;
        bool dynamicRendering = false;
        bool synchronization2 = false;
    };

    /**
     * @brief Whether a physical device can run the backend's unconditional Vulkan 1.3 paths.
     *
     * Independent color-target blending, timeline semaphores, dynamic
     * rendering, and synchronization2 are used throughout the backend without
     * an emulation path, so selection must fail closed before creating a
     * logical device.
     */
    inline bool IsVulkanRequiredDeviceConfigurationSupported(
        const VulkanRequiredDeviceFeatureSupport& support)
    {
        return support.apiVersion >= VK_API_VERSION_1_3 &&
               support.independentBlend &&
               support.timelineSemaphore &&
               support.dynamicRendering &&
               support.synchronization2;
    }

    /** @brief Physical feature set required by the production Vulkan RT shaders. */
    struct VulkanRayTracingFeatureSupport
    {
        bool extensionsAvailable = false;
        bool bufferDeviceAddress = false;
        bool descriptorIndexing = false;
        bool descriptorBindingPartiallyBound = false;
        bool runtimeDescriptorArray = false;
        bool shaderSampledImageArrayNonUniformIndexing = false;
        bool shaderStorageBufferArrayNonUniformIndexing = false;
        bool accelerationStructure = false;
        bool rayTracingPipeline = false;
    };

    /**
     * @brief Require every logical-device feature consumed by the RT shader ABI.
     *
     * Ray-traced shadow and reflection shaders index both sampled-image and
     * storage-buffer descriptor arrays with NonUniformResourceIndex.  Vulkan's
     * aggregate descriptorIndexing bit does not enable those per-resource bits.
     */
    inline bool IsVulkanRayTracingFeatureSetSupported(
        const VulkanRayTracingFeatureSupport& support)
    {
        return support.extensionsAvailable &&
               support.bufferDeviceAddress &&
               support.descriptorIndexing &&
               support.descriptorBindingPartiallyBound &&
               support.runtimeDescriptorArray &&
               support.shaderSampledImageArrayNonUniformIndexing &&
               support.shaderStorageBufferArrayNonUniformIndexing &&
               support.accelerationStructure &&
               support.rayTracingPipeline;
    }

    /** @brief Select the optional memory-budget extension from enumerated device availability. */
    inline bool SelectVulkanMemoryBudgetExtensionEnabled(bool extensionAvailable)
    {
        return extensionAvailable;
    }

    /** @brief Logical-device inputs controlling indexed indirect execution publication. */
    struct VulkanIndexedIndirectExecutionSelectionInput
    {
        bool multiDrawIndirectEnabled = false;
        VulkanIndexedIndirectCountDispatch countDispatch =
            VulkanIndexedIndirectCountDispatch::None;
        uint32 hardwareMaxDrawCount = 1;
    };

    /** @brief Backend-neutral indexed-indirect capabilities derived from enabled Vulkan state. */
    struct VulkanIndexedIndirectExecutionSelection
    {
        bool supportsFixedCount = true;
        bool supportsCountBuffer = false;
        uint32 maxDrawCount = 1;
    };

    /**
     * @brief Publish multi-command indirect support only when multiDrawIndirect was enabled.
     *
     * A Vulkan device can always execute one fixed indirect command.  Count
     * buffer dispatch and hardware draw-count limits describe multi-command
     * semantics, so they must not escape a disabled multiDrawIndirect feature.
     */
    inline VulkanIndexedIndirectExecutionSelection
    SelectVulkanIndexedIndirectExecutionSelection(
        const VulkanIndexedIndirectExecutionSelectionInput& input)
    {
        VulkanIndexedIndirectExecutionSelection selection;
        selection.supportsCountBuffer =
            input.multiDrawIndirectEnabled &&
            input.countDispatch != VulkanIndexedIndirectCountDispatch::None;
        selection.maxDrawCount = input.multiDrawIndirectEnabled
            ? input.hardwareMaxDrawCount
            : 1;
        return selection;
    }

    /** @brief Validation-layer messages observed by this logical device. */
    struct VulkanValidationMessageCounts
    {
        uint32 errors = 0;
        uint32 warnings = 0;
    };

    /** Native queue entry points used together for submission and retirement. */
    struct VulkanQueueDispatch
    {
        PFN_vkQueueSubmit2 queueSubmit2 = vkQueueSubmit2;
        PFN_vkQueueSubmit queueSubmit = vkQueueSubmit;
        PFN_vkDeviceWaitIdle deviceWaitIdle = vkDeviceWaitIdle;
        PFN_vkQueueWaitIdle queueWaitIdle = vkQueueWaitIdle;
        PFN_vkDestroySemaphore destroySemaphore = vkDestroySemaphore;
        PFN_vkCreateSemaphore createSemaphore = vkCreateSemaphore;
        PFN_vkCreateFence createFence = vkCreateFence;
        PFN_vkGetFenceStatus getFenceStatus = vkGetFenceStatus;
        PFN_vkAcquireNextImageKHR acquireNextImage = vkAcquireNextImageKHR;
        PFN_vkWaitForFences waitForFences = vkWaitForFences;
        PFN_vkWaitSemaphores waitSemaphores = vkWaitSemaphores;
    };

    // =============================================================================
    // Vulkan Device Implementation
    // =============================================================================
    class VulkanDevice : public IRHIDevice
    {
    public:
        explicit VulkanDevice(const RHIDeviceDesc& desc, VulkanQueueDispatch dispatch = {});
        ~VulkanDevice() override;

        // =========================================================================
        // IRHIDevice Interface
        // =========================================================================
        RHIBufferRef CreateBuffer(const RHIBufferDesc& desc) override;
        RHITextureRef CreateTexture(const RHITextureDesc& desc) override;
        RHITextureViewRef CreateTextureView(RHITexture* texture, const RHITextureViewDesc& desc = {}) override;
        RHISamplerRef CreateSampler(const RHISamplerDesc& desc) override;
        RHIShaderRef CreateShader(const RHIShaderDesc& desc) override;

        // Memory Heap Management (for Placed Resources / Memory Aliasing)
        RHIHeapRef CreateHeap(const RHIHeapDesc& desc) override;
        RHITextureRef CreatePlacedTexture(RHIHeap* heap, uint64 offset, const RHITextureDesc& desc) override;
        RHIBufferRef CreatePlacedBuffer(RHIHeap* heap, uint64 offset, const RHIBufferDesc& desc) override;
        MemoryRequirements GetTextureMemoryRequirements(const RHITextureDesc& desc) override;
        MemoryRequirements GetBufferMemoryRequirements(const RHIBufferDesc& desc) override;

        RHIDescriptorSetLayoutRef CreateDescriptorSetLayout(const RHIDescriptorSetLayoutDesc& desc) override;
        RHIPipelineLayoutRef CreatePipelineLayout(const RHIPipelineLayoutDesc& desc) override;
        RHIPipelineRef CreateGraphicsPipeline(const RHIGraphicsPipelineDesc& desc) override;
        RHIPipelineRef CreateComputePipeline(const RHIComputePipelineDesc& desc) override;
        RHIPipelineRef CreateRayTracingPipeline(
            const RHIRayTracingPipelineDesc& desc) override;
        RHIShaderTableRef CreateShaderTable(
            const RHIShaderTableDesc& desc) override;
        RHIAccelerationStructureBuildSizes GetBottomLevelASBuildSizes(
            const RHIBottomLevelASDesc& desc) override;
        RHIAccelerationStructureBuildSizes GetTopLevelASBuildSizes(
            const RHITopLevelASDesc& desc) override;
        RHIAccelerationStructureRef CreateAccelerationStructure(
            const RHIAccelerationStructureDesc& desc) override;
        RHIAccelerationStructureCompactedSizeQueryRef
        CreateAccelerationStructureCompactedSizeQuery(
            const RHIAccelerationStructureCompactedSizeQueryDesc& desc) override;

        RHIDescriptorSetRef CreateDescriptorSet(const RHIDescriptorSetDesc& desc) override;

        RHIQueryPoolRef CreateQueryPool(const RHIQueryPoolDesc& desc) override;

        RHICommandContextRef CreateCommandContext(RHICommandQueueType type) override;
        uint64 SubmitCommandContext(RHICommandContext* context, RHIFence* signalFence) override;
        uint64 SubmitCommandContexts(std::span<RHICommandContext* const> contexts, RHIFence* signalFence) override;
        uint64 SubmitQueuePlan(const RHIQueueSubmissionPlan& plan, RHIFence* terminalFence) override;

        RHISwapChainRef CreateSwapChain(const RHISwapChainDesc& desc) override;

        RHIFenceRef CreateFence(uint64 initialValue) override;
        void WaitForFence(RHIFence* fence, uint64 value) override;
        void WaitIdle() override;

        void BeginFrame() override;
        void EndFrame() override;
        uint32 GetCurrentFrameIndex() const override { return m_currentFrameIndex; }

        const RHICapabilities& GetCapabilities() const override { return m_capabilities; }
        RHIBackendType GetBackendType() const override { return RHIBackendType::Vulkan; }
        RHIDeviceRuntimeStatus QueryRuntimeStatus() const noexcept override;
        RHIDeviceFault GetLastDeviceFault() const override;

        // Upload Resources
        RHIStagingBufferRef CreateStagingBuffer(const RHIStagingBufferDesc& desc) override;
        RHIRingBufferRef CreateRingBuffer(const RHIRingBufferDesc& desc) override;

        // Memory Statistics
        RHIMemoryStats GetMemoryStats() const override;
        RHINativeValidationDiagnostics
            GetNativeValidationDiagnostics() const override
        {
            const VulkanValidationMessageCounts counts =
                GetValidationMessageCounts();
            RHINativeValidationDiagnostics diagnostics;
            diagnostics.available =
                m_validationEnabled && m_debugMessenger != VK_NULL_HANDLE;
            diagnostics.enabled = m_validationEnabled;
            diagnostics.readComplete = diagnostics.available;
            diagnostics.messageCount =
                static_cast<uint64>(counts.errors) + counts.warnings;
            diagnostics.warningCount = counts.warnings;
            diagnostics.errorCount = counts.errors;
            return diagnostics;
        }

        // Debug Resource Groups
        void BeginResourceGroup(const char* name) override;
        void EndResourceGroup() override;

        // =========================================================================
        // Vulkan Specific Accessors
        // =========================================================================
        VkInstance GetInstance() const { return m_instance; }
        VkPhysicalDevice GetPhysicalDevice() const { return m_physicalDevice; }
        VkDevice GetDevice() const { return m_device; }
        VmaAllocator GetAllocator() const { return m_allocator; }

        VkQueue GetGraphicsQueue() const { return m_graphicsQueue; }
        VkQueue GetComputeQueue() const { return m_computeQueue; }
        VkQueue GetTransferQueue() const { return m_transferQueue; }

        uint32 GetGraphicsQueueFamily() const { return m_queueFamilies.graphicsFamily.value(); }
        uint32 GetComputeQueueFamily() const { return m_queueFamilies.computeFamily.value(); }
        uint32 GetTransferQueueFamily() const { return m_queueFamilies.transferFamily.value(); }

        VkCommandPool GetCommandPool(RHICommandQueueType type);
        VkDescriptorPool GetDescriptorPool() const { return m_descriptorPool; }
        [[nodiscard]] bool AllocateDescriptorSet(const VulkanDescriptorSetLayout& layout,
                                                 VkDescriptorPool& owner, VkDescriptorSet& set);
        void ReleaseDescriptorSet(VkDescriptorPool owner, VkDescriptorSet set) noexcept;
        VkPipelineCache GetPipelineCache() const { return m_pipelineCache; }

        VulkanIndexedIndirectCountDispatch GetIndexedIndirectCountDispatch() const
        {
            return m_indexedIndirectCountDispatch;
        }
        PFN_vkCmdDrawIndexedIndirectCount GetCmdDrawIndexedIndirectCount() const
        {
            return m_vkCmdDrawIndexedIndirectCount;
        }
        PFN_vkCmdDrawIndexedIndirectCountKHR GetCmdDrawIndexedIndirectCountKHR() const
        {
            return m_vkCmdDrawIndexedIndirectCountKHR;
        }
        bool IsBufferDeviceAddressEnabled() const
        {
            return m_enabledBufferDeviceAddress;
        }
        bool IsMemoryBudgetEnabled() const
        {
            return m_enabledMemoryBudget;
        }
        bool IsMultiDrawIndirectEnabled() const
        {
            return m_enabledMultiDrawIndirect;
        }
        bool IsRayTracingEnabled() const
        {
            return m_enabledRayTracing;
        }
        const VulkanRayTracingFunctions& GetRayTracingFunctions() const
        {
            return m_rayTracingFunctions;
        }
        const VkPhysicalDeviceAccelerationStructurePropertiesKHR&
        GetAccelerationStructureProperties() const
        {
            return m_accelerationStructureProperties;
        }
        const VkPhysicalDeviceRayTracingPipelinePropertiesKHR&
        GetRayTracingPipelineProperties() const
        {
            return m_rayTracingPipelineProperties;
        }
        VulkanPipelineStageSupport GetEnabledPipelineStageSupport() const
        {
            return {
                m_enabledGeometryShader,
                m_enabledTessellationShader,
                m_capabilities.supportsMeshShaders,
                m_capabilities.supportsRaytracingPipeline};
        }

        VulkanValidationMessageCounts GetValidationMessageCounts() const
        {
            return {
                m_validationErrorCount.load(std::memory_order_acquire),
                m_validationWarningCount.load(std::memory_order_acquire)};
        }
        void RecordValidationMessage(
            VkDebugUtilsMessageSeverityFlagBitsEXT severity) noexcept;

        VkSemaphore GetImageAvailableSemaphore() const { return m_imageAvailableSemaphores[m_currentFrameIndex]; }
        VkSemaphore GetRenderFinishedSemaphore() const;
        VkResult AcquirePresentationImage(VkSwapchainKHR chain, uint32& imageIndex);
        VkResult WaitForAcquiresLocked() noexcept;
        VkFence GetCurrentFrameFence() const { return m_frameFences[m_currentFrameIndex]; }
        const VulkanQueueDispatch& GetQueueDispatch() const noexcept { return m_queueDispatch; }
        /** @brief Serializes submissions, presentation and draining across all queues. */
        std::mutex& GetGraphicsQueueMutex() { return m_graphicsQueueMutex; }

        /**
         * @brief Returns the current frame fence only while VulkanDevice::BeginFrame owns it.
         *
         * Callers must hold GetGraphicsQueueMutex() and call
         * MarkArmedFrameFenceSubmitted() after a successful graphics-queue
         * submission using the returned fence. Raw RHI submissions outside a
         * device frame always receive VK_NULL_HANDLE.
         */
        VkFence GetArmedFrameFenceForSubmission() const;
        void MarkArmedFrameFenceSubmitted(VkFence fence);

        /**
         * @brief Retire cross-queue semaphores after the terminal batch.
         *
         * Callers must hold GetGraphicsQueueMutex() because this method appends
         * an internal submission to the terminal queue.
         */
        void EnqueueDeferredSemaphoreDestroy(std::vector<VkSemaphore> semaphores, VkQueue signalQueue);
        // A terminal status permits the caller to release every in-flight owner.
        // Queue callers already hold GetGraphicsQueueMutex(). The unlocked entry
        // point acquires it before settling the first fault.
        void ReportRuntimeFailureLocked(VkResult result,
                                        RHIDeviceFaultOperation operation,
                                        const char* message) noexcept;
        void ReportRuntimeFailure(VkResult result,
                                  RHIDeviceFaultOperation operation,
                                  const char* message) noexcept;

        /**
         * Observe failure drain progress without allocation or the queue mutex.
         * The first fault is latched for this device lifetime. Attempts count
         * device-idle rounds and saturate. The latest failed wait survives later
         * success. Terminal stages describe the drain proof, which can precede
         * publishing the full fault. Use QueryRuntimeStatus for retirement.
         */
        [[nodiscard]] VulkanFailureDrainSnapshot GetFailureDrainSnapshot() const noexcept;

        void SetPrimarySwapChain(VulkanSwapChain* swapChain) { m_primarySwapChain = swapChain; }
        VulkanSwapChain* GetPrimarySwapChain() const { return m_primarySwapChain; }

        // Debug Utils function pointers
        PFN_vkCmdBeginDebugUtilsLabelEXT vkCmdBeginDebugUtilsLabel = nullptr;
        PFN_vkCmdEndDebugUtilsLabelEXT vkCmdEndDebugUtilsLabel = nullptr;
        PFN_vkCmdInsertDebugUtilsLabelEXT vkCmdInsertDebugUtilsLabel = nullptr;
        PFN_vkSetDebugUtilsObjectNameEXT vkSetDebugUtilsObjectName = nullptr;

        bool HasDebugUtils() const { return m_validationEnabled && vkCmdBeginDebugUtilsLabel != nullptr; }

        // Helper to set debug object names for RenderDoc/validation layers
        void SetObjectName(VkObjectType objectType, uint64 objectHandle, const char* name)
        {
            if (!name || !vkSetDebugUtilsObjectName)
                return;

            VkDebugUtilsObjectNameInfoEXT nameInfo = {VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT};
            nameInfo.objectType = objectType;
            nameInfo.objectHandle = objectHandle;
            nameInfo.pObjectName = name;
            vkSetDebugUtilsObjectName(m_device, &nameInfo);
        }

    private:
        void LoadDebugUtilsFunctions();
        bool CreateInstance(const RHIDeviceDesc& desc);
        bool SelectPhysicalDevice(bool allowSoftwareAdapter);
        bool CreateLogicalDevice();
        bool CreateAllocator();
        bool CreateCommandPools();
        bool CreateDescriptorPool();
        VulkanDescriptorPoolPage* FindLargeDescriptorPool(const VulkanDescriptorSetLayout& layout);
        bool CreatePipelineCache();
        bool LoadRayTracingFunctions();
        void SavePipelineCache();
        VkResult DrainFailedDeviceLocked(VulkanFailureDrainSnapshot& progress) noexcept;
        void PublishFailureDrainProgress(const VulkanFailureDrainSnapshot& progress) noexcept;
        void SettleRuntimeFailureLocked(VkResult result,
                                        RHIDeviceFaultOperation operation,
                                        const char* message,
                                        bool lossObservedByDeviceIdle) noexcept;
        void ProcessDeferredSemaphoreDestroys(bool force);

        QueueFamilyIndices FindQueueFamilies(VkPhysicalDevice device);
        bool CheckDeviceExtensionSupport(VkPhysicalDevice device);
        void QueryDeviceCapabilities();
        [[nodiscard]] std::string CaptureDeviceFaultDescription() const;

        const VulkanQueueDispatch m_queueDispatch;

        // Vulkan objects
        VkInstance m_instance = VK_NULL_HANDLE;
        VkDebugUtilsMessengerEXT m_debugMessenger = VK_NULL_HANDLE;
        VkPhysicalDevice m_physicalDevice = VK_NULL_HANDLE;
        VkDevice m_device = VK_NULL_HANDLE;
        VmaAllocator m_allocator = VK_NULL_HANDLE;

        // Queues
        VkQueue m_graphicsQueue = VK_NULL_HANDLE;
        VkQueue m_computeQueue = VK_NULL_HANDLE;
        VkQueue m_transferQueue = VK_NULL_HANDLE;
        QueueFamilyIndices m_queueFamilies;

        // Command pools (per queue type)
        VkCommandPool m_graphicsCommandPool = VK_NULL_HANDLE;
        VkCommandPool m_computeCommandPool = VK_NULL_HANDLE;
        VkCommandPool m_transferCommandPool = VK_NULL_HANDLE;

        // Descriptor pool
        VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
        // Allocate lazily. Only a page without any live sets can change shape.
        static constexpr uint32 RVX_LARGE_SETS_PER_POOL = 8;
        std::array<VulkanDescriptorPoolPage, 8> m_largeDescriptorPools{};
        std::mutex m_descriptorPoolMutex;

        // Pipeline cache for faster pipeline creation
        VkPipelineCache m_pipelineCache = VK_NULL_HANDLE;

        // Per-frame synchronization
        std::array<VkFence, RVX_MAX_FRAME_COUNT> m_frameFences = {};
        std::array<VkSemaphore, RVX_MAX_FRAME_COUNT> m_imageAvailableSemaphores = {};
        std::array<VkSemaphore, RVX_MAX_FRAME_COUNT> m_renderFinishedSemaphores = {};
        std::array<bool, RVX_MAX_FRAME_COUNT> m_frameFenceArmed = {};
        // WSI can signal image availability even if no Graphics submit was accepted.
        std::array<VkFence, RVX_MAX_FRAME_COUNT> m_acquireFences{};
        std::array<bool, RVX_MAX_FRAME_COUNT> m_acquirePending{};
        uint32 m_currentFrameIndex = 0;

        // State
        RHICapabilities m_capabilities;
        bool m_enabledDrawIndirectFirstInstance = false;
        bool m_enabledIndependentBlend = false;
        bool m_enabledTimelineSemaphore = false;
        bool m_enabledMultiDrawIndirect = false;
        bool m_enabledDrawIndirectCount = false;
        bool m_enabledDrawIndirectCountKHR = false;
        bool m_enabledDescriptorIndexing = false;
        bool m_enabledSampledImageNonUniformIndexing = false;
        bool m_enabledStorageBufferNonUniformIndexing = false;
        bool m_enabledBufferDeviceAddress = false;
        bool m_enabledGeometryShader = false;
        bool m_enabledTessellationShader = false;
        bool m_enabledSynchronization2 = false;
        bool m_enabledDynamicRendering = false;
        bool m_enabledMemoryBudget = false;
        bool m_enabledRayTracing = false;
        VulkanRayTracingFunctions m_rayTracingFunctions;
        VkPhysicalDeviceAccelerationStructurePropertiesKHR
            m_accelerationStructureProperties = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
        VkPhysicalDeviceRayTracingPipelinePropertiesKHR
            m_rayTracingPipelineProperties = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR};
        VulkanIndexedIndirectCountDispatch m_indexedIndirectCountDispatch =
            VulkanIndexedIndirectCountDispatch::None;
        PFN_vkCmdDrawIndexedIndirectCount m_vkCmdDrawIndexedIndirectCount = nullptr;
        PFN_vkCmdDrawIndexedIndirectCountKHR m_vkCmdDrawIndexedIndirectCountKHR = nullptr;
        bool m_validationEnabled = false;
        uint8 m_graphicsTimestampValidBits = 0;
        std::atomic<uint32> m_validationErrorCount{0};
        std::atomic<uint32> m_validationWarningCount{0};
        std::atomic<RHIDeviceRuntimeStatus> m_runtimeStatus{
            RHIDeviceRuntimeStatus::Ready};
        std::atomic<uint32> m_lastFaultNativeError{0};
        std::atomic<RHIDeviceFaultOperation> m_lastFaultOperation{
            RHIDeviceFaultOperation::None};
        std::atomic<uint64> m_faultSequence{0};

        // Set once under the queue lock, before publishing non-idle progress.
        VkResult m_drainFirstFailure = VK_SUCCESS;
        RHIDeviceFaultOperation m_drainFirstOperation = RHIDeviceFaultOperation::None;
        // One word keeps stage, attempts and the latest wait failure coherent.
        std::atomic<uint64> m_failureDrainProgress{0};
        mutable std::mutex m_deviceFaultMutex;
        std::string m_deviceFaultMessage;
        bool m_deviceFaultEnabled = false;

        // Thread safety
        std::mutex m_graphicsQueueMutex;

        struct DeferredSemaphoreDestroy
        {
            std::vector<VkSemaphore> semaphores;
            VkFence fence = VK_NULL_HANDLE;
        };
        std::vector<DeferredSemaphoreDestroy> m_deferredSemaphoreDestroys;

        // Optional primary swapchain for per-image sync
        VulkanSwapChain* m_primarySwapChain = nullptr;
    };

} // namespace RVX
