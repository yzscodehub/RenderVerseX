#include "VulkanSwapChain.h"
#include "RHI/RHICommandContext.h"
#include "VulkanCommandContext.h"
#include "VulkanDevice.h"
#include "VulkanResources.h"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <mutex>
#include <new>
#include <utility>

namespace RVX
{
    namespace
    {
        template<typename Value, typename Query>
        VkResult EnumerateSwapchainValues(std::vector<Value>& values, Query query)
        {
            uint32 count = 0;
            VkResult result = query(&count, nullptr);
            if (result != VK_SUCCESS)
            {
                return result;
            }
            if (count == 0)
            {
                return VK_ERROR_INITIALIZATION_FAILED;
            }

            values.resize(count);
            result = query(&count, values.data());
            if (result == VK_SUCCESS)
            {
                values.resize(count);
                if (count == 0)
                {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
            }
            return result;
        }

        // Own native objects until a complete generation can be published.
        // These images have never been acquired or used on a queue.
        struct PendingSwapchain
        {
            explicit PendingSwapchain(VkDevice nativeDevice)
                : device(nativeDevice)
            {
            }

            ~PendingSwapchain()
            {
                views.clear();
                buffers.clear();
                for (VkSemaphore semaphore : renderFinished)
                {
                    if (semaphore != VK_NULL_HANDLE)
                    {
                        vkDestroySemaphore(device, semaphore, nullptr);
                    }
                }
                if (handle != VK_NULL_HANDLE)
                {
                    vkDestroySwapchainKHR(device, handle, nullptr);
                }
            }

            VkDevice device;
            VkSwapchainKHR handle = VK_NULL_HANDLE;
            std::vector<RHITextureRef> buffers;
            std::vector<RHITextureViewRef> views;
            std::vector<VkSemaphore> renderFinished;
        };
    }

    VulkanSwapChain::VulkanSwapChain(VulkanDevice* device, const RHISwapChainDesc& desc)
        : m_device(device)
        , m_format(desc.config.format)
        , m_presentMode(desc.config.presentMode)
        , m_vsync(desc.config.vsync)
        , m_backendWindow(
              reinterpret_cast<GLFWwindow*>(desc.surface.backendWindow))
    {
        if (!m_device ||
            !IsNativeSurfaceValidFor(desc.surface, RHIBackendType::Vulkan) ||
            !IsSwapChainConfigValid(desc.config))
        {
            RVX_RHI_ERROR("VulkanSwapChain: Invalid GLFW-backed native surface");
            return;
        }

        // Create surface
        const VkResult surfaceResult = glfwCreateWindowSurface(
            device->GetInstance(), m_backendWindow, nullptr, &m_surface);
        if (surfaceResult != VK_SUCCESS || m_surface == VK_NULL_HANDLE)
        {
            RVX_RHI_ERROR("glfwCreateWindowSurface failed: {} ({})",
                          VkResultToString(surfaceResult),
                          static_cast<int32>(surfaceResult));
            return;
        }

        // Verify present support
        VkBool32 presentSupport = VK_FALSE;
        const VkResult presentSupportResult = vkGetPhysicalDeviceSurfaceSupportKHR(
            device->GetPhysicalDevice(),
            device->GetGraphicsQueueFamily(),
            m_surface,
            &presentSupport);

        if (presentSupportResult != VK_SUCCESS || !presentSupport)
        {
            RVX_RHI_ERROR("Graphics queue present support query failed: {} ({})",
                          VkResultToString(presentSupportResult),
                          static_cast<int32>(presentSupportResult));
            return;
        }

        if (Resize(desc.surface.width, desc.surface.height) != RHISwapChainResizeResult::Applied)
        {
            return;
        }
        m_device->SetPrimarySwapChain(this);

        RVX_RHI_INFO("Vulkan SwapChain created: {}x{}, {} buffers, format: {}", 
                     m_width, m_height, m_backBuffers.size(), static_cast<int>(m_format));
    }

    VulkanSwapChain::~VulkanSwapChain()
    {
        // The owning RenderContext resolves the surface generation first.
        CleanupSwapchain();

        // VkSurfaceKHR is an instance child, not a device child. It must be
        // released even when queue retirement reported VK_ERROR_DEVICE_LOST;
        // otherwise instance teardown observes a live surface.
        if (m_device && m_surface)
        {
            vkDestroySurfaceKHR(m_device->GetInstance(), m_surface, nullptr);
            m_surface = VK_NULL_HANDLE;
        }

        if (m_device && m_device->GetPrimarySwapChain() == this)
        {
            m_device->SetPrimarySwapChain(nullptr);
        }
    }

    RHISwapChainResizeResult VulkanSwapChain::CreateSwapchain(uint32 width, uint32 height)
    {
        VkPhysicalDevice physicalDevice = m_device->GetPhysicalDevice();
        const VkDevice device = m_device->GetDevice();
        const auto failure = [this](VkResult result, const char* message)
        {
            if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_INCOMPLETE)
            {
                return RHISwapChainResizeResult::Retry;
            }
            m_device->ReportRuntimeFailure(
                result, RHIDeviceFaultOperation::SurfaceResize, message);
            return RHISwapChainResizeResult::Failed;
        };

        VkSurfaceCapabilitiesKHR capabilities{};
        VkResult result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
            physicalDevice, m_surface, &capabilities);
        if (result != VK_SUCCESS)
        {
            return failure(result, "Vulkan surface capabilities query failed");
        }

        const auto extentResult = ClassifyExtent(capabilities, width, height);
        if (extentResult == RHISwapChainResizeResult::Failed)
        {
            RVX_RHI_ERROR("Vulkan swap chain extent {}x{} outside supported range {}x{} to {}x{}",
                          width, height, capabilities.minImageExtent.width,
                          capabilities.minImageExtent.height, capabilities.maxImageExtent.width,
                          capabilities.maxImageExtent.height);
        }
        if (extentResult != RHISwapChainResizeResult::Applied)
        {
            return extentResult;
        }
        const VkExtent2D extent{width, height};

        std::vector<VkSurfaceFormatKHR> formats;
        result = EnumerateSwapchainValues(formats, [&](uint32* count, VkSurfaceFormatKHR* values)
        {
            return vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice, m_surface, count, values);
        });
        if (result != VK_SUCCESS)
        {
            return failure(result, "Vulkan surface format query failed");
        }

        std::vector<VkPresentModeKHR> presentModes;
        result = EnumerateSwapchainValues(presentModes, [&](uint32* count, VkPresentModeKHR* values)
        {
            return vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice, m_surface, count, values);
        });
        if (result != VK_SUCCESS)
        {
            return failure(result, "Vulkan surface present mode query failed");
        }

        const VkSurfaceFormatKHR surfaceFormat = ChooseSurfaceFormat(formats);
        const RHIFormat format = FromVkFormat(surfaceFormat.format);
        if (format == RHIFormat::Unknown)
        {
            return failure(VK_ERROR_FORMAT_NOT_SUPPORTED, "Vulkan surface format is unsupported");
        }
        const VkPresentModeKHR presentMode = ChoosePresentMode(presentModes);

        uint32 imageCount = capabilities.minImageCount + 1;
        if (capabilities.maxImageCount > 0 && imageCount > capabilities.maxImageCount)
        {
            imageCount = capabilities.maxImageCount;
        }

        VkSwapchainCreateInfoKHR createInfo = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        createInfo.surface = m_surface;
        createInfo.minImageCount = imageCount;
        createInfo.imageFormat = surfaceFormat.format;
        createInfo.imageColorSpace = surfaceFormat.colorSpace;
        createInfo.imageExtent = extent;
        createInfo.imageArrayLayers = 1;
        createInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        createInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        createInfo.preTransform = capabilities.currentTransform;
        createInfo.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        createInfo.presentMode = presentMode;
        createInfo.clipped = VK_TRUE;

        // RenderContext has retired its frame resources. Wait for the native
        // present queue and acquire fences before destroying the old chain.
        // Vulkan retires a supplied oldSwapchain even when replacement fails.
        if (!CleanupSwapchain())
        {
            return RHISwapChainResizeResult::Failed;
        }

        PendingSwapchain candidate(device);
        result = vkCreateSwapchainKHR(device, &createInfo, nullptr, &candidate.handle);
        if (result != VK_SUCCESS)
        {
            candidate.handle = VK_NULL_HANDLE;
            return failure(result, "Vulkan swap-chain creation failed");
        }

        std::vector<VkImage> images;
        result = EnumerateSwapchainValues(images, [&](uint32* count, VkImage* values)
        {
            return vkGetSwapchainImagesKHR(device, candidate.handle, count, values);
        });
        if (result != VK_SUCCESS)
        {
            return failure(result, "Vulkan swap-chain image query failed");
        }

        candidate.buffers.reserve(images.size());
        candidate.views.reserve(images.size());
        candidate.renderFinished.resize(images.size(), VK_NULL_HANDLE);
        std::vector<VkFence> imagesInFlight(images.size(), VK_NULL_HANDLE);
        const VkSemaphoreCreateInfo semaphoreInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (size_t i = 0; i < images.size(); ++i)
        {
            RHITextureDesc textureDesc;
            textureDesc.width = extent.width;
            textureDesc.height = extent.height;
            textureDesc.depth = 1;
            textureDesc.mipLevels = 1;
            textureDesc.arraySize = 1;
            textureDesc.format = format;
            textureDesc.dimension = RHITextureDimension::Texture2D;
            textureDesc.usage = RHITextureUsage::RenderTarget;
            textureDesc.debugName = "SwapChain BackBuffer";
            auto texture = MakeRef<VulkanTexture>(m_device, images[i], textureDesc);

            RHITextureViewDesc viewDesc;
            viewDesc.format = format;
            viewDesc.type = RHITextureViewType::RenderTarget;
            auto view = MakeRef<VulkanTextureView>(m_device, texture.Get(), viewDesc, &result);
            if (result != VK_SUCCESS)
            {
                return failure(result, "Vulkan swap-chain image view creation failed");
            }

            VkSemaphore ready = VK_NULL_HANDLE;
            result = vkCreateSemaphore(device, &semaphoreInfo, nullptr, &ready);
            if (result != VK_SUCCESS)
            {
                return failure(result, "Vulkan swap-chain render semaphore creation failed");
            }
            candidate.renderFinished[i] = ready;
            candidate.buffers.push_back(std::move(texture));
            candidate.views.push_back(std::move(view));
        }

        if (m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            return RHISwapChainResizeResult::Failed;
        }
        m_swapchain = std::exchange(candidate.handle, VK_NULL_HANDLE);
        m_backBuffers.swap(candidate.buffers);
        m_backBufferViews.swap(candidate.views);
        m_renderFinishedSemaphores.swap(candidate.renderFinished);
        m_imagesInFlight.swap(imagesInFlight);
        m_width = extent.width;
        m_height = extent.height;
        m_format = format;
        m_needsSurfaceRebuild = false;

        return RHISwapChainResizeResult::Applied;
    }

    bool VulkanSwapChain::CleanupSwapchain()
    {
        if (!m_device || m_device->GetDevice() == VK_NULL_HANDLE)
        {
            return false;
        }

        std::lock_guard<std::mutex> lock(m_device->GetGraphicsQueueMutex());
        bool canRecreate =
            m_device->QueryRuntimeStatus() == RHIDeviceRuntimeStatus::Ready;
        if (canRecreate &&
            (m_swapchain != VK_NULL_HANDLE ||
             !m_renderFinishedSemaphores.empty()))
        {
            VkResult idleResult = m_device->GetQueueDispatch().queueWaitIdle(m_device->GetGraphicsQueue());
            if (idleResult == VK_SUCCESS)
                idleResult = m_device->WaitForAcquiresLocked();
            if (idleResult != VK_SUCCESS)
            {
                m_device->ReportRuntimeFailureLocked(
                    idleResult,
                    RHIDeviceFaultOperation::SurfaceResize,
                    "Vulkan present queue idle wait failed while retiring swap-chain generation");
                canRecreate = false;
            }
        }

        // The queue is idle, or a terminal fault has already drained the
        // device or confirmed loss. Only a healthy swap chain may be rebuilt.
        for (auto semaphore : m_renderFinishedSemaphores)
        {
            if (semaphore != VK_NULL_HANDLE)
            {
                vkDestroySemaphore(m_device->GetDevice(), semaphore, nullptr);
            }
        }
        m_renderFinishedSemaphores.clear();
        m_imagesInFlight.clear();

        m_backBufferViews.clear();
        m_backBuffers.clear();

        if (m_swapchain)
        {
            vkDestroySwapchainKHR(m_device->GetDevice(), m_swapchain, nullptr);
            m_swapchain = VK_NULL_HANDLE;
        }
        m_hasAcquiredImage = false;
        m_abortAcquireRetirementPending = false;
        m_currentImageIndex = 0;

        return canRecreate;
    }

    VkSurfaceFormatKHR VulkanSwapChain::ChooseSurfaceFormat(const std::vector<VkSurfaceFormatKHR>& formats)
    {
        // Convert requested format to Vulkan format
        const VkFormat requestedVkFormat = ToVkFormat(m_format);
        if (formats.size() == 1u && formats.front().format == VK_FORMAT_UNDEFINED)
        {
            return {requestedVkFormat, formats.front().colorSpace};
        }
        
        // First, try to find exact match for the requested format
        for (const auto& format : formats)
        {
            if (format.format == requestedVkFormat)
            {
                return format;
            }
        }

        // If exact match not found, prefer BGRA8 UNORM (most common for rendering)
        for (const auto& format : formats)
        {
            if (format.format == VK_FORMAT_B8G8R8A8_UNORM)
            {
                return format;
            }
        }

        // Fallback to BGRA8 SRGB
        for (const auto& format : formats)
        {
            if (format.format == VK_FORMAT_B8G8R8A8_SRGB && 
                format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
            {
                return format;
            }
        }

        return formats[0];
    }

    VkPresentModeKHR VulkanSwapChain::ChoosePresentMode(const std::vector<VkPresentModeKHR>& modes)
    {
        if (m_presentMode == RHIPresentMode::Fifo ||
            (m_presentMode == RHIPresentMode::Auto && m_vsync))
        {
            return VK_PRESENT_MODE_FIFO_KHR;  // Guaranteed available, vsync
        }

        const auto contains = [&modes](VkPresentModeKHR requested) {
            return std::find(modes.begin(), modes.end(), requested) != modes.end();
        };
        if (m_presentMode == RHIPresentMode::Mailbox &&
            contains(VK_PRESENT_MODE_MAILBOX_KHR))
        {
            return VK_PRESENT_MODE_MAILBOX_KHR;
        }
        if (m_presentMode == RHIPresentMode::Immediate &&
            contains(VK_PRESENT_MODE_IMMEDIATE_KHR))
        {
            return VK_PRESENT_MODE_IMMEDIATE_KHR;
        }

        // Auto without vsync, or an unsupported explicit mode, uses the
        // deterministic mailbox -> immediate -> FIFO fallback chain.
        if (contains(VK_PRESENT_MODE_MAILBOX_KHR))
        {
            return VK_PRESENT_MODE_MAILBOX_KHR;
        }
        if (contains(VK_PRESENT_MODE_IMMEDIATE_KHR))
        {
            return VK_PRESENT_MODE_IMMEDIATE_KHR;
        }

        return VK_PRESENT_MODE_FIFO_KHR;
    }

    RHISwapChainResizeResult VulkanSwapChain::ClassifyExtent(
        const VkSurfaceCapabilitiesKHR& capabilities, uint32 width, uint32 height) noexcept
    {
        if (width == 0 || height == 0)
        {
            return RHISwapChainResizeResult::Retry;
        }
        const auto actual = capabilities.currentExtent;
        if (actual.width != UINT32_MAX)
        {
            return actual.width == width && actual.height == height
                ? RHISwapChainResizeResult::Applied : RHISwapChainResizeResult::Retry;
        }

        const auto minimum = capabilities.minImageExtent;
        const auto maximum = capabilities.maxImageExtent;
        if (maximum.width == 0 || maximum.height == 0)
        {
            return RHISwapChainResizeResult::Retry;
        }
        // A clamped request is permanently outside the range for these
        // capabilities. Do not stall this generation by retrying forever.
        if (width < minimum.width || height < minimum.height ||
            width > maximum.width || height > maximum.height)
        {
            return RHISwapChainResizeResult::Failed;
        }
        return RHISwapChainResizeResult::Applied;
    }

    bool VulkanSwapChain::AcquireNextImage()
    {
        if (m_hasAcquiredImage)
        {
            return true;
        }
        if (m_needsSurfaceRebuild || !IsValid() ||
            m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            return false;
        }

        const VkResult result = m_device->AcquirePresentationImage(m_swapchain, m_currentImageIndex);

        if (result == VK_ERROR_OUT_OF_DATE_KHR)
        {
            m_needsSurfaceRebuild = true;
            return false;
        }
        else if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
        {
            RVX_RHI_ERROR("Failed to acquire swapchain image: {}", VkResultToString(result));
            m_device->ReportRuntimeFailure(
                result,
                RHIDeviceFaultOperation::SurfaceAcquire,
                "Vulkan swap-chain image acquisition failed");
            return false;
        }

        if (m_currentImageIndex < m_imagesInFlight.size())
        {
            VkFence& inFlightFence = m_imagesInFlight[m_currentImageIndex];
            VkFence currentFrameFence = m_device->GetCurrentFrameFence();
            if (inFlightFence != VK_NULL_HANDLE && inFlightFence != currentFrameFence)
            {
                const VkResult waitResult = vkWaitForFences(
                    m_device->GetDevice(), 1, &inFlightFence,
                    VK_TRUE, UINT64_MAX);
                if (waitResult != VK_SUCCESS)
                {
                    m_device->ReportRuntimeFailure(
                        waitResult,
                        RHIDeviceFaultOperation::FenceWait,
                        "Vulkan swap-chain image fence wait failed");
                    return false;
                }
            }
            inFlightFence = currentFrameFence;
        }

        m_hasAcquiredImage = true;
        return true;
    }

    RHIPresentResult VulkanSwapChain::ClassifyPresentResult(VkResult result) noexcept
    {
        switch (result)
        {
        case VK_SUCCESS:
            return RHIPresentResult::Presented;
        case VK_SUBOPTIMAL_KHR:
            return RHIPresentResult::PresentedSuboptimal;
        case VK_ERROR_OUT_OF_DATE_KHR:
            return RHIPresentResult::OutOfDate;
        default:
            return RHIPresentResult::Failed;
        }
    }

    RHIPresentResult VulkanSwapChain::Present()
    {
        if (!m_hasAcquiredImage)
        {
            return m_needsSurfaceRebuild
                ? RHIPresentResult::OutOfDate
                : RHIPresentResult::NotPresented;
        }

        VkPresentInfoKHR presentInfo = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        presentInfo.waitSemaphoreCount = 1;
        VkSemaphore waitSemaphore = GetCurrentRenderFinishedSemaphore();
        presentInfo.pWaitSemaphores = &waitSemaphore;
        presentInfo.swapchainCount = 1;
        presentInfo.pSwapchains = &m_swapchain;
        presentInfo.pImageIndices = &m_currentImageIndex;

        VkResult result = VK_SUCCESS;
        {
            std::lock_guard<std::mutex> lock(m_device->GetGraphicsQueueMutex());
            if (m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
                return RHIPresentResult::Failed;
            result = vkQueuePresentKHR(m_device->GetGraphicsQueue(), &presentInfo);
            if (ClassifyPresentResult(result) == RHIPresentResult::Failed)
            {
                m_device->ReportRuntimeFailureLocked(
                    result, RHIDeviceFaultOperation::Present, "Vulkan queue present failed");
            }
        }

        m_hasAcquiredImage = false;
        m_abortAcquireRetirementPending = false;

        // The runtime retires the old surface's frame references before resize.
        const RHIPresentResult presentResult = ClassifyPresentResult(result);
        m_needsSurfaceRebuild = presentResult == RHIPresentResult::OutOfDate ||
                                presentResult == RHIPresentResult::PresentedSuboptimal;
        return presentResult;
    }

    bool VulkanSwapChain::RecordAbortPresentationImageRetirement(
        RHICommandContext& context) noexcept
    {
        if (!m_hasAcquiredImage ||
            context.GetQueueType() != RHICommandQueueType::Graphics ||
            m_currentImageIndex >= m_backBuffers.size() ||
            !m_backBuffers[m_currentImageIndex])
        {
            return false;
        }

        // An abandoned frame does not preserve presentation contents. Vulkan
        // permits UNDEFINED as the old layout for that discard transition,
        // including after an image has previously been presented. The submit
        // still waits for image acquisition before executing this barrier.
        try
        {
            // A graph may fail even before reaching its first segment cut.
            // Start a discard-only recording before touching the acquired image.
            auto* graphics = dynamic_cast<VulkanCommandContext*>(&context);
            if (!graphics || !graphics->TryBeginAcquireRetirement())
                return false;
            context.TextureBarrier(m_backBuffers[m_currentImageIndex].Get(),
                                   RHIResourceState::Undefined,
                                   RHIResourceState::Present);
        }
        catch (...)
        {
            return false;
        }
        m_abortAcquireRetirementPending = true;
        return true;
    }

    uint32 VulkanSwapChain::GetCurrentBackBufferIndex() const
    {
        return m_hasAcquiredImage ? m_currentImageIndex : GetBufferCount();
    }

    VkSemaphore VulkanSwapChain::GetCurrentRenderFinishedSemaphore() const
    {
        if (!m_hasAcquiredImage || m_currentImageIndex >= m_renderFinishedSemaphores.size())
        {
            return VK_NULL_HANDLE;
        }
        return m_renderFinishedSemaphores[m_currentImageIndex];
    }

    RHISwapChainResizeResult VulkanSwapChain::Resize(uint32 width, uint32 height)
    {
        if (!m_device || m_surface == VK_NULL_HANDLE ||
            m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            return RHISwapChainResizeResult::Failed;
        }

        m_needsSurfaceRebuild = true;
        if (width == 0 || height == 0 || m_hasAcquiredImage)
        {
            // Keep ownership of any acquired image until its frame retires.
            return RHISwapChainResizeResult::Retry;
        }

        try
        {
            return CreateSwapchain(width, height);
        }
        catch (const std::bad_alloc&)
        {
            m_device->ReportRuntimeFailure(
                VK_ERROR_OUT_OF_HOST_MEMORY, RHIDeviceFaultOperation::SurfaceResize,
                "Vulkan swap-chain rebuild allocation failed");
            return RHISwapChainResizeResult::Failed;
        }
    }

    RHITexture* VulkanSwapChain::GetCurrentBackBuffer()
    {
        if (!AcquireNextImage() || m_currentImageIndex >= m_backBuffers.size())
        {
            return nullptr;
        }
        return m_backBuffers[m_currentImageIndex].Get();
    }

    RHITextureView* VulkanSwapChain::GetCurrentBackBufferView()
    {
        if (!AcquireNextImage() || m_currentImageIndex >= m_backBufferViews.size())
        {
            return nullptr;
        }
        return m_backBufferViews[m_currentImageIndex].Get();
    }

    // Factory
    RHISwapChainRef CreateVulkanSwapChain(VulkanDevice* device, const RHISwapChainDesc& desc)
    {
        Ref<VulkanSwapChain> swapChain(new VulkanSwapChain(device, desc));
        if (!swapChain->IsValid())
        {
            return nullptr;
        }
        return swapChain;
    }

} // namespace RVX
