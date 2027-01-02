#pragma once

#include "VulkanCommon.h"
#include "RHI/RHISwapChain.h"

struct GLFWwindow;

namespace RVX
{
    class VulkanDevice;
    class VulkanTexture;
    class VulkanTextureView;

    // =============================================================================
    // Vulkan SwapChain
    // =============================================================================
    class VulkanSwapChain : public RHISwapChain
    {
    public:
        VulkanSwapChain(VulkanDevice* device, const RHISwapChainDesc& desc);
        ~VulkanSwapChain() override;

        RHIPresentResult Present() override;
        [[nodiscard]] bool NeedsSurfaceRebuild() const noexcept override
        {
            return m_needsSurfaceRebuild;
        }
        [[nodiscard]] bool HasAcquiredPresentationImage() const noexcept override
        {
            return m_hasAcquiredImage;
        }
        bool RecordAbortPresentationImageRetirement(
            RHICommandContext& context) noexcept override;
        [[nodiscard]] RHISwapChainResizeResult Resize(uint32 width, uint32 height) override;

        uint32 GetWidth() const override { return m_width; }
        uint32 GetHeight() const override { return m_height; }
        RHIFormat GetFormat() const override { return m_format; }
        uint32 GetBufferCount() const override { return static_cast<uint32>(m_backBuffers.size()); }
        uint32 GetCurrentBackBufferIndex() const override;

        RHITexture* GetCurrentBackBuffer() override;
        RHITextureView* GetCurrentBackBufferView() override;

        VkSwapchainKHR GetSwapchain() const { return m_swapchain; }
        bool IsValid() const
        {
            return m_surface != VK_NULL_HANDLE &&
                   m_swapchain != VK_NULL_HANDLE &&
                   !m_backBuffers.empty() &&
                   m_backBufferViews.size() == m_backBuffers.size() &&
                   m_renderFinishedSemaphores.size() == m_backBuffers.size() &&
                   m_imagesInFlight.size() == m_backBuffers.size();
        }
        bool AcquireNextImage();
        bool HasAcquiredImage() const { return m_hasAcquiredImage; }
        bool IsAbortAcquireRetirementPending() const
        {
            return m_abortAcquireRetirementPending;
        }
        VkSemaphore GetCurrentRenderFinishedSemaphore() const;
        static RHIPresentResult ClassifyPresentResult(VkResult result) noexcept;
        static RHISwapChainResizeResult ClassifyExtent(const VkSurfaceCapabilitiesKHR& capabilities,
                                                       uint32 width, uint32 height) noexcept;

    private:
        RHISwapChainResizeResult CreateSwapchain(uint32 width, uint32 height);
        bool CleanupSwapchain();

        VkSurfaceFormatKHR ChooseSurfaceFormat(const std::vector<VkSurfaceFormatKHR>& formats);
        VkPresentModeKHR ChoosePresentMode(const std::vector<VkPresentModeKHR>& modes);
        VulkanDevice* m_device;
        VkSurfaceKHR m_surface = VK_NULL_HANDLE;
        VkSwapchainKHR m_swapchain = VK_NULL_HANDLE;

        uint32 m_width = 0;
        uint32 m_height = 0;
        RHIFormat m_format = RHIFormat::BGRA8_UNORM;
        RHIPresentMode m_presentMode = RHIPresentMode::Auto;
        bool m_vsync = false;
        bool m_needsSurfaceRebuild = false;

        std::vector<RHITextureRef> m_backBuffers;
        std::vector<RHITextureViewRef> m_backBufferViews;
        std::vector<VkSemaphore> m_renderFinishedSemaphores;
        std::vector<VkFence> m_imagesInFlight;
        uint32 m_currentImageIndex = 0;

        bool m_hasAcquiredImage = false;
        bool m_abortAcquireRetirementPending = false;

        GLFWwindow* m_backendWindow = nullptr;
    };

    // Factory
    RHISwapChainRef CreateVulkanSwapChain(VulkanDevice* device, const RHISwapChainDesc& desc);

} // namespace RVX
