#include "VulkanDevice.h"
#include "VulkanResources.h"
#include "VulkanSwapChain.h"
#include "VulkanCommandContext.h"
#include "VulkanPipeline.h"
#include "VulkanUpload.h"
#include "RHI/RHICreationTiming.h"
#include "RHI/RHIPipelineValidation.h"
#include "RHI/RHITexture.h"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <locale>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>

namespace RVX
{
    static_assert(sizeof(IndirectDrawIndexedCommand) ==
                      sizeof(VkDrawIndexedIndirectCommand),
                  "Vulkan indexed indirect execution must use the shared command layout.");

    // =============================================================================
    // Validation Layer Callback
    // =============================================================================
    static VKAPI_ATTR VkBool32 VKAPI_CALL DebugCallback(
        VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
        VkDebugUtilsMessageTypeFlagsEXT messageType,
        const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData,
        void* pUserData)
    {
        // Filter out harmless loader messages about missing external overlay layers
        // These occur when third-party software (Epic Games, Steam, etc.) registers
        // Vulkan layers but the layer files are missing or moved
        const char* msg = pCallbackData != nullptr ? pCallbackData->pMessage : nullptr;
        if (msg && messageType == VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT)
        {
            // Skip loader_get_json errors (missing layer JSON files)
            if (strstr(msg, "loader_get_json") != nullptr)
                return VK_FALSE;
            // Skip other common harmless loader messages
            if (strstr(msg, "OverlayVkLayer") != nullptr)
                return VK_FALSE;
        }

        if (auto* device = static_cast<VulkanDevice*>(pUserData))
        {
            device->RecordValidationMessage(messageSeverity);
        }

        if (messageSeverity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
        {
            RVX_RHI_ERROR("Vulkan Validation: {}", msg ? msg : "No message text");
        }
        else if (messageSeverity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
        {
            RVX_RHI_WARN("Vulkan Validation: {}", msg ? msg : "No message text");
        }
        else
        {
            RVX_RHI_DEBUG("Vulkan Validation: {}", msg ? msg : "No message text");
        }
        return VK_FALSE;
    }

    // Helper to create debug messenger
    static VkResult CreateDebugUtilsMessengerEXT(
        VkInstance instance,
        const VkDebugUtilsMessengerCreateInfoEXT* pCreateInfo,
        const VkAllocationCallbacks* pAllocator,
        VkDebugUtilsMessengerEXT* pDebugMessenger)
    {
        auto func = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
        if (func)
        {
            return func(instance, pCreateInfo, pAllocator, pDebugMessenger);
        }
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }

    static void DestroyDebugUtilsMessengerEXT(
        VkInstance instance,
        VkDebugUtilsMessengerEXT debugMessenger,
        const VkAllocationCallbacks* pAllocator)
    {
        auto func = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (func)
        {
            func(instance, debugMessenger, pAllocator);
        }
    }

    // =============================================================================
    // Required Extensions
    // =============================================================================
    static const std::vector<const char*> s_validationLayers = {
        "VK_LAYER_KHRONOS_validation"
    };

    static const std::vector<const char*> s_deviceExtensions = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
        VK_KHR_MAINTENANCE1_EXTENSION_NAME,
    };

    // Snapshot the callback counts only after device and instance destruction.
    // The callback chained into vkCreateInstance covers vkDestroyInstance.
    static void WriteVulkanValidationExitReport(
        bool enabled, bool messengerCreated,
        VulkanValidationMessageCounts counts) noexcept
    {
        try
        {
#ifdef _WIN32
            wchar_t* rawReportPath = nullptr;
            size_t pathLength = 0;
            if (_wdupenv_s(&rawReportPath, &pathLength,
                          L"RVX_VULKAN_VALIDATION_REPORT_PATH") != 0)
            {
                return;
            }
            const std::unique_ptr<wchar_t, decltype(&std::free)>
                reportPath(rawReportPath, &std::free);
            const auto* path = reportPath.get();
#else
            const auto* path = std::getenv("RVX_VULKAN_VALIDATION_REPORT_PATH");
#endif
            if (path == nullptr || *path == 0)
            {
                return;
            }
            const bool complete = enabled && messengerCreated;
            const bool passed = complete && counts.errors == 0 && counts.warnings == 0;
            std::ofstream output{std::filesystem::path(path)};
            output.imbue(std::locale::classic());
            output << std::boolalpha
                   << "{\n  \"schema\": \"RVX.VulkanValidation\",\n"
                   << "  \"schemaVersion\": 1,\n"
                   << "  \"validationEnabled\": " << enabled << ",\n"
                   << "  \"messengerCreated\": " << messengerCreated << ",\n"
                   << "  \"available\": " << complete << ",\n"
                   << "  \"readComplete\": " << complete << ",\n"
                   << "  \"coverage\": \"warning-error-through-instance-destruction\",\n"
                   << "  \"messageCount\": " << static_cast<uint64>(counts.errors) + counts.warnings << ",\n"
                   << "  \"warningCount\": " << counts.warnings << ",\n"
                   << "  \"errorCount\": " << counts.errors << ",\n"
                   << "  \"corruptionCount\": 0,\n"
                   << "  \"passed\": " << passed << "\n}\n";
            output.close();
            if (!output)
            {
                RVX_RHI_ERROR("Could not write Vulkan validation exit report");
            }
        }
        catch (...)
        {
            RVX_RHI_ERROR("Could not write Vulkan validation exit report");
        }
    }

    // =============================================================================
    // Constructor / Destructor
    // =============================================================================
    VulkanDevice::VulkanDevice(const RHIDeviceDesc& desc, VulkanQueueDispatch dispatch)
        : m_queueDispatch(dispatch)
    {
        m_runtimeStatus.store(RHIDeviceRuntimeStatus::Ready,
                              std::memory_order_release);
        RVX_RHI_INFO("Initializing Vulkan Device...");

        if (!CreateInstance(desc))
        {
            RVX_RHI_ERROR("Failed to create Vulkan instance");
            return;
        }

        if (!SelectPhysicalDevice(desc.allowSoftwareAdapter))
        {
            RVX_RHI_ERROR("Failed to find suitable GPU");
            return;
        }

        if (!CreateLogicalDevice())
        {
            RVX_RHI_ERROR("Failed to create logical device");
            return;
        }

        if (!CreateAllocator())
        {
            RVX_RHI_ERROR("Failed to create VMA allocator");
            return;
        }

        if (!CreateCommandPools())
        {
            RVX_RHI_ERROR("Failed to create command pools");
            return;
        }

        if (!CreateDescriptorPool())
        {
            RVX_RHI_ERROR("Failed to create descriptor pool");
            return;
        }

        if (!CreatePipelineCache())
        {
            RVX_RHI_ERROR("Failed to create pipeline cache");
            // Non-fatal - continue without caching
        }

        // Create per-frame sync objects
        VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;

        VkSemaphoreCreateInfo semaphoreInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};

        for (uint32 i = 0; i < RVX_MAX_FRAME_COUNT; ++i)
        {
            VK_CHECK(vkCreateFence(m_device, &fenceInfo, nullptr, &m_frameFences[i]));
            VK_CHECK(vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &m_imageAvailableSemaphores[i]));
            VK_CHECK(vkCreateSemaphore(m_device, &semaphoreInfo, nullptr, &m_renderFinishedSemaphores[i]));
        }

        QueryDeviceCapabilities();

        // Load debug utils functions if validation is enabled
        LoadDebugUtilsFunctions();

        RVX_RHI_INFO("Vulkan Device initialized successfully");
        RVX_RHI_INFO("  Adapter: {}", m_capabilities.adapterName);
        RVX_RHI_INFO("  VRAM: {} MB", m_capabilities.dedicatedVideoMemory / (1024 * 1024));
    }

    VulkanDevice::~VulkanDevice()
    {
        WaitIdle();

        // Destroy sync objects
        for (uint32 i = 0; i < RVX_MAX_FRAME_COUNT; ++i)
        {
            if (m_frameFences[i])
                vkDestroyFence(m_device, m_frameFences[i], nullptr);
            if (m_acquireFences[i])
                vkDestroyFence(m_device, m_acquireFences[i], nullptr);
            if (m_imageAvailableSemaphores[i])
                vkDestroySemaphore(m_device, m_imageAvailableSemaphores[i], nullptr);
            if (m_renderFinishedSemaphores[i])
                vkDestroySemaphore(m_device, m_renderFinishedSemaphores[i], nullptr);
        }

        for (auto& page : m_largeDescriptorPools)
        {
            if (page.pool)
                vkDestroyDescriptorPool(m_device, page.pool, nullptr);
        }
        if (m_descriptorPool)
            vkDestroyDescriptorPool(m_device, m_descriptorPool, nullptr);

        const VkCommandPool graphicsPool = m_graphicsCommandPool;
        const VkCommandPool computePool = m_computeCommandPool;
        const VkCommandPool transferPool = m_transferCommandPool;

        if (graphicsPool)
        {
            vkDestroyCommandPool(m_device, graphicsPool, nullptr);
        }
        if (computePool && computePool != graphicsPool)
        {
            vkDestroyCommandPool(m_device, computePool, nullptr);
        }
        if (transferPool && transferPool != graphicsPool && transferPool != computePool)
        {
            vkDestroyCommandPool(m_device, transferPool, nullptr);
        }

        m_graphicsCommandPool = VK_NULL_HANDLE;
        m_computeCommandPool = VK_NULL_HANDLE;
        m_transferCommandPool = VK_NULL_HANDLE;

        // Save and destroy pipeline cache
        if (QueryRuntimeStatus() == RHIDeviceRuntimeStatus::Ready)
            SavePipelineCache();
        if (m_pipelineCache)
        {
            vkDestroyPipelineCache(m_device, m_pipelineCache, nullptr);
            m_pipelineCache = VK_NULL_HANDLE;
        }

        if (m_allocator)
            vmaDestroyAllocator(m_allocator);

        if (m_device)
            vkDestroyDevice(m_device, nullptr);

        const bool messengerCreated = m_debugMessenger != VK_NULL_HANDLE;
        if (messengerCreated)
            DestroyDebugUtilsMessengerEXT(m_instance, m_debugMessenger, nullptr);

        if (m_instance)
            vkDestroyInstance(m_instance, nullptr);

        WriteVulkanValidationExitReport(
            m_validationEnabled, messengerCreated, GetValidationMessageCounts());

        RVX_RHI_INFO("Vulkan Device shutdown complete");
    }

    // =============================================================================
    // Instance Creation
    // =============================================================================
    bool VulkanDevice::CreateInstance(const RHIDeviceDesc& desc)
    {
        bool enableValidation = desc.enableDebugLayer;
        // Check validation layer support
        if (enableValidation)
        {
            uint32 layerCount;
            vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
            std::vector<VkLayerProperties> availableLayers(layerCount);
            vkEnumerateInstanceLayerProperties(&layerCount, availableLayers.data());

            for (const char* layerName : s_validationLayers)
            {
                bool layerFound = false;
                for (const auto& layerProps : availableLayers)
                {
                    if (strcmp(layerName, layerProps.layerName) == 0)
                    {
                        layerFound = true;
                        break;
                    }
                }
                if (!layerFound)
                {
                    RVX_RHI_WARN("Validation layer {} not available", layerName);
                    enableValidation = false;
                    break;
                }
            }
        }

        VkApplicationInfo appInfo = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
        appInfo.pApplicationName = "RenderVerseX";
        appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
        appInfo.pEngineName = "RenderVerseX";
        appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
        appInfo.apiVersion = VK_API_VERSION_1_3;

        std::vector<const char*> extensions;
        if (desc.initialSurface.backendWindow != 0)
        {
            uint32 glfwExtensionCount = 0;
            const char** glfwExtensions =
                glfwGetRequiredInstanceExtensions(&glfwExtensionCount);
            if (!glfwExtensions || glfwExtensionCount == 0)
            {
                const char* glfwDescription = nullptr;
                const int glfwError = glfwGetError(&glfwDescription);
                RVX_RHI_ERROR(
                    "GLFW did not provide required Vulkan instance extensions "
                    "(error {}: {})",
                    glfwError,
                    glfwDescription ? glfwDescription : "no GLFW diagnostic");
                return false;
            }
            extensions.assign(glfwExtensions, glfwExtensions + glfwExtensionCount);
        }
        else
        {
            extensions = {
                VK_KHR_SURFACE_EXTENSION_NAME,
#ifdef _WIN32
                VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
#endif
            };
        }

        if (enableValidation)
        {
            extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        }

        VkInstanceCreateInfo createInfo = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        createInfo.pApplicationInfo = &appInfo;
        createInfo.enabledExtensionCount = static_cast<uint32>(extensions.size());
        createInfo.ppEnabledExtensionNames = extensions.data();

        VkDebugUtilsMessengerCreateInfoEXT debugCreateInfo = {VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        if (enableValidation)
        {
            createInfo.enabledLayerCount = static_cast<uint32>(s_validationLayers.size());
            createInfo.ppEnabledLayerNames = s_validationLayers.data();

            debugCreateInfo.messageSeverity =
                VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            debugCreateInfo.messageType =
                VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            debugCreateInfo.pfnUserCallback = DebugCallback;
            debugCreateInfo.pUserData = this;

            createInfo.pNext = &debugCreateInfo;
        }

        VkResult result = vkCreateInstance(&createInfo, nullptr, &m_instance);
        if (result != VK_SUCCESS)
        {
            RVX_RHI_ERROR("Failed to create Vulkan instance: {}", VkResultToString(result));
            return false;
        }

        // Create debug messenger
        if (enableValidation)
        {
            result = CreateDebugUtilsMessengerEXT(m_instance, &debugCreateInfo, nullptr, &m_debugMessenger);
            if (result == VK_SUCCESS && m_debugMessenger != VK_NULL_HANDLE)
            {
                RVX_RHI_INFO("Vulkan validation layers enabled");
            }
            else
            {
                m_debugMessenger = VK_NULL_HANDLE;
                RVX_RHI_WARN("Vulkan debug messenger creation failed: {}", VkResultToString(result));
            }
        }

        // The requested layer may be unavailable.  Keep every downstream
        // decision tied to the layer state actually used to create the
        // instance rather than the original request.
        m_validationEnabled = enableValidation;

        return true;
    }

    // =============================================================================
    // Physical Device Selection
    // =============================================================================
    bool VulkanDevice::SelectPhysicalDevice(bool allowSoftwareAdapter)
    {
        uint32 deviceCount = 0;
        vkEnumeratePhysicalDevices(m_instance, &deviceCount, nullptr);

        if (deviceCount == 0)
        {
            RVX_RHI_ERROR("No Vulkan-capable GPUs found");
            return false;
        }

        std::vector<VkPhysicalDevice> devices(deviceCount);
        vkEnumeratePhysicalDevices(m_instance, &deviceCount, devices.data());

        // Score and select best device
        int bestScore = -1;
        VkPhysicalDevice bestDevice = VK_NULL_HANDLE;

        for (const auto& device : devices)
        {
            VkPhysicalDeviceProperties props;
            vkGetPhysicalDeviceProperties(device, &props);
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU &&
                !allowSoftwareAdapter)
            {
                RVX_RHI_DEBUG(
                    "Skipping software Vulkan device {}",
                    props.deviceName);
                continue;
            }

            VkPhysicalDeviceMemoryProperties memProps;
            vkGetPhysicalDeviceMemoryProperties(device, &memProps);

            // Calculate dedicated VRAM
            VkDeviceSize vram = 0;
            for (uint32 i = 0; i < memProps.memoryHeapCount; ++i)
            {
                if (memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                {
                    vram = std::max(vram, memProps.memoryHeaps[i].size);
                }
            }

            RVX_RHI_DEBUG("Found GPU {}: {} (VRAM: {} MB)",
                &device - devices.data(), props.deviceName, vram / (1024 * 1024));

            // Check required features
            QueueFamilyIndices indices = FindQueueFamilies(device);
            if (!indices.graphicsFamily.has_value())
                continue;

            if (!CheckDeviceExtensionSupport(device))
                continue;

            VkPhysicalDeviceVulkan12Features vulkan12Support = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
            VkPhysicalDeviceVulkan13Features vulkan13Support = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
            VkPhysicalDeviceFeatures2 featureSupport = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            featureSupport.pNext = &vulkan12Support;
            vulkan12Support.pNext = &vulkan13Support;
            vkGetPhysicalDeviceFeatures2(device, &featureSupport);

            const VulkanRequiredDeviceFeatureSupport requiredSupport = {
                props.apiVersion,
                featureSupport.features.independentBlend == VK_TRUE,
                vulkan12Support.timelineSemaphore == VK_TRUE,
                vulkan13Support.dynamicRendering == VK_TRUE,
                vulkan13Support.synchronization2 == VK_TRUE};
            if (!IsVulkanRequiredDeviceConfigurationSupported(requiredSupport))
            {
                RVX_RHI_DEBUG(
                    "Skipping GPU {}: Vulkan backend requires API 1.3 plus independentBlend, timelineSemaphore, dynamicRendering, and synchronization2",
                    props.deviceName);
                continue;
            }

            // Score device - prioritize discrete GPUs heavily
            // Discrete GPUs get 100000 base score to ensure they're always preferred
            // over integrated GPUs with inflated shared memory VRAM values
            int score = 0;
            if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
                score += 100000;
            else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
                score += 100;

            // Add VRAM bonus (in MB, capped at 64GB to prevent overflow)
            VkDeviceSize vramMB = std::min(vram / (1024 * 1024), static_cast<VkDeviceSize>(65536));
            score += static_cast<int>(vramMB);

            if (score > bestScore)
            {
                bestScore = score;
                bestDevice = device;
            }
        }

        if (bestDevice == VK_NULL_HANDLE)
        {
            RVX_RHI_ERROR("No suitable GPU found");
            return false;
        }

        m_physicalDevice = bestDevice;
        m_queueFamilies = FindQueueFamilies(m_physicalDevice);

        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(m_physicalDevice, &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)
        {
            RVX_RHI_INFO(
                "Using explicitly permitted software Vulkan device");
        }
        RVX_RHI_INFO("Selected GPU: {}", props.deviceName);

        return true;
    }

    QueueFamilyIndices VulkanDevice::FindQueueFamilies(VkPhysicalDevice device)
    {
        QueueFamilyIndices indices;

        uint32 queueFamilyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount, nullptr);

        std::vector<VkQueueFamilyProperties> queueFamilies(queueFamilyCount);
        vkGetPhysicalDeviceQueueFamilyProperties(device, &queueFamilyCount, queueFamilies.data());

        for (uint32 i = 0; i < queueFamilyCount; ++i)
        {
            const auto& family = queueFamilies[i];

            // Graphics queue
            if (family.queueFlags & VK_QUEUE_GRAPHICS_BIT)
            {
                indices.graphicsFamily = i;
                // Graphics queue can also present
                indices.presentFamily = i;
            }

            // Dedicated compute queue
            if ((family.queueFlags & VK_QUEUE_COMPUTE_BIT) && !(family.queueFlags & VK_QUEUE_GRAPHICS_BIT))
            {
                indices.computeFamily = i;
            }

            // Dedicated transfer queue
            if ((family.queueFlags & VK_QUEUE_TRANSFER_BIT) &&
                !(family.queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
                !(family.queueFlags & VK_QUEUE_COMPUTE_BIT))
            {
                indices.transferFamily = i;
            }
        }

        // Fallback: use graphics queue for compute/transfer if no dedicated queue
        if (!indices.computeFamily.has_value() && indices.graphicsFamily.has_value())
        {
            indices.computeFamily = indices.graphicsFamily;
        }
        if (!indices.transferFamily.has_value() && indices.graphicsFamily.has_value())
        {
            indices.transferFamily = indices.graphicsFamily;
        }

        return indices;
    }

    bool VulkanDevice::CheckDeviceExtensionSupport(VkPhysicalDevice device)
    {
        uint32 extensionCount;
        vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);

        std::vector<VkExtensionProperties> availableExtensions(extensionCount);
        vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, availableExtensions.data());

        std::set<std::string> requiredExtensions(s_deviceExtensions.begin(), s_deviceExtensions.end());

        for (const auto& extension : availableExtensions)
        {
            requiredExtensions.erase(extension.extensionName);
        }

        return requiredExtensions.empty();
    }

    // =============================================================================
    // Logical Device Creation
    // =============================================================================
    bool VulkanDevice::CreateLogicalDevice()
    {
        m_enabledDrawIndirectFirstInstance = false;
        m_enabledIndependentBlend = false;
        m_enabledTimelineSemaphore = false;
        m_enabledMultiDrawIndirect = false;
        m_enabledDrawIndirectCount = false;
        m_enabledDrawIndirectCountKHR = false;
        m_enabledDescriptorIndexing = false;
        m_enabledSampledImageNonUniformIndexing = false;
        m_enabledStorageBufferNonUniformIndexing = false;
        m_enabledBufferDeviceAddress = false;
        m_enabledGeometryShader = false;
        m_enabledTessellationShader = false;
        m_enabledSynchronization2 = false;
        m_enabledDynamicRendering = false;
        m_enabledMemoryBudget = false;
        m_enabledRayTracing = false;
        m_rayTracingFunctions = {};
        m_accelerationStructureProperties = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
        m_rayTracingPipelineProperties = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR};
        m_indexedIndirectCountDispatch =
            VulkanIndexedIndirectCountDispatch::None;
        m_vkCmdDrawIndexedIndirectCount = nullptr;
        m_vkCmdDrawIndexedIndirectCountKHR = nullptr;
        std::vector<VkDeviceQueueCreateInfo> queueCreateInfos;
        std::set<uint32> uniqueQueueFamilies = {
            m_queueFamilies.graphicsFamily.value(),
            m_queueFamilies.computeFamily.value(),
            m_queueFamilies.transferFamily.value()
        };

        float queuePriority = 1.0f;
        for (uint32 queueFamily : uniqueQueueFamilies)
        {
            VkDeviceQueueCreateInfo queueCreateInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
            queueCreateInfo.queueFamilyIndex = queueFamily;
            queueCreateInfo.queueCount = 1;
            queueCreateInfo.pQueuePriorities = &queuePriority;
            queueCreateInfos.push_back(queueCreateInfo);
        }

        std::vector<const char*> enabledExtensions = s_deviceExtensions;
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(m_physicalDevice, &properties);

        uint32 extensionCount = 0;
        vkEnumerateDeviceExtensionProperties(
            m_physicalDevice, nullptr, &extensionCount, nullptr);
        std::vector<VkExtensionProperties> availableExtensions(extensionCount);
        vkEnumerateDeviceExtensionProperties(
            m_physicalDevice,
            nullptr,
            &extensionCount,
            availableExtensions.data());
        const auto hasAvailableExtension = [&availableExtensions](
            const char* extensionName)
        {
            return std::any_of(
                availableExtensions.begin(), availableExtensions.end(),
                [extensionName](const VkExtensionProperties& extension)
                {
                    return std::strcmp(extension.extensionName, extensionName) == 0;
                });
        };
        const auto enableExtension = [&enabledExtensions](const char* extensionName)
        {
            const bool alreadyEnabled = std::any_of(
                enabledExtensions.begin(), enabledExtensions.end(),
                [extensionName](const char* enabledExtension)
                {
                    return std::strcmp(enabledExtension, extensionName) == 0;
                });
            if (!alreadyEnabled)
            {
                enabledExtensions.push_back(extensionName);
            }
        };

        // The KHR command has no separate feature bit.  It is considered only
        // below Vulkan 1.2; on 1.2+ a disabled core feature must fail closed.
        const bool khrDrawIndirectCountAvailable =
            properties.apiVersion < VK_API_VERSION_1_2 &&
            hasAvailableExtension(VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME);
        if (khrDrawIndirectCountAvailable)
        {
            enableExtension(VK_KHR_DRAW_INDIRECT_COUNT_EXTENSION_NAME);
        }

        const bool memoryBudgetExtensionEnabled =
            SelectVulkanMemoryBudgetExtensionEnabled(
                hasAvailableExtension(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME));
        if (memoryBudgetExtensionEnabled)
        {
            enableExtension(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        }

        const bool rayTracingExtensionsAvailable =
            hasAvailableExtension(
                VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
            hasAvailableExtension(
                VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME) &&
            hasAvailableExtension(
                VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);

#ifdef VK_EXT_device_fault
        const bool deviceFaultExtensionAvailable =
            hasAvailableExtension(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        VkPhysicalDeviceFaultFeaturesEXT deviceFaultFeatures = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
#endif

        // Query physical support, then build a distinct enabled feature chain.
        // The queried chain must never be passed through after being mutated.
        VkPhysicalDeviceFeatures2 supportedFeatures = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        VkPhysicalDeviceVulkan12Features supportedVulkan12 = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceVulkan13Features supportedVulkan13 = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceAccelerationStructureFeaturesKHR
            supportedAccelerationStructure = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        VkPhysicalDeviceRayTracingPipelineFeaturesKHR
            supportedRayTracingPipeline = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};
        supportedFeatures.pNext = &supportedVulkan12;
        supportedVulkan12.pNext = &supportedVulkan13;
        if (rayTracingExtensionsAvailable)
        {
            supportedVulkan13.pNext = &supportedAccelerationStructure;
            supportedAccelerationStructure.pNext =
                &supportedRayTracingPipeline;
        }
#ifdef VK_EXT_device_fault
        if (deviceFaultExtensionAvailable)
        {
            if (rayTracingExtensionsAvailable)
            {
                supportedRayTracingPipeline.pNext = &deviceFaultFeatures;
            }
            else
            {
                supportedVulkan13.pNext = &deviceFaultFeatures;
            }
        }
#endif
        vkGetPhysicalDeviceFeatures2(m_physicalDevice, &supportedFeatures);

        const VulkanRequiredDeviceFeatureSupport requiredSupport = {
            properties.apiVersion,
            supportedFeatures.features.independentBlend == VK_TRUE,
            supportedVulkan12.timelineSemaphore == VK_TRUE,
            supportedVulkan13.dynamicRendering == VK_TRUE,
            supportedVulkan13.synchronization2 == VK_TRUE};
        if (!IsVulkanRequiredDeviceConfigurationSupported(requiredSupport))
        {
            RVX_RHI_ERROR(
                "Selected Vulkan GPU no longer satisfies the required API 1.3 independentBlend, timelineSemaphore, dynamicRendering, and synchronization2 configuration");
            return false;
        }

        VkPhysicalDeviceFeatures2 features2 = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        VkPhysicalDeviceVulkan12Features vulkan12Features = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceVulkan13Features vulkan13Features = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceAccelerationStructureFeaturesKHR
            accelerationStructureFeatures = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
        VkPhysicalDeviceRayTracingPipelineFeaturesKHR
            rayTracingPipelineFeatures = {
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR};

        features2.pNext = &vulkan12Features;
        vulkan12Features.pNext = &vulkan13Features;

        // Publish enabled bits only after logical-device creation succeeds.
        const bool enableDrawIndirectFirstInstance =
            supportedFeatures.features.drawIndirectFirstInstance == VK_TRUE;
        const bool enableIndependentBlend =
            supportedFeatures.features.independentBlend == VK_TRUE;
        const bool enableTimelineSemaphore =
            supportedVulkan12.timelineSemaphore == VK_TRUE;
        const bool enableMultiDrawIndirect =
            supportedFeatures.features.multiDrawIndirect == VK_TRUE;
        const bool enableDrawIndirectCount =
            properties.apiVersion >= VK_API_VERSION_1_2 &&
            supportedVulkan12.drawIndirectCount == VK_TRUE;
        const bool enableDescriptorIndexing =
            supportedVulkan12.descriptorIndexing == VK_TRUE;
        const bool enableBufferDeviceAddress =
            supportedVulkan12.bufferDeviceAddress == VK_TRUE;
        const bool enableGeometryShader =
            supportedFeatures.features.geometryShader == VK_TRUE;
        const bool enableTessellationShader =
            supportedFeatures.features.tessellationShader == VK_TRUE;
        const bool enableSynchronization2 =
            supportedVulkan13.synchronization2 == VK_TRUE;
        const bool enableDynamicRendering =
            supportedVulkan13.dynamicRendering == VK_TRUE;
        VulkanRayTracingFeatureSupport rayTracingFeatureSupport;
        rayTracingFeatureSupport.extensionsAvailable =
            rayTracingExtensionsAvailable;
        rayTracingFeatureSupport.bufferDeviceAddress =
            enableBufferDeviceAddress;
        rayTracingFeatureSupport.descriptorIndexing =
            enableDescriptorIndexing;
        rayTracingFeatureSupport.descriptorBindingPartiallyBound =
            supportedVulkan12.descriptorBindingPartiallyBound == VK_TRUE;
        rayTracingFeatureSupport.runtimeDescriptorArray =
            supportedVulkan12.runtimeDescriptorArray == VK_TRUE;
        rayTracingFeatureSupport.shaderSampledImageArrayNonUniformIndexing =
            supportedVulkan12.shaderSampledImageArrayNonUniformIndexing ==
            VK_TRUE;
        rayTracingFeatureSupport.shaderStorageBufferArrayNonUniformIndexing =
            supportedVulkan12.shaderStorageBufferArrayNonUniformIndexing ==
            VK_TRUE;
        rayTracingFeatureSupport.accelerationStructure =
            supportedAccelerationStructure.accelerationStructure == VK_TRUE;
        rayTracingFeatureSupport.rayTracingPipeline =
            supportedRayTracingPipeline.rayTracingPipeline == VK_TRUE;
        const bool enableRayTracing =
            IsVulkanRayTracingFeatureSetSupported(rayTracingFeatureSupport);

        if (enableRayTracing)
        {
            enableExtension(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
            enableExtension(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
            enableExtension(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        }

#ifdef VK_EXT_device_fault
        m_deviceFaultEnabled = false;
        m_deviceFaultEnabled =
            deviceFaultExtensionAvailable &&
            deviceFaultFeatures.deviceFault == VK_TRUE;
        if (m_deviceFaultEnabled)
        {
            enableExtension(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
        }
#endif

        // Enable only the feature bits reported by the physical device.  This
        // makes the subsequent member snapshot an exact logical-device record.
        features2.features.samplerAnisotropy =
            supportedFeatures.features.samplerAnisotropy;
        // Cooked normal, albedo and data textures retain their BC formats.
        features2.features.textureCompressionBC =
            supportedFeatures.features.textureCompressionBC;
        features2.features.fillModeNonSolid =
            supportedFeatures.features.fillModeNonSolid;
        features2.features.independentBlend =
            enableIndependentBlend ? VK_TRUE : VK_FALSE;
        features2.features.multiDrawIndirect =
            enableMultiDrawIndirect ? VK_TRUE : VK_FALSE;
        features2.features.geometryShader =
            enableGeometryShader ? VK_TRUE : VK_FALSE;
        features2.features.tessellationShader =
            enableTessellationShader ? VK_TRUE : VK_FALSE;
        features2.features.drawIndirectFirstInstance =
            enableDrawIndirectFirstInstance ? VK_TRUE : VK_FALSE;

        vulkan12Features.drawIndirectCount =
            enableDrawIndirectCount ? VK_TRUE : VK_FALSE;
        vulkan12Features.descriptorIndexing =
            enableDescriptorIndexing ? VK_TRUE : VK_FALSE;
        vulkan12Features.descriptorBindingPartiallyBound =
            enableDescriptorIndexing
                ? supportedVulkan12.descriptorBindingPartiallyBound
                : VK_FALSE;
        vulkan12Features.runtimeDescriptorArray =
            enableDescriptorIndexing
                ? supportedVulkan12.runtimeDescriptorArray
                : VK_FALSE;
        vulkan12Features.shaderSampledImageArrayNonUniformIndexing =
            enableDescriptorIndexing
                ? supportedVulkan12
                      .shaderSampledImageArrayNonUniformIndexing
                : VK_FALSE;
        vulkan12Features.shaderStorageBufferArrayNonUniformIndexing =
            enableDescriptorIndexing
                ? supportedVulkan12
                      .shaderStorageBufferArrayNonUniformIndexing
                : VK_FALSE;
        vulkan12Features.timelineSemaphore =
            enableTimelineSemaphore ? VK_TRUE : VK_FALSE;
        vulkan12Features.bufferDeviceAddress =
            enableBufferDeviceAddress ? VK_TRUE : VK_FALSE;

        vulkan13Features.dynamicRendering =
            enableDynamicRendering ? VK_TRUE : VK_FALSE;
        vulkan13Features.synchronization2 =
            enableSynchronization2 ? VK_TRUE : VK_FALSE;

        accelerationStructureFeatures.accelerationStructure =
            enableRayTracing ? VK_TRUE : VK_FALSE;
        rayTracingPipelineFeatures.rayTracingPipeline =
            enableRayTracing ? VK_TRUE : VK_FALSE;

        if (enableRayTracing)
        {
            vulkan13Features.pNext = &accelerationStructureFeatures;
            accelerationStructureFeatures.pNext = &rayTracingPipelineFeatures;
        }
#ifdef VK_EXT_device_fault
        if (m_deviceFaultEnabled)
        {
            if (enableRayTracing)
            {
                rayTracingPipelineFeatures.pNext = &deviceFaultFeatures;
            }
            else
            {
                vulkan13Features.pNext = &deviceFaultFeatures;
            }
        }
#endif

        VkDeviceCreateInfo createInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        createInfo.pNext = &features2;
        createInfo.queueCreateInfoCount = static_cast<uint32>(queueCreateInfos.size());
        createInfo.pQueueCreateInfos = queueCreateInfos.data();
        createInfo.enabledExtensionCount = static_cast<uint32>(enabledExtensions.size());
        createInfo.ppEnabledExtensionNames = enabledExtensions.data();

        if (m_validationEnabled)
        {
            createInfo.enabledLayerCount = static_cast<uint32>(s_validationLayers.size());
            createInfo.ppEnabledLayerNames = s_validationLayers.data();
        }

        VkResult result = vkCreateDevice(m_physicalDevice, &createInfo, nullptr, &m_device);
        if (result != VK_SUCCESS)
        {
            RVX_RHI_ERROR("Failed to create logical device: {}", VkResultToString(result));
            return false;
        }

        m_enabledDrawIndirectFirstInstance = enableDrawIndirectFirstInstance;
        m_enabledIndependentBlend = enableIndependentBlend;
        m_enabledTimelineSemaphore = enableTimelineSemaphore;
        m_enabledMultiDrawIndirect = enableMultiDrawIndirect;
        m_enabledDrawIndirectCount = enableDrawIndirectCount;
        m_enabledDrawIndirectCountKHR = khrDrawIndirectCountAvailable;
        m_enabledDescriptorIndexing = enableDescriptorIndexing;
        m_enabledSampledImageNonUniformIndexing =
            vulkan12Features.shaderSampledImageArrayNonUniformIndexing == VK_TRUE;
        m_enabledStorageBufferNonUniformIndexing =
            vulkan12Features.shaderStorageBufferArrayNonUniformIndexing == VK_TRUE;
        m_enabledBufferDeviceAddress = enableBufferDeviceAddress;
        m_enabledGeometryShader = enableGeometryShader;
        m_enabledTessellationShader = enableTessellationShader;
        m_enabledDynamicRendering = enableDynamicRendering;
        m_enabledSynchronization2 = enableSynchronization2;
        m_enabledMemoryBudget = memoryBudgetExtensionEnabled;
        m_enabledRayTracing = enableRayTracing;
        m_vkCmdDrawIndexedIndirectCount =
            reinterpret_cast<PFN_vkCmdDrawIndexedIndirectCount>(
                vkGetDeviceProcAddr(m_device, "vkCmdDrawIndexedIndirectCount"));
        m_vkCmdDrawIndexedIndirectCountKHR =
            reinterpret_cast<PFN_vkCmdDrawIndexedIndirectCountKHR>(
                vkGetDeviceProcAddr(m_device, "vkCmdDrawIndexedIndirectCountKHR"));
        m_indexedIndirectCountDispatch = SelectVulkanIndexedIndirectCountDispatch({
            properties.apiVersion,
            m_enabledDrawIndirectCount,
            m_enabledDrawIndirectCountKHR,
            m_vkCmdDrawIndexedIndirectCount != nullptr,
            m_vkCmdDrawIndexedIndirectCountKHR != nullptr});
        if ((m_enabledDrawIndirectCount || m_enabledDrawIndirectCountKHR) &&
            m_indexedIndirectCountDispatch ==
                VulkanIndexedIndirectCountDispatch::None)
        {
            RVX_RHI_WARN(
                "Vulkan indexed indirect-count was enabled but no usable command entry point loaded");
        }

        if (m_enabledRayTracing && !LoadRayTracingFunctions())
        {
            RVX_RHI_WARN(
                "Vulkan ray tracing extensions/features were enabled but required device commands were unavailable; disabling the RHI ray tracing capability");
            m_enabledRayTracing = false;
        }

        vkGetDeviceQueue(m_device, m_queueFamilies.graphicsFamily.value(), 0, &m_graphicsQueue);
        vkGetDeviceQueue(m_device, m_queueFamilies.computeFamily.value(), 0, &m_computeQueue);
        vkGetDeviceQueue(m_device, m_queueFamilies.transferFamily.value(), 0, &m_transferQueue);

        RVX_RHI_DEBUG(
            "Command queues created (Graphics family {}, Compute family {}, Copy family {})",
            m_queueFamilies.graphicsFamily.value(),
            m_queueFamilies.computeFamily.value(),
            m_queueFamilies.transferFamily.value());
        return true;
    }

    // =============================================================================
    // VMA Allocator
    // =============================================================================
    bool VulkanDevice::CreateAllocator()
    {
        // Set up Vulkan function pointers for VMA
        VmaVulkanFunctions vulkanFunctions = {};
        vulkanFunctions.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
        vulkanFunctions.vkGetDeviceProcAddr = vkGetDeviceProcAddr;
        vulkanFunctions.vkGetPhysicalDeviceProperties = vkGetPhysicalDeviceProperties;
        vulkanFunctions.vkGetPhysicalDeviceMemoryProperties = vkGetPhysicalDeviceMemoryProperties;
        vulkanFunctions.vkAllocateMemory = vkAllocateMemory;
        vulkanFunctions.vkFreeMemory = vkFreeMemory;
        vulkanFunctions.vkMapMemory = vkMapMemory;
        vulkanFunctions.vkUnmapMemory = vkUnmapMemory;
        vulkanFunctions.vkFlushMappedMemoryRanges = vkFlushMappedMemoryRanges;
        vulkanFunctions.vkInvalidateMappedMemoryRanges = vkInvalidateMappedMemoryRanges;
        vulkanFunctions.vkBindBufferMemory = vkBindBufferMemory;
        vulkanFunctions.vkBindImageMemory = vkBindImageMemory;
        vulkanFunctions.vkGetBufferMemoryRequirements = vkGetBufferMemoryRequirements;
        vulkanFunctions.vkGetImageMemoryRequirements = vkGetImageMemoryRequirements;
        vulkanFunctions.vkCreateBuffer = vkCreateBuffer;
        vulkanFunctions.vkDestroyBuffer = vkDestroyBuffer;
        vulkanFunctions.vkCreateImage = vkCreateImage;
        vulkanFunctions.vkDestroyImage = vkDestroyImage;
        vulkanFunctions.vkCmdCopyBuffer = vkCmdCopyBuffer;
        // Vulkan 1.1+ functions
        vulkanFunctions.vkGetBufferMemoryRequirements2KHR = vkGetBufferMemoryRequirements2;
        vulkanFunctions.vkGetImageMemoryRequirements2KHR = vkGetImageMemoryRequirements2;
        vulkanFunctions.vkBindBufferMemory2KHR = vkBindBufferMemory2;
        vulkanFunctions.vkBindImageMemory2KHR = vkBindImageMemory2;
        vulkanFunctions.vkGetPhysicalDeviceMemoryProperties2KHR = vkGetPhysicalDeviceMemoryProperties2;
        // Vulkan 1.3 functions
        vulkanFunctions.vkGetDeviceBufferMemoryRequirements = vkGetDeviceBufferMemoryRequirements;
        vulkanFunctions.vkGetDeviceImageMemoryRequirements = vkGetDeviceImageMemoryRequirements;

        VmaAllocatorCreateInfo allocatorInfo = {};
        allocatorInfo.vulkanApiVersion = VK_API_VERSION_1_3;
        allocatorInfo.physicalDevice = m_physicalDevice;
        allocatorInfo.device = m_device;
        allocatorInfo.instance = m_instance;
        allocatorInfo.pVulkanFunctions = &vulkanFunctions;

        // VMA may request device-address allocation flags only when the
        // logical device actually enabled bufferDeviceAddress.
        if (m_enabledBufferDeviceAddress)
        {
            allocatorInfo.flags |= VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
        }

        if (m_enabledMemoryBudget)
        {
            allocatorInfo.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
        }

        VkResult result = vmaCreateAllocator(&allocatorInfo, &m_allocator);
        if (result != VK_SUCCESS)
        {
            RVX_RHI_ERROR("Failed to create VMA allocator: {}", VkResultToString(result));
            return false;
        }

        RVX_RHI_INFO("Vulkan Memory Allocator initialized");
        return true;
    }

    // =============================================================================
    // Command Pools
    // =============================================================================
    bool VulkanDevice::CreateCommandPools()
    {
        VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;

        poolInfo.queueFamilyIndex = m_queueFamilies.graphicsFamily.value();
        VK_CHECK(vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_graphicsCommandPool));

        if (m_queueFamilies.computeFamily != m_queueFamilies.graphicsFamily)
        {
            poolInfo.queueFamilyIndex = m_queueFamilies.computeFamily.value();
            VK_CHECK(vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_computeCommandPool));
        }
        else
        {
            m_computeCommandPool = m_graphicsCommandPool;
        }
        if (m_queueFamilies.transferFamily == m_queueFamilies.graphicsFamily)
        {
            m_transferCommandPool = m_graphicsCommandPool;
        }
        else if (m_queueFamilies.transferFamily == m_queueFamilies.computeFamily)
        {
            m_transferCommandPool = m_computeCommandPool;
        }
        else
        {
            poolInfo.queueFamilyIndex = m_queueFamilies.transferFamily.value();
            VK_CHECK(vkCreateCommandPool(
                m_device, &poolInfo, nullptr, &m_transferCommandPool));
        }

        return true;
    }

    VkCommandPool VulkanDevice::GetCommandPool(RHICommandQueueType type)
    {
        switch (type)
        {
            case RHICommandQueueType::Graphics: return m_graphicsCommandPool;
            case RHICommandQueueType::Compute:  return m_computeCommandPool;
            case RHICommandQueueType::Copy:     return m_transferCommandPool;
            default: return m_graphicsCommandPool;
        }
    }

    // =============================================================================
    // Descriptor Pool
    // =============================================================================
    bool VulkanDevice::CreateDescriptorPool()
    {
        std::vector<VkDescriptorPoolSize> poolSizes = {
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 10000},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1000},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 10000},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1000},
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 10000},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1000},
            {VK_DESCRIPTOR_TYPE_SAMPLER, 1000},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 10000},
        };
        if (m_enabledRayTracing && m_rayTracingFunctions.IsComplete())
        {
            poolSizes.push_back(
                {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1000});
        }

        VkDescriptorPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        poolInfo.maxSets = 10000;
        poolInfo.poolSizeCount = static_cast<uint32>(poolSizes.size());
        poolInfo.pPoolSizes = poolSizes.data();

        VkDescriptorPool pool = VK_NULL_HANDLE;
        const VkResult result = vkCreateDescriptorPool(m_device, &poolInfo, nullptr, &pool);
        if (result != VK_SUCCESS)
        {
            RVX_RHI_ERROR("Vulkan descriptor pool creation failed: {}", static_cast<int>(result));
            return false;
        }
        m_descriptorPool = pool;
        return true;
    }

    VulkanDescriptorPoolPage* VulkanDevice::FindLargeDescriptorPool(
        const VulkanDescriptorSetLayout& layout)
    {
        // Pool accounting is by Vulkan descriptor type. Read-only and writable
        // buffers, for example, draw from the same storage-buffer allocation.
        std::vector<VkDescriptorPoolSize> sizes;
        for (const auto& entry : layout.GetEntries())
        {
            const auto type = ToVkDescriptorType(entry.type);
            auto row = std::find_if(sizes.begin(), sizes.end(),
                [type](const auto& size) { return size.type == type; });
            if (row == sizes.end())
            {
                sizes.push_back({type, 0u});
                row = sizes.end() - 1;
            }
            const uint64 count = row->descriptorCount + uint64{entry.count} * RVX_LARGE_SETS_PER_POOL;
            if (count > std::numeric_limits<uint32>::max())
            {
                RVX_RHI_ERROR("Vulkan large descriptor pool capacity overflow");
                return nullptr;
            }
            row->descriptorCount = static_cast<uint32>(count);
        }
        std::sort(sizes.begin(), sizes.end(),
            [](const auto& a, const auto& b) { return a.type < b.type; });
        VulkanDescriptorPoolPage* spare = nullptr;
        for (auto& page : m_largeDescriptorPools)
        {
            if (page.liveSets == RVX_LARGE_SETS_PER_POOL)
                continue;
            if (page.pool && std::ranges::equal(page.sizes, sizes, [](const auto& a, const auto& b)
                {
                    return a.type == b.type && a.descriptorCount == b.descriptorCount;
                }))
                return &page;
            if (!page.liveSets && (!spare || !page.pool))
                spare = &page;
        }
        if (!spare)
        {
            RVX_RHI_ERROR("Vulkan large descriptor pool pages are all in use");
            return nullptr;
        }

        VkDescriptorPoolCreateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        info.maxSets = RVX_LARGE_SETS_PER_POOL;
        info.poolSizeCount = static_cast<uint32>(sizes.size());
        info.pPoolSizes = sizes.data();
        VkDescriptorPool pool = VK_NULL_HANDLE;
        const VkResult result = vkCreateDescriptorPool(m_device, &info, nullptr, &pool);
        if (result != VK_SUCCESS)
        {
            RVX_RHI_ERROR("Vulkan large descriptor pool creation failed: {}", static_cast<int>(result));
            return nullptr;
        }
        if (spare->pool)
            vkDestroyDescriptorPool(m_device, spare->pool, nullptr);
        spare->pool = pool;
        spare->sizes = std::move(sizes);
        return spare;
    }

    bool VulkanDevice::AllocateDescriptorSet(const VulkanDescriptorSetLayout& layout,
                                             VkDescriptorPool& owner, VkDescriptorSet& set)
    {
        std::lock_guard lock(m_descriptorPoolMutex);
        VulkanDescriptorPoolPage* page = nullptr;
        if (layout.NeedsLargePool())
        {
            page = FindLargeDescriptorPool(layout);
            if (!page)
                return false;
        }
        const VkDescriptorSetLayout native = layout.GetLayout();
        VkDescriptorSetAllocateInfo info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        info.descriptorPool = page ? page->pool : m_descriptorPool;
        info.descriptorSetCount = 1;
        info.pSetLayouts = &native;
        VkDescriptorSet allocated = VK_NULL_HANDLE;
        const VkResult result = vkAllocateDescriptorSets(m_device, &info, &allocated);
        if (result != VK_SUCCESS)
        {
            RVX_RHI_ERROR("Vulkan descriptor set allocation failed: {}", static_cast<int>(result));
            return false;
        }
        if (page)
            ++page->liveSets;
        owner = info.descriptorPool;
        set = allocated;
        return true;
    }

    void VulkanDevice::ReleaseDescriptorSet(VkDescriptorPool owner, VkDescriptorSet set) noexcept
    {
        std::lock_guard lock(m_descriptorPoolMutex);
        const VkResult result = vkFreeDescriptorSets(m_device, owner, 1, &set);
        if (result != VK_SUCCESS)
        {
            // Never recycle a page if we cannot prove the native set was released.
            RVX_RHI_ERROR("Vulkan descriptor set release failed: {}", static_cast<int>(result));
            return;
        }
        if (owner != m_descriptorPool)
        {
            for (auto& page : m_largeDescriptorPools)
            {
                if (page.pool == owner)
                {
                    --page.liveSets;
                    break;
                }
            }
        }
    }

    // =============================================================================
    // Pipeline Cache
    // =============================================================================
    static const char* s_pipelineCacheFilename = "vulkan_pipeline_cache.bin";

    bool VulkanDevice::CreatePipelineCache()
    {
        VkPipelineCacheCreateInfo cacheInfo = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        cacheInfo.initialDataSize = 0;
        cacheInfo.pInitialData = nullptr;

        // Try to load existing cache from disk
        std::vector<uint8> cacheData;
        FILE* cacheFile = fopen(s_pipelineCacheFilename, "rb");
        if (cacheFile)
        {
            fseek(cacheFile, 0, SEEK_END);
            size_t fileSize = ftell(cacheFile);
            fseek(cacheFile, 0, SEEK_SET);

            if (fileSize > 0)
            {
                cacheData.resize(fileSize);
                size_t readSize = fread(cacheData.data(), 1, fileSize, cacheFile);
                if (readSize == fileSize)
                {
                    // Validate cache header
                    if (fileSize >= sizeof(uint32) * 4)
                    {
                        const uint32* header = reinterpret_cast<const uint32*>(cacheData.data());
                        // Check header length and header version
                        if (header[0] >= 16 && header[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE)
                        {
                            cacheInfo.initialDataSize = fileSize;
                            cacheInfo.pInitialData = cacheData.data();
                            RVX_RHI_INFO("Loaded pipeline cache: {} bytes", fileSize);
                        }
                        else
                        {
                            RVX_RHI_WARN("Pipeline cache header invalid, creating new cache");
                        }
                    }
                }
            }
            fclose(cacheFile);
        }

        VkResult result = vkCreatePipelineCache(m_device, &cacheInfo, nullptr, &m_pipelineCache);
        if (result != VK_SUCCESS)
        {
            RVX_RHI_ERROR("Failed to create pipeline cache: {}", VkResultToString(result));
            return false;
        }

        RVX_RHI_DEBUG("Pipeline cache created successfully");
        return true;
    }

    void VulkanDevice::SavePipelineCache()
    {
        if (!m_pipelineCache)
            return;

        size_t cacheSize = 0;
        VkResult result = vkGetPipelineCacheData(m_device, m_pipelineCache, &cacheSize, nullptr);
        if (result != VK_SUCCESS || cacheSize == 0)
        {
            RVX_RHI_DEBUG("No pipeline cache data to save");
            return;
        }

        std::vector<uint8> cacheData(cacheSize);
        result = vkGetPipelineCacheData(m_device, m_pipelineCache, &cacheSize, cacheData.data());
        if (result != VK_SUCCESS)
        {
            RVX_RHI_ERROR("Failed to get pipeline cache data: {}", VkResultToString(result));
            return;
        }

        FILE* cacheFile = fopen(s_pipelineCacheFilename, "wb");
        if (cacheFile)
        {
            fwrite(cacheData.data(), 1, cacheSize, cacheFile);
            fclose(cacheFile);
            RVX_RHI_INFO("Saved pipeline cache: {} bytes", cacheSize);
        }
        else
        {
            RVX_RHI_WARN("Failed to save pipeline cache to file");
        }
    }

    // =============================================================================
    // Capabilities Query
    // =============================================================================
    // =============================================================================
    // Debug Utils Loading
    // =============================================================================
    void VulkanDevice::LoadDebugUtilsFunctions()
    {
        if (!m_validationEnabled || !m_device)
            return;

        vkCmdBeginDebugUtilsLabel = reinterpret_cast<PFN_vkCmdBeginDebugUtilsLabelEXT>(
            vkGetDeviceProcAddr(m_device, "vkCmdBeginDebugUtilsLabelEXT"));
        vkCmdEndDebugUtilsLabel = reinterpret_cast<PFN_vkCmdEndDebugUtilsLabelEXT>(
            vkGetDeviceProcAddr(m_device, "vkCmdEndDebugUtilsLabelEXT"));
        vkCmdInsertDebugUtilsLabel = reinterpret_cast<PFN_vkCmdInsertDebugUtilsLabelEXT>(
            vkGetDeviceProcAddr(m_device, "vkCmdInsertDebugUtilsLabelEXT"));
        vkSetDebugUtilsObjectName = reinterpret_cast<PFN_vkSetDebugUtilsObjectNameEXT>(
            vkGetDeviceProcAddr(m_device, "vkSetDebugUtilsObjectNameEXT"));

        if (vkCmdBeginDebugUtilsLabel)
        {
            RVX_RHI_DEBUG("Debug Utils functions loaded successfully");
        }
    }

    bool VulkanDevice::LoadRayTracingFunctions()
    {
        m_rayTracingFunctions = {};
        if (m_device == VK_NULL_HANDLE)
        {
            return false;
        }

        m_rayTracingFunctions.createAccelerationStructure =
            reinterpret_cast<PFN_vkCreateAccelerationStructureKHR>(
                vkGetDeviceProcAddr(m_device,
                                    "vkCreateAccelerationStructureKHR"));
        m_rayTracingFunctions.destroyAccelerationStructure =
            reinterpret_cast<PFN_vkDestroyAccelerationStructureKHR>(
                vkGetDeviceProcAddr(m_device,
                                    "vkDestroyAccelerationStructureKHR"));
        m_rayTracingFunctions.getAccelerationStructureBuildSizes =
            reinterpret_cast<PFN_vkGetAccelerationStructureBuildSizesKHR>(
                vkGetDeviceProcAddr(m_device,
                                    "vkGetAccelerationStructureBuildSizesKHR"));
        m_rayTracingFunctions.getAccelerationStructureDeviceAddress =
            reinterpret_cast<PFN_vkGetAccelerationStructureDeviceAddressKHR>(
                vkGetDeviceProcAddr(
                    m_device,
                    "vkGetAccelerationStructureDeviceAddressKHR"));
        m_rayTracingFunctions.cmdBuildAccelerationStructures =
            reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresKHR>(
                vkGetDeviceProcAddr(m_device,
                                    "vkCmdBuildAccelerationStructuresKHR"));
        m_rayTracingFunctions.cmdWriteAccelerationStructuresProperties =
            reinterpret_cast<PFN_vkCmdWriteAccelerationStructuresPropertiesKHR>(
                vkGetDeviceProcAddr(
                    m_device,
                    "vkCmdWriteAccelerationStructuresPropertiesKHR"));
        m_rayTracingFunctions.cmdCopyAccelerationStructure =
            reinterpret_cast<PFN_vkCmdCopyAccelerationStructureKHR>(
                vkGetDeviceProcAddr(m_device,
                                    "vkCmdCopyAccelerationStructureKHR"));
        m_rayTracingFunctions.createRayTracingPipelines =
            reinterpret_cast<PFN_vkCreateRayTracingPipelinesKHR>(
                vkGetDeviceProcAddr(m_device,
                                    "vkCreateRayTracingPipelinesKHR"));
        m_rayTracingFunctions.getRayTracingShaderGroupHandles =
            reinterpret_cast<PFN_vkGetRayTracingShaderGroupHandlesKHR>(
                vkGetDeviceProcAddr(
                    m_device,
                    "vkGetRayTracingShaderGroupHandlesKHR"));
        m_rayTracingFunctions.cmdTraceRays =
            reinterpret_cast<PFN_vkCmdTraceRaysKHR>(
                vkGetDeviceProcAddr(m_device, "vkCmdTraceRaysKHR"));

        if (!m_rayTracingFunctions.IsComplete())
        {
            return false;
        }

        m_accelerationStructureProperties = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
        m_rayTracingPipelineProperties = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR};
        VkPhysicalDeviceProperties2 properties = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties.pNext = &m_accelerationStructureProperties;
        m_accelerationStructureProperties.pNext =
            &m_rayTracingPipelineProperties;
        vkGetPhysicalDeviceProperties2(m_physicalDevice, &properties);

        const bool validProperties =
            m_accelerationStructureProperties
                    .minAccelerationStructureScratchOffsetAlignment != 0 &&
            m_rayTracingPipelineProperties.shaderGroupHandleSize != 0 &&
            m_rayTracingPipelineProperties.shaderGroupHandleAlignment != 0 &&
            m_rayTracingPipelineProperties.shaderGroupBaseAlignment != 0 &&
            m_rayTracingPipelineProperties.maxShaderGroupStride != 0 &&
            m_rayTracingPipelineProperties.maxRayHitAttributeSize != 0 &&
            m_rayTracingPipelineProperties.maxRayRecursionDepth != 0;
        if (!validProperties)
        {
            RVX_RHI_WARN(
                "Vulkan ray tracing extensions exposed invalid acceleration-structure or pipeline properties");
            m_rayTracingFunctions = {};
            return false;
        }

        return true;
    }

    void VulkanDevice::RecordValidationMessage(
        VkDebugUtilsMessageSeverityFlagBitsEXT severity) noexcept
    {
        if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
        {
            m_validationErrorCount.fetch_add(1, std::memory_order_relaxed);
        }
        else if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
        {
            m_validationWarningCount.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // =============================================================================
    // Capabilities Query
    // =============================================================================
    void VulkanDevice::QueryDeviceCapabilities()
    {
        VkPhysicalDeviceDriverProperties driverProperties = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 properties2 = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        properties2.pNext = &driverProperties;
        vkGetPhysicalDeviceProperties2(m_physicalDevice, &properties2);
        const VkPhysicalDeviceProperties& props = properties2.properties;

        VkPhysicalDeviceMemoryProperties memProps;
        vkGetPhysicalDeviceMemoryProperties(m_physicalDevice, &memProps);

        // Basic info
        m_capabilities.backendType = RHIBackendType::Vulkan;
        m_capabilities.adapterName = props.deviceName;
        m_capabilities.driverVersion.clear();
        const auto appendDriverEvidence = [this](const char* label,
                                                 const std::string& value)
        {
            if (value.empty())
            {
                return;
            }

            if (!m_capabilities.driverVersion.empty())
            {
                m_capabilities.driverVersion += "; ";
            }
            m_capabilities.driverVersion += label;
            m_capabilities.driverVersion += "=";
            m_capabilities.driverVersion += value;
        };

        // VK_VERSION_* only describes the core API version.  Vulkan defines
        // VkPhysicalDeviceProperties::driverVersion as vendor-specific, so
        // keep the raw value instead of decoding it with the generic macros.
        appendDriverEvidence("driverName", driverProperties.driverName);
        appendDriverEvidence("driverInfo", driverProperties.driverInfo);
        if (props.driverVersion != 0)
        {
            std::array<char, 11> rawDriverVersion = {};
            std::snprintf(rawDriverVersion.data(),
                          rawDriverVersion.size(),
                          "0x%08x",
                          static_cast<unsigned int>(props.driverVersion));
            appendDriverEvidence("rawDriverVersion",
                                 rawDriverVersion.data());
        }
        if (m_capabilities.driverVersion.empty())
        {
            RVX_RHI_WARN(
                "Vulkan physical device '{}' returned no driverName, driverInfo, or raw driverVersion; omitting driver identity",
                m_capabilities.adapterName);
        }

        // Calculate VRAM
        for (uint32 i = 0; i < memProps.memoryHeapCount; ++i)
        {
            if (memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            {
                m_capabilities.dedicatedVideoMemory = std::max(
                    m_capabilities.dedicatedVideoMemory,
                    static_cast<uint64>(memProps.memoryHeaps[i].size));
            }
        }

        // Capabilities are logical-device facts.  Do not re-query physical
        // availability here: an extension or feature that was not enabled is
        // unavailable to RHI callers.
        // Descriptor indexing is enabled as a Vulkan feature fact, but the
        // backend has not implemented the RHI bindless resource model.
        m_capabilities.supportsBindless = false;

        // Publish ray tracing only after its optional extension set, feature
        // chain, physical limits, and every RHI entry point are available on the
        // logical device.  This lets raster-only hardware retain the Vulkan
        // backend without accidentally advertising a partial RT implementation.
        const bool hasRayTracingImplementation =
            m_enabledRayTracing && m_rayTracingFunctions.IsComplete();
        m_capabilities.supportsRaytracing = hasRayTracingImplementation;
        m_capabilities.supportsRaytracingPipeline =
            hasRayTracingImplementation;
        m_capabilities.supportsRayQuery = false;
        m_capabilities.supportsAccelerationStructureUpdate =
            hasRayTracingImplementation;
        m_capabilities.supportsAccelerationStructureCompaction =
            hasRayTracingImplementation;
        m_capabilities.maxRayRecursionDepth = hasRayTracingImplementation
            ? m_rayTracingPipelineProperties.maxRayRecursionDepth
            : 0;
        m_capabilities.shaderGroupHandleSize = hasRayTracingImplementation
            ? m_rayTracingPipelineProperties.shaderGroupHandleSize
            : 0;
        m_capabilities.shaderGroupHandleAlignment = hasRayTracingImplementation
            ? m_rayTracingPipelineProperties.shaderGroupHandleAlignment
            : 0;
        m_capabilities.shaderTableBaseAlignment = hasRayTracingImplementation
            ? m_rayTracingPipelineProperties.shaderGroupBaseAlignment
            : 0;

        // Mesh/task shader extension and feature chains are not enabled on this
        // logical device, so physical-device availability must not be reported.
        m_capabilities.supportsMeshShaders = false;

        // Fragment shading rate is not enabled on this logical device.
        m_capabilities.supportsVariableRateShading = false;

        m_capabilities.constantBufferRangeAlignment = props.limits.minUniformBufferOffsetAlignment;
        m_capabilities.maxConstantBufferRange = props.limits.maxUniformBufferRange;
        // Timestamp support and width belong to the selected Graphics family.
        m_graphicsTimestampValidBits = 0;
        m_capabilities.supportsTimestampQueries = false;
        m_capabilities.supportsOcclusionQueries = false;
        m_capabilities.supportsPipelineStatisticsQueries = false;
        m_capabilities.timestampFrequency = 0;
        uint32 familyCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> families(familyCount);
        vkGetPhysicalDeviceQueueFamilyProperties(m_physicalDevice, &familyCount, families.data());
        if (m_queueFamilies.graphicsFamily &&
            *m_queueFamilies.graphicsFamily < familyCount &&
            std::isfinite(props.limits.timestampPeriod) && props.limits.timestampPeriod > 0.0f)
        {
            const uint32 bits = families[*m_queueFamilies.graphicsFamily].timestampValidBits;
            const double frequency = std::round(1000000000.0 / props.limits.timestampPeriod);
            if (bits > 0 && bits <= 64 && frequency >= 1.0 &&
                frequency < static_cast<double>(std::numeric_limits<uint64>::max()))
            {
                m_graphicsTimestampValidBits = static_cast<uint8>(bits);
                m_capabilities.timestampFrequency = static_cast<uint64>(frequency);
                m_capabilities.supportsTimestampQueries = true;
            }
        }
        m_capabilities.supportsHostFenceSignal = true;
        m_capabilities.supportsDefaultQueueFenceSignal = true;
        m_capabilities.supportsExplicitQueueFenceSignal = true;
        m_capabilities.supportsQueueFenceWait = false;
        m_capabilities.supportsMultiQueueBatchSubmit = true;
        m_capabilities.supportsQueueSubmissionPlan = true;
        m_capabilities.emulatesQueueFences = false;

        RVX_RHI_DEBUG("Vulkan Capabilities: Raytracing={}, RaytracingImplementation={}, MeshShaders={}, VRS={}",
            m_capabilities.supportsRaytracing,
            hasRayTracingImplementation,
            m_capabilities.supportsMeshShaders,
            m_capabilities.supportsVariableRateShading);

        // Limits
        m_capabilities.maxTextureSize = props.limits.maxImageDimension2D;
        m_capabilities.maxTextureSize2D = props.limits.maxImageDimension2D;
        m_capabilities.maxTextureSize3D = props.limits.maxImageDimension3D;
        m_capabilities.maxTextureSizeCube = props.limits.maxImageDimensionCube;
        m_capabilities.maxTextureArrayLayers = props.limits.maxImageArrayLayers;
        m_capabilities.maxTextureLayers = props.limits.maxImageArrayLayers;
        m_capabilities.maxColorAttachments = props.limits.maxColorAttachments;
        m_capabilities.maxComputeWorkGroupSize[0] = props.limits.maxComputeWorkGroupSize[0];
        m_capabilities.maxComputeWorkGroupSize[1] = props.limits.maxComputeWorkGroupSize[1];
        m_capabilities.maxComputeWorkGroupSize[2] = props.limits.maxComputeWorkGroupSize[2];
        m_capabilities.maxPushConstantSize = props.limits.maxPushConstantsSize;

        m_capabilities.supportsIndependentColorAttachmentBlend =
            m_enabledIndependentBlend;
        for (uint32 value = 1;
             value < static_cast<uint32>(RHIFormat::Count);
             ++value)
        {
            const RHIFormat format = static_cast<RHIFormat>(value);
            const VkFormat nativeFormat = ToVkFormat(format);
            if (nativeFormat == VK_FORMAT_UNDEFINED)
            {
                continue;
            }

            VkFormatProperties formatProperties{};
            vkGetPhysicalDeviceFormatProperties(
                m_physicalDevice, nativeFormat, &formatProperties);
            const VkFormatFeatureFlags features =
                formatProperties.optimalTilingFeatures;
            RHIFormatCapabilities& published =
                m_capabilities.formatCapabilities[value];
            published.colorAttachment =
                (features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) != 0;
            published.colorAttachmentBlend =
                published.colorAttachment &&
                (features &
                 VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0;
        }

        // Vulkan-specific
        m_capabilities.vulkan.maxPushConstantSize = props.limits.maxPushConstantsSize;
        m_capabilities.vulkan.supportsDescriptorIndexing = m_enabledDescriptorIndexing;
        auto& arrays = m_capabilities.vulkan;
        arrays.sampledImageNonUniformIndexing = m_enabledSampledImageNonUniformIndexing;
        arrays.storageBufferNonUniformIndexing = m_enabledStorageBufferNonUniformIndexing;
        const auto& limits = props.limits;
        arrays.maxSampledImages = std::min(limits.maxPerStageDescriptorSampledImages,
                                           limits.maxDescriptorSetSampledImages);
        arrays.maxStorageBuffers = std::min(limits.maxPerStageDescriptorStorageBuffers,
                                            limits.maxDescriptorSetStorageBuffers);
        arrays.maxStorageImages = std::min(limits.maxPerStageDescriptorStorageImages,
                                           limits.maxDescriptorSetStorageImages);
        arrays.maxUniformBuffers = std::min(limits.maxPerStageDescriptorUniformBuffers,
                                            limits.maxDescriptorSetUniformBuffers);
        arrays.maxSamplers = std::min(limits.maxPerStageDescriptorSamplers,
                                      limits.maxDescriptorSetSamplers);
        arrays.maxStageResources = limits.maxPerStageResources;
        arrays.maxAccelerationStructures = hasRayTracingImplementation
            ? std::min(m_accelerationStructureProperties.maxPerStageDescriptorAccelerationStructures,
                       m_accelerationStructureProperties.maxDescriptorSetAccelerationStructures)
            : 0u;
        m_capabilities.vulkan.supportsBufferDeviceAddress = m_enabledBufferDeviceAddress;
        m_capabilities.vulkan.apiVersion = props.apiVersion;

        // Dynamic state and advanced features
        m_capabilities.supportsDepthBounds = false;
        // wideLines is neither enabled nor represented by the RHI semantic.
        m_capabilities.supportsDynamicLineWidth = false;
        m_capabilities.supportsSeparateStencilRef = true;       // Vulkan supports separate stencil refs
        m_capabilities.supportsSplitBarrier = false;            // Event-based split barriers are not implemented yet
        m_capabilities.supportsSecondaryCommandBuffer = false;
        const VulkanIndexedIndirectExecutionSelection indirectSelection =
            SelectVulkanIndexedIndirectExecutionSelection({
                m_enabledMultiDrawIndirect,
                m_indexedIndirectCountDispatch,
                props.limits.maxDrawIndirectCount});
        m_capabilities.indexedIndirectExecution.supportsFixedCount =
            indirectSelection.supportsFixedCount;
        m_capabilities.indexedIndirectExecution.supportsCountBuffer =
            indirectSelection.supportsCountBuffer;
        m_capabilities.indexedIndirectExecution.supportsFirstInstance =
            m_enabledDrawIndirectFirstInstance;
        m_capabilities.indexedIndirectExecution.requiresExactCommandStride = false;
        m_capabilities.indexedIndirectExecution.indexedCommandSize = sizeof(IndirectDrawIndexedCommand);
        m_capabilities.indexedIndirectExecution.minCommandStride = sizeof(IndirectDrawIndexedCommand);
        m_capabilities.indexedIndirectExecution.commandStrideAlignment = 4;
        m_capabilities.indexedIndirectExecution.argumentOffsetAlignment = 4;
        m_capabilities.indexedIndirectExecution.countOffsetAlignment = 4;
        m_capabilities.indexedIndirectExecution.maxDrawCount =
            indirectSelection.maxDrawCount;
        m_capabilities.indexedIndirectExecution.countValueSize = sizeof(uint32);
        m_capabilities.indexedIndirectExecution.requiredArgumentState = RHIResourceState::IndirectArgument;
        m_capabilities.indexedIndirectExecution.requiredCountState = RHIResourceState::IndirectArgument;
        m_capabilities.supportsIndirectDrawCount =
            m_capabilities.indexedIndirectExecution.supportsCountBuffer;
        m_capabilities.supportsComputePipeline = true;          // Vulkan exposes compute pipelines in the base API
        m_capabilities.queueTopology.completionMode = RHIQueueCompletionMode::NativeTimeline;
        const bool hasDedicatedComputeQueue =
            GetComputeQueueFamily() != GetGraphicsQueueFamily() ||
            GetComputeQueue() != GetGraphicsQueue();
        GPUQueueDomain copyDomain = GPUQueueDomain::Copy;
        if (GetTransferQueueFamily() == GetGraphicsQueueFamily() &&
            GetTransferQueue() == GetGraphicsQueue())
        {
            copyDomain = GPUQueueDomain::Graphics;
        }
        else if (GetTransferQueueFamily() == GetComputeQueueFamily() &&
                 GetTransferQueue() == GetComputeQueue())
        {
            copyDomain = hasDedicatedComputeQueue
                ? GPUQueueDomain::Compute
                : GPUQueueDomain::Graphics;
        }
        m_capabilities.queueTopology.logicalQueueDomains = {
            GPUQueueDomain::Graphics,
            hasDedicatedComputeQueue ? GPUQueueDomain::Compute
                                     : GPUQueueDomain::Graphics,
            copyDomain,
        };
        std::array<bool, 3> activeDomains{};
        for (GPUQueueDomain domain :
             m_capabilities.queueTopology.logicalQueueDomains)
        {
            activeDomains[static_cast<uint8>(domain)] = true;
        }
        m_capabilities.queueTopology.activeDomainCount =
            static_cast<uint8>(std::count(activeDomains.begin(),
                                          activeDomains.end(),
                                          true));
        m_capabilities.supportsAsyncCompute = hasDedicatedComputeQueue;
        m_capabilities.supportsDescriptorSets = true;
        m_capabilities.supportsDynamicDescriptorOffsets = true;
        m_capabilities.maxDescriptorSets = std::min(4u, limits.maxBoundDescriptorSets);
        m_capabilities.supportsExplicitResourceBarriers = true;
        m_capabilities.supportsBufferRangeBarriers = true;
        m_capabilities.emulatesResourceBarriers = false;
        m_capabilities.supportsMemoryBudgetQuery = m_enabledMemoryBudget;
        m_capabilities.supportsPersistentMapping = true;        // Vulkan supports persistent mapping
        m_capabilities.supportsExplicitHeapManagement = true;   // Vulkan backend implements explicit heaps
    }

    // =============================================================================
    // Frame Management
    // =============================================================================
    void VulkanDevice::BeginFrame()
    {
        std::lock_guard<std::mutex> lock(m_graphicsQueueMutex);
        if (QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            return;
        }
        const uint32 frameIndex = m_currentFrameIndex;

        // Reuse the existing wait/reset calls for both slot fences. Headless
        // frames and unsuccessful acquisitions have no WSI signal to await.
        const VkFence fences[]{m_frameFences[frameIndex], m_acquireFences[frameIndex]};
        const uint32 count = m_acquirePending[frameIndex] ? 2u : 1u;
        VkResult result = m_queueDispatch.waitForFences(m_device, count, fences, VK_TRUE, UINT64_MAX);
        if (result != VK_SUCCESS)
        {
            ReportRuntimeFailureLocked(
                result, RHIDeviceFaultOperation::FenceWait, "Vulkan frame fence wait failed");
            return;
        }
        // A reset error cannot invalidate the completed wait. In particular,
        // the failure drain must not wait again on a possibly reset fence.
        m_acquirePending[frameIndex] = false;
        result = vkResetFences(m_device, count, fences);
        if (result != VK_SUCCESS)
        {
            ReportRuntimeFailureLocked(
                result, RHIDeviceFaultOperation::FenceWait, "Vulkan frame fence reset failed");
            return;
        }
        m_frameFenceArmed[frameIndex] = true;
        ProcessDeferredSemaphoreDestroys(false);
    }

    void VulkanDevice::EndFrame()
    {
        std::lock_guard<std::mutex> lock(m_graphicsQueueMutex);
        if (QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            return;
        }
        const uint32 frameIndex = m_currentFrameIndex;
        if (m_frameFenceArmed[frameIndex])
        {
            // AbortFrame and a frame with no graphics submission still need
            // completion evidence before this frame slot is reused.
            VkSubmitInfo submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
            const VkResult result = m_queueDispatch.queueSubmit(
                m_graphicsQueue,
                1,
                &submitInfo,
                m_frameFences[frameIndex]);
            if (result != VK_SUCCESS)
            {
                ReportRuntimeFailureLocked(
                    result, RHIDeviceFaultOperation::CommandSubmission,
                    "Vulkan empty frame-fence submission failed");
                return;
            }
            m_frameFenceArmed[frameIndex] = false;
        }
        m_currentFrameIndex = (m_currentFrameIndex + 1) % RVX_MAX_FRAME_COUNT;
    }

    VkFence VulkanDevice::GetArmedFrameFenceForSubmission() const
    {
        return m_frameFenceArmed[m_currentFrameIndex]
            ? m_frameFences[m_currentFrameIndex]
            : VK_NULL_HANDLE;
    }

    void VulkanDevice::MarkArmedFrameFenceSubmitted(VkFence fence)
    {
        if (fence == m_frameFences[m_currentFrameIndex] &&
            m_frameFenceArmed[m_currentFrameIndex])
        {
            m_frameFenceArmed[m_currentFrameIndex] = false;
        }
    }

    VkSemaphore VulkanDevice::GetRenderFinishedSemaphore() const
    {
        if (m_primarySwapChain)
        {
            VkSemaphore semaphore = m_primarySwapChain->GetCurrentRenderFinishedSemaphore();
            if (semaphore != VK_NULL_HANDLE)
            {
                return semaphore;
            }
        }
        return m_renderFinishedSemaphores[m_currentFrameIndex];
    }

    VkResult VulkanDevice::AcquirePresentationImage(VkSwapchainKHR chain, uint32& imageIndex)
    {
        std::lock_guard lock(m_graphicsQueueMutex);
        const uint32 slot = m_currentFrameIndex;
        if (QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready || m_acquirePending[slot])
            return VK_ERROR_INITIALIZATION_FAILED;

        if (!m_acquireFences[slot])
        {
            VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            VkFence created = VK_NULL_HANDLE;
            const VkResult result = m_queueDispatch.createFence(m_device, &info, nullptr, &created);
            if (result != VK_SUCCESS)
                return result;
            m_acquireFences[slot] = created;
        }

        const VkResult result = m_queueDispatch.acquireNextImage(
            m_device, chain, UINT64_MAX, m_imageAvailableSemaphores[slot],
            m_acquireFences[slot], &imageIndex);
        m_acquirePending[slot] = result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
        return result;
    }

    VkResult VulkanDevice::WaitForAcquiresLocked() noexcept
    {
        // vkDeviceWaitIdle only covers queues. A signalled acquire semaphore
        // may have no consumer when submission failed before Graphics.
        for (uint32 slot = 0; slot < RVX_MAX_FRAME_COUNT; ++slot)
        {
            if (!m_acquirePending[slot])
                continue;
            const VkResult result = m_queueDispatch.waitForFences(
                m_device, 1, &m_acquireFences[slot], VK_TRUE, UINT64_MAX);
            if (result != VK_SUCCESS)
                return result;

            // Raw swap-chain callers may wait idle and reacquire without a
            // BeginFrame call. Retire each completed fence exactly once.
            m_acquirePending[slot] = false;
            const VkResult reset = vkResetFences(m_device, 1, &m_acquireFences[slot]);
            if (reset != VK_SUCCESS)
                return reset;
        }
        return VK_SUCCESS;
    }

    void VulkanDevice::WaitIdle()
    {
        if (!m_device)
            return;

        // Exclude a submit between the idle proof and forced retirement.
        std::lock_guard<std::mutex> lock(m_graphicsQueueMutex);
        if (QueryRuntimeStatus() == RHIDeviceRuntimeStatus::Ready)
        {
            const VkResult deviceIdle = m_queueDispatch.deviceWaitIdle(m_device);
            const VkResult result = deviceIdle == VK_SUCCESS ? WaitForAcquiresLocked() : deviceIdle;
            if (result != VK_SUCCESS)
            {
                SettleRuntimeFailureLocked(result, RHIDeviceFaultOperation::Shutdown,
                                           "Vulkan device idle wait failed",
                                           deviceIdle == VK_ERROR_DEVICE_LOST);
            }
        }
        // A published terminal fault already settled every physical queue or
        // confirmed device loss. No submission can enter after publication.
        ProcessDeferredSemaphoreDestroys(true);
    }

    namespace
    {
        constexpr uint32 RVX_DRAIN_ATTEMPT_MASK = 0x00ffffffu;
    }

    void VulkanDevice::PublishFailureDrainProgress(const VulkanFailureDrainSnapshot& progress) noexcept
    {
        // High 32 bits are the signed native result, then attempts (24) and stage (8).
        const uint64 failure = std::bit_cast<uint32>(static_cast<int32>(progress.lastWaitFailure));
        const uint64 state = (failure << 32u) |
                             (static_cast<uint64>(progress.attempts) << 8u) |
                             static_cast<uint8>(progress.stage);
        m_failureDrainProgress.store(state, std::memory_order_release);
    }

    VulkanFailureDrainSnapshot VulkanDevice::GetFailureDrainSnapshot() const noexcept
    {
        const uint64 state = m_failureDrainProgress.load(std::memory_order_acquire);
        if (state == 0)
        {
            return {};
        }
        // Non-idle state synchronizes with the one-time first-fault assignment.
        return {
            .stage = static_cast<VulkanFailureDrainStage>(state & 0xffu),
            .attempts = static_cast<uint32>(state >> 8u) & RVX_DRAIN_ATTEMPT_MASK,
            .firstFailure = m_drainFirstFailure,
            .firstOperation = m_drainFirstOperation,
            .lastWaitFailure = static_cast<VkResult>(
                std::bit_cast<int32>(static_cast<uint32>(state >> 32u))),
        };
    }

    VkResult VulkanDevice::DrainFailedDeviceLocked(VulkanFailureDrainSnapshot& progress) noexcept
    {
        // The caller still owns the borrowed command contexts, graph leases and
        // older frames. Returning zero would relinquish that ownership. Never
        // wait for the unsent terminal fence or treat OOM as device loss.
        const std::array queues{m_graphicsQueue, m_computeQueue, m_transferQueue};
        const auto publishStage = [&](VulkanFailureDrainStage stage) noexcept
        {
            progress.stage = stage;
            PublishFailureDrainProgress(progress);
        };
        for (;;)
        {
            if (progress.attempts < RVX_DRAIN_ATTEMPT_MASK)
                ++progress.attempts;
            publishStage(VulkanFailureDrainStage::DeviceIdle);
            VkResult result = m_queueDispatch.deviceWaitIdle(m_device);
            if (result != VK_SUCCESS)
                progress.lastWaitFailure = result;
            if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST)
            {
                publishStage(VulkanFailureDrainStage::QueueIdle);
                // Logical queues may alias. A partial set of successful waits
                // never substitutes for a device-wide completion proof.
                for (size_t i = 0; i < queues.size(); ++i)
                {
                    const auto end = queues.begin() + i;
                    if (!queues[i] || std::find(queues.begin(), end, queues[i]) != end)
                        continue;
                    result = m_queueDispatch.queueWaitIdle(queues[i]);
                    if (result != VK_SUCCESS)
                        break;
                }
            }
            if (result == VK_SUCCESS)
            {
                publishStage(VulkanFailureDrainStage::Acquires);
                result = WaitForAcquiresLocked();
            }
            if (result != VK_SUCCESS)
                progress.lastWaitFailure = result;
            if (result == VK_SUCCESS || result == VK_ERROR_DEVICE_LOST)
                return result;
            publishStage(VulkanFailureDrainStage::RetryDelay);

            // Like WaitIdle, this terminal-only barrier can block. Retain the
            // submit stack across transient wait failures. A timeout is never
            // completion evidence and must not trigger unsafe stack unwinding.
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    RHIDeviceRuntimeStatus VulkanDevice::QueryRuntimeStatus() const noexcept
    {
        return m_runtimeStatus.load(std::memory_order_acquire);
    }

    RHIDeviceFault VulkanDevice::GetLastDeviceFault() const
    {
        RHIDeviceFault fault;
        fault.status = QueryRuntimeStatus();
        fault.operation =
            m_lastFaultOperation.load(std::memory_order_acquire);
        fault.backend = RHIBackendType::Vulkan;
        fault.nativeError =
            m_lastFaultNativeError.load(std::memory_order_acquire);
        fault.sequence = m_faultSequence.load(std::memory_order_acquire);
        {
            std::lock_guard lock(m_deviceFaultMutex);
            fault.message = m_deviceFaultMessage;
        }
        return fault;
    }

    void VulkanDevice::ReportRuntimeFailure(
        VkResult result,
        RHIDeviceFaultOperation operation,
        const char* message) noexcept
    {
        std::lock_guard<std::mutex> lock(m_graphicsQueueMutex);
        ReportRuntimeFailureLocked(result, operation, message);
    }

    void VulkanDevice::ReportRuntimeFailureLocked(
        VkResult result,
        RHIDeviceFaultOperation operation,
        const char* message) noexcept
    {
        SettleRuntimeFailureLocked(result, operation, message, false);
    }

    void VulkanDevice::SettleRuntimeFailureLocked(
        VkResult result,
        RHIDeviceFaultOperation operation,
        const char* message,
        bool lossObservedByDeviceIdle) noexcept
    {
        if (QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
            return;

        const auto terminalStatus = result == VK_ERROR_DEVICE_LOST
            ? RHIDeviceRuntimeStatus::DeviceLost
            : RHIDeviceRuntimeStatus::FatalError;
        // A timeline wait or queue submission can report device loss while
        // earlier command buffers still have pending work. Settle the native
        // queue state before terminal status lets their owners release them.
        // A device idle wait that already returned loss supplies this boundary.
        // Record the initiating failure before a driver wait can block.
        m_drainFirstFailure = result;
        m_drainFirstOperation = operation;
        VulkanFailureDrainSnapshot progress;
        const VkResult drainResult = lossObservedByDeviceIdle
            ? VK_ERROR_DEVICE_LOST
            : (m_device ? DrainFailedDeviceLocked(progress) : VK_SUCCESS);
        if (drainResult == VK_ERROR_DEVICE_LOST)
        {
            progress.stage = VulkanFailureDrainStage::DeviceLost;
            progress.lastWaitFailure = drainResult;
        }
        else
        {
            progress.stage = VulkanFailureDrainStage::Drained;
        }
        PublishFailureDrainProgress(progress);
        const bool lostDuringDrain = result != VK_ERROR_DEVICE_LOST &&
                                     drainResult == VK_ERROR_DEVICE_LOST;
        m_lastFaultNativeError.store(static_cast<uint32>(result),
                                     std::memory_order_release);
        m_lastFaultOperation.store(operation, std::memory_order_release);
        m_faultSequence.store(1, std::memory_order_release);
        try
        {
            const std::string deviceFault =
                terminalStatus == RHIDeviceRuntimeStatus::DeviceLost &&
                    drainResult == VK_ERROR_DEVICE_LOST
                    ? CaptureDeviceFaultDescription()
                    : std::string{};
            {
                std::lock_guard lock(m_deviceFaultMutex);
                m_deviceFaultMessage = message != nullptr
                                           ? message
                                           : "Vulkan device reported a terminal runtime failure";
                m_deviceFaultMessage += ": ";
                m_deviceFaultMessage += VkResultToString(result);
                if (lostDuringDrain)
                    m_deviceFaultMessage += " | device lost during failure drain";
                if (!deviceFault.empty())
                {
                    m_deviceFaultMessage += " | ";
                    m_deviceFaultMessage += deviceFault;
                }
            }
        }
        catch (...)
        {
            // Failure publication must remain noexcept even if optional
            // diagnostics cannot be captured or stored.
        }
        m_runtimeStatus.store(terminalStatus, std::memory_order_release);
        try
        {
            RVX_RHI_ERROR("{}: {}",
                          message != nullptr ? message : "Vulkan runtime failure",
                          VkResultToString(result));
        }
        catch (...)
        {
            // Logging is best effort on a terminal device-failure path.
        }
    }

    std::string VulkanDevice::CaptureDeviceFaultDescription() const
    {
#ifdef VK_EXT_device_fault
        if (!m_deviceFaultEnabled || m_device == VK_NULL_HANDLE)
        {
            return {};
        }
        const auto getDeviceFaultInfo =
            reinterpret_cast<PFN_vkGetDeviceFaultInfoEXT>(
                vkGetDeviceProcAddr(m_device, "vkGetDeviceFaultInfoEXT"));
        if (getDeviceFaultInfo == nullptr)
        {
            return {};
        }

        VkDeviceFaultCountsEXT counts = {
            VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
        if (getDeviceFaultInfo(m_device, &counts, nullptr) != VK_SUCCESS)
        {
            return {};
        }

        std::vector<VkDeviceFaultAddressInfoEXT> addresses(
            counts.addressInfoCount);
        std::vector<VkDeviceFaultVendorInfoEXT> vendorInfos(
            counts.vendorInfoCount);
        std::vector<uint8> vendorBinary(counts.vendorBinarySize);
        VkDeviceFaultInfoEXT info = {
            VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
        info.pAddressInfos = addresses.data();
        info.pVendorInfos = vendorInfos.data();
        info.pVendorBinaryData = vendorBinary.data();
        if (getDeviceFaultInfo(m_device, &counts, &info) != VK_SUCCESS)
        {
            return {};
        }

        std::ostringstream stream;
        stream << "VK_EXT_device_fault description='" << info.description
               << "', addresses=" << counts.addressInfoCount
               << ", vendorRecords=" << counts.vendorInfoCount
               << ", vendorBinaryBytes=" << counts.vendorBinarySize;
        return stream.str();
#else
        return {};
#endif
    }

    void VulkanDevice::EnqueueDeferredSemaphoreDestroy(std::vector<VkSemaphore> semaphores, VkQueue signalQueue)
    {
        if (semaphores.empty())
            return;

        const auto release = [&](const std::vector<VkSemaphore>& pending)
        {
            for (VkSemaphore semaphore : pending)
            {
                if (semaphore)
                    m_queueDispatch.destroySemaphore(m_device, semaphore, nullptr);
            }
        };
        if (QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            release(semaphores);
            return;
        }
        if (!signalQueue)
        {
            ReportRuntimeFailureLocked(VK_ERROR_INITIALIZATION_FAILED,
                RHIDeviceFaultOperation::CommandSubmission,
                "Vulkan semaphore retirement requires a terminal queue");
            release(semaphores);
            return;
        }

        VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fence = VK_NULL_HANDLE;
        VkResult result = m_queueDispatch.createFence(m_device, &fenceInfo, nullptr, &fence);
        if (result != VK_SUCCESS)
        {
            ReportRuntimeFailureLocked(result, RHIDeviceFaultOperation::CommandSubmission,
                                       "Vulkan deferred semaphore fence creation failed");
            release(semaphores);
            return;
        }

        VkSubmitInfo submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        result = m_queueDispatch.queueSubmit(signalQueue, 1, &submitInfo, fence);
        if (result != VK_SUCCESS)
        {
            ReportRuntimeFailureLocked(result, RHIDeviceFaultOperation::CommandSubmission,
                                       "Vulkan deferred semaphore submission failed");
            vkDestroyFence(m_device, fence, nullptr);
            release(semaphores);
            return;
        }

        DeferredSemaphoreDestroy pending{std::move(semaphores), fence};
        try
        {
            m_deferredSemaphoreDestroys.push_back(std::move(pending));
        }
        catch (const std::bad_alloc&)
        {
            // The cleanup fence is already in flight. Retain the entire record
            // until the same failure barrier used by a rejected submit.
            ReportRuntimeFailureLocked(VK_ERROR_OUT_OF_HOST_MEMORY,
                RHIDeviceFaultOperation::CommandSubmission,
                "Vulkan deferred semaphore retirement allocation failed");
            vkDestroyFence(m_device, fence, nullptr);
            release(pending.semaphores);
        }
    }

    void VulkanDevice::ProcessDeferredSemaphoreDestroys(bool force)
    {
        // Both callers hold the queue mutex through proof and destruction.

        auto it = m_deferredSemaphoreDestroys.begin();
        while (it != m_deferredSemaphoreDestroys.end())
        {
            VkResult status = force ? VK_SUCCESS : m_queueDispatch.getFenceStatus(m_device, it->fence);
            if (status == VK_NOT_READY)
            {
                ++it;
                continue;
            }

            if (status != VK_SUCCESS)
            {
                ReportRuntimeFailureLocked(status, RHIDeviceFaultOperation::FencePoll,
                                           "Vulkan deferred semaphore fence poll failed");
                force = true;
            }

            for (VkSemaphore semaphore : it->semaphores)
            {
                if (semaphore != VK_NULL_HANDLE)
                    m_queueDispatch.destroySemaphore(m_device, semaphore, nullptr);
            }

            if (it->fence != VK_NULL_HANDLE)
                vkDestroyFence(m_device, it->fence, nullptr);

            it = m_deferredSemaphoreDestroys.erase(it);
        }
    }

    // =============================================================================
    // Resource Creation (Forward declarations - implemented in VulkanResources.cpp)
    // =============================================================================
    RHIBufferRef VulkanDevice::CreateBuffer(const RHIBufferDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::Buffer, desc.size);
        return CreateVulkanBuffer(this, desc);
    }

    RHITextureRef VulkanDevice::CreateTexture(const RHITextureDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::Texture);
        return CreateVulkanTexture(this, desc);
    }

    RHITextureViewRef VulkanDevice::CreateTextureView(RHITexture* texture, const RHITextureViewDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::TextureView);
        return CreateVulkanTextureView(this, texture, desc);
    }

    RHISamplerRef VulkanDevice::CreateSampler(const RHISamplerDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::Sampler);
        return CreateVulkanSampler(this, desc);
    }

    RHIShaderRef VulkanDevice::CreateShader(const RHIShaderDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::Shader);
        return CreateVulkanShader(this, desc);
    }

    // =============================================================================
    // Memory Heap Management
    // =============================================================================
    RHIHeapRef VulkanDevice::CreateHeap(const RHIHeapDesc& desc)
    {
        return CreateVulkanHeap(this, desc);
    }

    RHITextureRef VulkanDevice::CreatePlacedTexture(RHIHeap* heap, uint64 offset, const RHITextureDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::Texture);
        return CreateVulkanPlacedTexture(this, heap, offset, desc);
    }

    RHIBufferRef VulkanDevice::CreatePlacedBuffer(RHIHeap* heap, uint64 offset, const RHIBufferDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::Buffer, desc.size);
        return CreateVulkanPlacedBuffer(this, heap, offset, desc);
    }

    IRHIDevice::MemoryRequirements VulkanDevice::GetTextureMemoryRequirements(const RHITextureDesc& desc)
    {
        // Create a temporary image to query memory requirements
        VkImageCreateInfo imageInfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};

        switch (desc.dimension)
        {
            case RHITextureDimension::Texture1D:
                imageInfo.imageType = VK_IMAGE_TYPE_1D;
                break;
            case RHITextureDimension::Texture2D:
                imageInfo.imageType = VK_IMAGE_TYPE_2D;
                break;
            case RHITextureDimension::Texture3D:
                imageInfo.imageType = VK_IMAGE_TYPE_3D;
                break;
            case RHITextureDimension::TextureCube:
                imageInfo.imageType = VK_IMAGE_TYPE_2D;
                imageInfo.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
                break;
        }

        imageInfo.extent.width = desc.width;
        imageInfo.extent.height = desc.height;
        imageInfo.extent.depth = desc.depth;
        imageInfo.mipLevels = desc.mipLevels;
        imageInfo.arrayLayers = GetTexturePhysicalLayerCount(desc);
        imageInfo.format = ToVkFormat(desc.format);
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.samples = static_cast<VkSampleCountFlagBits>(desc.sampleCount);

        // Usage flags
        imageInfo.usage = 0;
        if (HasFlag(desc.usage, RHITextureUsage::ShaderResource))
            imageInfo.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        if (HasFlag(desc.usage, RHITextureUsage::UnorderedAccess))
            imageInfo.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
        if (HasFlag(desc.usage, RHITextureUsage::RenderTarget))
            imageInfo.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (HasFlag(desc.usage, RHITextureUsage::DepthStencil))
            imageInfo.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;

        imageInfo.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        imageInfo.flags |= VK_IMAGE_CREATE_ALIAS_BIT;

        VkImage tempImage = VK_NULL_HANDLE;
        VkResult result = vkCreateImage(m_device, &imageInfo, nullptr, &tempImage);
        if (result != VK_SUCCESS)
        {
            RVX_RHI_ERROR("Failed to create temp image for memory requirements query");
            return {0, 65536};  // Fallback
        }

        VkMemoryRequirements memReqs;
        vkGetImageMemoryRequirements(m_device, tempImage, &memReqs);

        vkDestroyImage(m_device, tempImage, nullptr);

        return {memReqs.size, memReqs.alignment};
    }

    IRHIDevice::MemoryRequirements VulkanDevice::GetBufferMemoryRequirements(const RHIBufferDesc& desc)
    {
        VkBufferCreateInfo bufferInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufferInfo.size = desc.size;
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        bufferInfo.usage = ToVkBufferUsage(desc.usage);

        VkBuffer tempBuffer = VK_NULL_HANDLE;
        VkResult result = vkCreateBuffer(m_device, &bufferInfo, nullptr, &tempBuffer);
        if (result != VK_SUCCESS)
        {
            RVX_RHI_ERROR("Failed to create temp buffer for memory requirements query");
            return {desc.size, 256};  // Fallback
        }

        VkMemoryRequirements memReqs;
        vkGetBufferMemoryRequirements(m_device, tempBuffer, &memReqs);

        vkDestroyBuffer(m_device, tempBuffer, nullptr);

        return {memReqs.size, memReqs.alignment};
    }

    RHIDescriptorSetLayoutRef VulkanDevice::CreateDescriptorSetLayout(const RHIDescriptorSetLayoutDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::DescriptorSetLayout);
        return CreateVulkanDescriptorSetLayout(this, desc);
    }

    RHIPipelineLayoutRef VulkanDevice::CreatePipelineLayout(const RHIPipelineLayoutDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::PipelineLayout);
        return CreateVulkanPipelineLayout(this, desc);
    }

    RHIPipelineRef VulkanDevice::CreateGraphicsPipeline(const RHIGraphicsPipelineDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::GraphicsPipeline);
        if (desc.blendState.independentBlendEnable &&
            !m_enabledIndependentBlend)
        {
            RVX_RHI_ERROR(
                "Vulkan graphics pipeline preflight failed: independent blend was requested but the logical-device feature is disabled");
            return nullptr;
        }

        const RHIPipelineValidationResult validation =
            ValidateRHIGraphicsPipelineDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR(
                "Vulkan graphics pipeline preflight failed: {}",
                FormatRHIPipelineValidationResult(validation));
            return nullptr;
        }
        const RHIPipelineValidationResult capabilityValidation =
            ValidateRHIGraphicsPipelineCapabilities(desc, m_capabilities);
        if (!capabilityValidation)
        {
            RVX_RHI_ERROR(
                "Vulkan graphics pipeline capability preflight failed: {}",
                FormatRHIPipelineValidationResult(capabilityValidation));
            return nullptr;
        }
        return CreateVulkanGraphicsPipeline(this, desc);
    }

    RHIPipelineRef VulkanDevice::CreateComputePipeline(const RHIComputePipelineDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::ComputePipeline);
        return CreateVulkanComputePipeline(this, desc);
    }

    RHIPipelineRef VulkanDevice::CreateRayTracingPipeline(
        const RHIRayTracingPipelineDesc& desc)
    {
        if (!m_capabilities.supportsRaytracingPipeline)
        {
            RVX_RHI_WARN(
                "Vulkan ray tracing pipeline creation skipped because the complete RT implementation is unavailable");
            return nullptr;
        }

        return CreateVulkanRayTracingPipeline(this, desc);
    }

    RHIShaderTableRef VulkanDevice::CreateShaderTable(
        const RHIShaderTableDesc& desc)
    {
        if (!m_capabilities.supportsRaytracingPipeline)
        {
            RVX_RHI_WARN(
                "Vulkan shader table creation skipped because the complete RT implementation is unavailable");
            return nullptr;
        }

        return CreateVulkanShaderTable(this, desc);
    }

    RHIAccelerationStructureBuildSizes
    VulkanDevice::GetBottomLevelASBuildSizes(const RHIBottomLevelASDesc& desc)
    {
        if (!m_capabilities.supportsRaytracing ||
            !m_rayTracingFunctions.getAccelerationStructureBuildSizes)
        {
            return {};
        }

        const RHIRayTracingValidationResult validation =
            ValidateRHIBottomLevelASDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR("Vulkan BLAS size query rejected: {}",
                          validation.message);
            return {};
        }
        if (!ValidateVulkanRayTracingBuildFlags(
                m_capabilities, desc.buildFlags, "BLAS size query"))
        {
            return {};
        }
        if (!ValidateVulkanBottomLevelASDeviceLimits(
                m_accelerationStructureProperties,
                desc,
                "BLAS size query"))
        {
            return {};
        }

        std::vector<VkAccelerationStructureGeometryKHR> geometries;
        std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
        VkAccelerationStructureBuildGeometryInfoKHR buildInfo = {};
        if (!BuildVulkanBottomLevelASBuildInputs(
                m_physicalDevice,
                desc,
                ToVkAccelerationStructureBuildFlags(desc.buildFlags),
                geometries, ranges, buildInfo))
        {
            return {};
        }

        std::vector<uint32> primitiveCounts;
        primitiveCounts.reserve(ranges.size());
        for (const VkAccelerationStructureBuildRangeInfoKHR& range : ranges)
        {
            primitiveCounts.push_back(range.primitiveCount);
        }

        VkAccelerationStructureBuildSizesInfoKHR nativeSizes = {
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        m_rayTracingFunctions.getAccelerationStructureBuildSizes(
            m_device,
            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
            &buildInfo,
            primitiveCounts.data(),
            &nativeSizes);

        RHIAccelerationStructureBuildSizes sizes;
        sizes.accelerationStructureSize =
            AlignVulkanAccelerationStructureSize(
                nativeSizes.accelerationStructureSize);
        sizes.buildScratchSize = nativeSizes.buildScratchSize;
        sizes.updateScratchSize = nativeSizes.updateScratchSize;
        if (!sizes.IsValid())
        {
            RVX_RHI_ERROR(
                "Vulkan BLAS size query returned invalid or unaligned native sizes");
            return {};
        }
        return sizes;
    }

    RHIAccelerationStructureBuildSizes
    VulkanDevice::GetTopLevelASBuildSizes(const RHITopLevelASDesc& desc)
    {
        if (!m_capabilities.supportsRaytracing ||
            !m_rayTracingFunctions.getAccelerationStructureBuildSizes)
        {
            return {};
        }

        const RHIRayTracingValidationResult validation =
            ValidateRHITopLevelASDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR("Vulkan TLAS size query rejected: {}",
                          validation.message);
            return {};
        }
        if (!ValidateVulkanRayTracingBuildFlags(
                m_capabilities, desc.buildFlags, "TLAS size query"))
        {
            return {};
        }
        if (!ValidateVulkanTopLevelASDeviceLimits(
                m_accelerationStructureProperties,
                desc,
                "TLAS size query"))
        {
            return {};
        }

        VkAccelerationStructureGeometryKHR geometry = {};
        VkAccelerationStructureBuildRangeInfoKHR range = {};
        VkAccelerationStructureBuildGeometryInfoKHR buildInfo = {};
        if (!BuildVulkanTopLevelASBuildInputs(
                desc, ToVkAccelerationStructureBuildFlags(desc.buildFlags),
                geometry, range, buildInfo))
        {
            return {};
        }

        VkAccelerationStructureBuildSizesInfoKHR nativeSizes = {
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
        const uint32 primitiveCount = range.primitiveCount;
        m_rayTracingFunctions.getAccelerationStructureBuildSizes(
            m_device,
            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
            &buildInfo,
            &primitiveCount,
            &nativeSizes);

        RHIAccelerationStructureBuildSizes sizes;
        sizes.accelerationStructureSize =
            AlignVulkanAccelerationStructureSize(
                nativeSizes.accelerationStructureSize);
        sizes.buildScratchSize = nativeSizes.buildScratchSize;
        sizes.updateScratchSize = nativeSizes.updateScratchSize;
        if (!sizes.IsValid())
        {
            RVX_RHI_ERROR(
                "Vulkan TLAS size query returned invalid or unaligned native sizes");
            return {};
        }
        return sizes;
    }

    RHIAccelerationStructureRef VulkanDevice::CreateAccelerationStructure(
        const RHIAccelerationStructureDesc& desc)
    {
        return CreateVulkanAccelerationStructure(this, desc);
    }

    RHIAccelerationStructureCompactedSizeQueryRef
    VulkanDevice::CreateAccelerationStructureCompactedSizeQuery(
        const RHIAccelerationStructureCompactedSizeQueryDesc& desc)
    {
        return CreateVulkanAccelerationStructureCompactedSizeQuery(this, desc);
    }

    RHIDescriptorSetRef VulkanDevice::CreateDescriptorSet(const RHIDescriptorSetDesc& desc)
    {
        const ScopedRHICreationTimer creationTiming(RHICreationKind::DescriptorSet);
        return CreateVulkanDescriptorSet(this, desc);
    }

    RHIQueryPoolRef VulkanDevice::CreateQueryPool(const RHIQueryPoolDesc& desc)
    {
        const RHIQueryValidationResult validation = ValidateRHIQueryPoolDesc(desc);
        if (!validation)
        {
            RVX_RHI_ERROR("Vulkan query pool descriptor rejected: {}", validation.message);
            return {};
        }
        if (m_device == VK_NULL_HANDLE || desc.type != RHIQueryType::Timestamp ||
            !m_capabilities.supportsTimestampQueries || m_graphicsTimestampValidBits == 0)
        {
            RVX_RHI_ERROR("Vulkan query pool unavailable for type {}", static_cast<uint32>(desc.type));
            return {};
        }
        Ref<VulkanTimestampQueryPool> pool(new VulkanTimestampQueryPool(
            this, desc, m_capabilities.timestampFrequency, m_graphicsTimestampValidBits));
        if (pool->GetQueryPool() == VK_NULL_HANDLE)
        {
            return {};
        }
        return pool;
    }

    RHICommandContextRef VulkanDevice::CreateCommandContext(RHICommandQueueType type)
    {
        return CreateVulkanCommandContext(this, type);
    }

    uint64 VulkanDevice::SubmitCommandContext(RHICommandContext* context, RHIFence* signalFence)
    {
        return SubmitVulkanCommandContext(this, context, signalFence);
    }

    uint64 VulkanDevice::SubmitCommandContexts(std::span<RHICommandContext* const> contexts, RHIFence* signalFence)
    {
        return SubmitVulkanCommandContexts(this, contexts, signalFence);
    }

    uint64 VulkanDevice::SubmitQueuePlan(const RHIQueueSubmissionPlan& plan,
                                         RHIFence* terminalFence)
    {
        return SubmitVulkanQueuePlan(this, plan, terminalFence);
    }

    RHISwapChainRef VulkanDevice::CreateSwapChain(const RHISwapChainDesc& desc)
    {
        if (!IsNativeSurfaceValidFor(desc.surface, RHIBackendType::Vulkan))
        {
            RVX_RHI_ERROR("Vulkan swap chain requires a valid GLFW-backed surface");
            return nullptr;
        }
        auto swapChain = CreateVulkanSwapChain(this, desc);
        m_primarySwapChain = static_cast<VulkanSwapChain*>(swapChain.Get());
        return swapChain;
    }

    RHIFenceRef VulkanDevice::CreateFence(uint64 initialValue)
    {
        return CreateVulkanFence(this, initialValue);
    }

    void VulkanDevice::WaitForFence(RHIFence* fence, uint64 value)
    {
        WaitForVulkanFence(this, fence, value);
    }

    // =============================================================================
    // Factory Function
    // =============================================================================
    std::unique_ptr<IRHIDevice> CreateVulkanDevice(const RHIDeviceDesc& desc)
    {
        RVX_RHI_INFO("Creating RHI Device with backend: Vulkan");
        auto device = std::make_unique<VulkanDevice>(desc);

        if (!device->GetDevice() || !device->GetDescriptorPool())
        {
            return nullptr;
        }

        return device;
    }

#include "VulkanUpload.h"

    // =============================================================================
    // Upload Resources
    // =============================================================================
    RHIStagingBufferRef VulkanDevice::CreateStagingBuffer(const RHIStagingBufferDesc& desc)
    {
        return CreateVulkanStagingBuffer(this, desc);
    }

    RHIRingBufferRef VulkanDevice::CreateRingBuffer(const RHIRingBufferDesc& desc)
    {
        return CreateVulkanRingBuffer(this, desc);
    }

    // =============================================================================
    // Memory Statistics
    // =============================================================================
    RHIMemoryStats VulkanDevice::GetMemoryStats() const
    {
        RHIMemoryStats stats = {};

        if (!m_enabledMemoryBudget)
        {
            return stats;
        }

        // Query only because VK_EXT_memory_budget was enabled on the logical device.
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budgetProps = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 memProps = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
        memProps.pNext = &budgetProps;

        vkGetPhysicalDeviceMemoryProperties2(m_physicalDevice, &memProps);

        // Sum up device-local memory budget and usage
        for (uint32 i = 0; i < memProps.memoryProperties.memoryHeapCount; ++i)
        {
            if (memProps.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            {
                stats.budgetBytes += budgetProps.heapBudget[i];
                stats.currentUsageBytes += budgetProps.heapUsage[i];
            }
        }

        stats.totalAllocated = stats.currentUsageBytes;
        stats.totalUsed = stats.currentUsageBytes;

        return stats;
    }

    // =============================================================================
    // Debug Resource Groups
    // =============================================================================
    void VulkanDevice::BeginResourceGroup(const char* name)
    {
        (void)name;
        // Vulkan debug markers are per-command buffer, not per-resource
        // This is primarily for documentation purposes
    }

    void VulkanDevice::EndResourceGroup()
    {
        // No-op
    }

} // namespace RVX
