#pragma once

/**
 * @file RenderContext.h
 * @brief Render context - manages RHI device, swap chain, and frame synchronization
 */

#include "RHI/RHI.h"
#include "Render/Context/FrameSynchronizer.h"
#include "Render/Context/RenderFrameTiming.h"
#include "Render/Graph/RenderGraphExecution.h"
#include <array>
#include <memory>

namespace RVX
{
    struct RenderContextInternalAccess;
    class RenderFrameTimingOwner;

    /**
     * @brief Render context configuration
     */
    struct RenderContextConfig
    {
        RHIBackendType backendType = RHIBackendType::None;
        bool enableValidation = true;
        bool enableGPUValidation = false;
        bool allowSoftwareAdapter = false;
        RHISwapChainConfig swapChain{};
        uint32_t frameBuffering = 2;  // Number of frames in flight
        const char* appName = "RenderVerseX";
    };

    /**
     * @brief Render context - encapsulates RHI device, swap chain, and frame synchronization
     *
     * RenderContext is the central rendering resource manager. It owns the RHI device,
     * manages swap chain lifecycle, and handles multi-frame synchronization.
     *
     * Responsibilities:
     * - RHI device creation and lifecycle
     * - Swap chain management (creation, resize, present)
     * - Frame synchronization (fences, frame indexing)
     * - Command context management per frame
     *
     * Usage:
     * @code
     * RenderContextConfig config;
     * config.backendType = RHIBackendType::Vulkan;
     * config.enableValidation = true;
     *
     * RenderContext ctx;
     * HAL::NativeSurfaceDesc surface;
     * ctx.Initialize(config, surface);
     * ctx.CreateSwapChain(surface);
     *
     * // Main loop
     * while (running)
     * {
     *     if (!ctx.BeginFrame()) { break; }
     *     auto* cmdCtx = ctx.GetGraphicsContext();
     *     // ... record commands ...
     *     ctx.EndFrame();
     *     ctx.Present();
     * }
     *
     * ctx.Shutdown();
     * @endcode
     */
    class RenderContext
    {
    public:
        RenderContext();
        ~RenderContext();

        // Non-copyable
        RenderContext(const RenderContext&) = delete;
        RenderContext& operator=(const RenderContext&) = delete;

        // =====================================================================
        // Lifecycle
        // =====================================================================

        /**
         * @brief Initialize the render context
         * @param config Configuration options
         * @return true if initialization succeeded
         */
        bool Initialize(const RenderContextConfig& config,
                        const HAL::NativeSurfaceDesc& initialSurface = {});

        /**
         * @brief Shutdown and release all resources
         */
        void Shutdown(bool waitForIdle = true);

        /**
         * @brief Check if the context is initialized
         */
        bool IsInitialized() const { return m_initialized; }

        // =====================================================================
        // Swap Chain Management
        // =====================================================================

        /**
         * @brief Create a swap chain for a window
         * @param windowHandle Native window handle (HWND on Windows)
         * @param width Initial width
         * @param height Initial height
         * @return true if creation succeeded
         */
        bool CreateSwapChain(const HAL::NativeSurfaceDesc& surface);

        /** @brief Commit scale metadata for an unchanged, usable native surface. */
        [[nodiscard]] bool UpdateSurfaceMetadata(const HAL::NativeSurfaceDesc& surface);

        /** @brief Apply a new extent, with the matching scale when it changed too. */
        bool ResizeSwapChain(const HAL::NativeSurfaceDesc& surface);

        /**
         * @brief Resize the swap chain
         * @param width New width
         * @param height New height
         */
        bool ResizeSwapChain(uint32_t width, uint32_t height);

        [[nodiscard]] HAL::NativeSurfaceUpdateKind ClassifyNativeSurfaceUpdate(
            const HAL::NativeSurfaceDesc& surface) const noexcept;

        /** Owner-side variants preserve the distinction between deferred and failed. */
        [[nodiscard]] RHISwapChainResizeResult TryResizeSwapChain(const HAL::NativeSurfaceDesc& surface);
        [[nodiscard]] RHISwapChainResizeResult TryResizeSwapChain(uint32 width, uint32 height);

        /**
         * @brief Check if swap chain exists
         */
        bool HasSwapChain() const { return m_swapChain != nullptr; }

        // =====================================================================
        // Frame Management
        // =====================================================================

        /**
         * @brief Begin a new frame
         * @return true when the frame slot is safe and recording began
         *
         * Waits for the frame's previous work to complete (if using multi-buffering),
         * acquires the next swap chain image, and prepares the command context.
         */
        bool BeginFrame();

        /**
         * @brief End the current frame
         * @return Submitted Graphics completion point, or the zero point on failure
         *
         * Submits recorded commands to the GPU.
         */
        GPUCompletionPoint EndFrame();

        /**
         * @brief Adopt a recorded queue DAG between the frame Graphics prelude
         * and a final Graphics gateway used by capture and presentation.
         */
        bool AdoptQueueSubmission(
            RHIQueueSubmissionPlan plan,
            std::vector<RHICommandContextRef> ownedContexts);

        /** @brief Atomically adopt graph commands and their completion-owned resources. */
        bool AdoptRenderGraphExecution(RenderGraphExecution&& execution);

        /** @brief End recording without submitting or enabling presentation. */
        [[nodiscard]] bool AbortFrame();

        /**
         * @brief Return whether the swap chain still owns an acquired image.
         *
         * A caller must either present or explicitly retire that image before
         * beginning another frame. This lets the runtime distinguish a
         * recoverable offscreen submission failure from a presentation
         * ownership violation that requires fail-closed teardown.
         */
        [[nodiscard]] bool HasAcquiredPresentationImage() const noexcept;

        /**
         * @brief Return the native acceptance of the submitted frame.
         */
        RHIPresentResult Present();

        /** @brief Tag the native presentation with the submitted packet sequence. */
        RHIPresentResult PresentForFrame(uint64 frameSequence);

        /** @brief Whether the native surface needs a new set of back buffers. */
        [[nodiscard]] bool NeedsSwapChainRecreation() const noexcept;

        /**
         * @brief Wait for all GPU work and verify device health.
         *
         * Useful for shutdown or resource recreation.
         */
        bool WaitIdle();

        /** @brief Wait and release all completion-owned frame graph state for shutdown. */
        [[nodiscard]] bool DrainForShutdown();

        /**
         * @brief Bind a source frame sequence to the same submitted Graphics
         * completion point that owns its whole-frame timestamp sample.
         *
         * Timing availability never changes frame-submission success. Callers
         * may retry an exact bind; a mismatched point or sequence is rejected
         * without changing the pending sample.
         */
        bool BindSubmittedFrameTiming(GPUCompletionPoint submittedPoint,
                                      uint64 sourceFrameSequence) noexcept;

        /** @brief Non-blockingly collect already-completed Graphics timing samples. */
        void PollFrameTiming() noexcept;

        /**
         * @brief Consume every source-bound timing sample retired by prior polls.
         *
         * This is the only API for consumers that require a per-frame stream.
         * It returns false with an empty batch when no complete, source-bound
         * sample is available, rather than substituting the latest snapshot.
         */
        bool ConsumeGpuFrameTimingSamples(
            RenderGpuFrameTimingSampleBatch& outSamples) noexcept;

        /** @brief Wait only for Graphics work referencing the current surface generation. */
        bool WaitForSurfaceGeneration();

        // =====================================================================
        // Accessors
        // =====================================================================

        /// Get the RHI device
        IRHIDevice* GetDevice() const { return m_device.get(); }

        /// Get the swap chain
        RHISwapChain* GetSwapChain() const { return m_swapChain.Get(); }

        /// Get the complete snapshot backing the current swap chain.
        const HAL::NativeSurfaceDesc& GetSurface() const { return m_surface; }

        /// Get the current frame's graphics command context
        RHICommandContext* GetGraphicsContext() const;

        /// Get the current frame's compute command context (for async compute)
        RHICommandContext* GetComputeContext() const;

        /// Check if async compute is supported
        bool SupportsAsyncCompute() const { return m_supportsAsyncCompute; }

        /// Get the current frame index (0 to frameBuffering-1)
        uint32_t GetFrameIndex() const { return m_frameIndex; }

        /// Get the frame synchronizer
        FrameSynchronizer* GetFrameSynchronizer() { return &m_frameSynchronizer; }

        /// Get the current back buffer texture
        RHITexture* GetCurrentBackBuffer() const;

        /// Get the current back buffer view
        RHITextureView* GetCurrentBackBufferView() const;

        /// Get the configuration
        const RenderContextConfig& GetConfig() const { return m_config; }

        /** @brief Latest completion-owned Graphics whole-frame timing snapshot. */
        const RenderGpuFrameTimingDiagnostics& GetGpuFrameTimingDiagnostics() const noexcept;

        /**
         * @brief Native validation counters captured after RHI child teardown
         * and immediately before the device object is released.
         */
        const RHINativeValidationDiagnostics&
            GetShutdownNativeValidationDiagnostics() const noexcept
        {
            return m_shutdownNativeValidation;
        }

    private:
        friend struct RenderContextInternalAccess;
        friend struct RenderGraphExecutionTestAccess;

        void CreateCommandContexts();
        void DestroyCommandContexts();
        void PollCompletedFrameGraphExecutions() noexcept;
        [[nodiscard]] bool RetireCompletedFrameGraphExecutions();

        RenderContextConfig m_config;
        bool m_initialized = false;
        bool m_frameActive = false;
        bool m_frameReadyToPresent = false;

        // RHI resources
        std::unique_ptr<IRHIDevice> m_device;
        RHISwapChainRef m_swapChain;

        // Per-frame command contexts
        std::array<RHICommandContextRef, RVX_MAX_FRAME_COUNT> m_graphicsContexts;
        std::array<RHICommandContextRef, RVX_MAX_FRAME_COUNT> m_computeContexts;
        std::array<std::vector<RHICommandContextRef>, RVX_MAX_FRAME_COUNT>
            m_inFlightQueueContexts;
        RHIQueueSubmissionPlan m_pendingQueuePlan;
        std::vector<RHICommandContextRef> m_pendingQueueContexts;
        RHICommandContextRef m_pendingGraphicsGateway;
        bool m_queueSubmissionPending = false;
        bool m_graphicsContextRecording = false;
        std::unique_ptr<RenderGraphExecution> m_pendingGraphExecution;
        std::array<std::unique_ptr<RenderGraphExecution>, RVX_MAX_FRAME_COUNT>
            m_inFlightGraphExecutions;
        std::unique_ptr<RenderFrameTimingOwner> m_frameTiming;

        // Frame synchronization
        FrameSynchronizer m_frameSynchronizer;
        uint32_t m_frameIndex = 0;
        uint64_t m_frameNumber = 0;
        bool m_supportsAsyncCompute = false;
        HAL::NativeSurfaceDesc m_surface;
        HAL::NativeSurfaceDesc m_deferredResize{};
        RHINativeValidationDiagnostics m_shutdownNativeValidation{};
    };

} // namespace RVX
