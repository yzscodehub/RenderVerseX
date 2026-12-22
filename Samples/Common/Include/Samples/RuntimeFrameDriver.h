#pragma once

/**
 * @file RuntimeFrameDriver.h
 * @brief Bounded value-only frame progress helper for runtime samples.
 */

#include "Core/Types.h"
#include "Render/RenderDiagnostics.h"

#include <chrono>
#include <optional>

namespace RVX
{
    class Engine;
    class IFramePublicationGate;
    class RenderSubsystem;
    struct EngineRenderRuntimeDiagnostics;
    struct RuntimeFrameDriverTestAccess;
    namespace HAL
    {
        struct NativeSurfaceDesc;
    }

    enum class RuntimeFrameWaitCode : uint8
    {
        Reached = 0,
        EngineStopped = 1,
        RuntimeFailed = 2,
        TickBudgetExceeded = 3,
        TimedOut = 4,
        CaptureFailed = 5,
        TargetPresentationSkipped = 6,
        TargetPresentationSuperseded = 7,
        SurfaceSuspended = 8
    };

    struct RuntimeFrameWaitRequest
    {
        uint64 minimumPublishedSequence = 0;
        uint64 minimumSubmittedSequence = 0;
        uint64 minimumPresentedSequence = 0;
        uint64 captureRequestId = 0;
        uint32 maxTicks = 120;
        float32 deltaTime = 1.0f / 60.0f;
        std::chrono::milliseconds timeout{5000};
        bool advanceEngine = true;
        /**
         * @brief Never tick Engine; wake Render only for completion work.
         *
         * Used after the final qualification frame so the global retirement
         * ledger can converge without replacement frames.
         */
        bool pumpRenderProgressOnly = false;
        /** Bind presentation and capture to minimumPresentedSequence. */
        bool requireExactPresentation = false;
        /** A loader may wait for a native surface before the fixed sequence
         * starts. The existing deadline still bounds this wait. */
        bool allowSurfaceWaitDuringLoading = false;
        /** Before the first acceptance only, minimumPublishedSequence is
         * a lower bound. Lock all three barriers to the first new frame. */
        bool bindNextLoadingFrame = false;

        [[nodiscard]] bool CanAwaitLoadingSurface() const noexcept
        {
            return allowSurfaceWaitDuringLoading && requireExactPresentation &&
                   advanceEngine && !pumpRenderProgressOnly && captureRequestId == 0;
        }
    };

    struct RuntimeFrameWaitResult
    {
        RuntimeFrameWaitCode code =
            RuntimeFrameWaitCode::TickBudgetExceeded;
        uint32 ticks = 0;
        RenderDiagnosticsSnapshot diagnostics{};
        uint64 boundLoadingFrameSequence = 0;

        [[nodiscard]] bool Reached() const noexcept
        {
            return code == RuntimeFrameWaitCode::Reached;
        }
    };

    /** @brief Advances Engine and observes only immutable Render diagnostics. */
    class RuntimeFrameDriver final : public NonMovable
    {
    public:
        RuntimeFrameDriver(Engine& engine, RenderSubsystem& render) noexcept;

        [[nodiscard]] RenderDiagnosticsSnapshot TickOnce(float32 deltaTime);
        [[nodiscard]] RenderDiagnosticsSnapshot TickOnce(float32 deltaTime, IFramePublicationGate* gate);
        /** @brief Restart the deterministic sample effect clock at zero. */
        void ResetFixedTime() noexcept;
        /** @brief Current deterministic sample effect time in seconds. */
        [[nodiscard]] float64 GetFixedElapsedTimeSeconds() const noexcept
        {
            return m_fixedElapsedTimeSeconds;
        }
        /** @brief Wake Render and wait briefly for an owner diagnostics update. */
        [[nodiscard]] RenderDiagnosticsSnapshot PumpRenderProgressOnce();
        [[nodiscard]] RuntimeFrameWaitResult WaitFor(
            const RuntimeFrameWaitRequest& request);

    private:
        enum class TickAction : uint8
        {
            Observe = 0,
            Full,
            ProgressPoll
        };

        [[nodiscard]] static uint64 BindLoadingFrame(
            RuntimeFrameWaitRequest& request,
            const RenderDiagnosticsSnapshot& diagnostics,
            const EngineRenderRuntimeDiagnostics& producer) noexcept;
        [[nodiscard]] static TickAction SelectTickAction(
            const RuntimeFrameWaitRequest& request,
            const RenderDiagnosticsSnapshot& diagnostics,
            const EngineRenderRuntimeDiagnostics&
                engineDiagnostics) noexcept;
        [[nodiscard]] static bool HasReached(
            const RuntimeFrameWaitRequest& request,
            const RenderDiagnosticsSnapshot& diagnostics) noexcept;
        [[nodiscard]] static std::optional<RuntimeFrameWaitCode>
        ResolveWaitOutcome(
            const RuntimeFrameWaitRequest& request,
            const RenderDiagnosticsSnapshot& diagnostics) noexcept;
        [[nodiscard]] static bool IsPublicationBlockedBySuspendedSurface(
            const RuntimeFrameWaitRequest& request,
            const RenderDiagnosticsSnapshot& diagnostics,
            const EngineRenderRuntimeDiagnostics& engineDiagnostics,
            const HAL::NativeSurfaceDesc& observedSurface) noexcept;

        friend struct RuntimeFrameDriverTestAccess;

        Engine& m_engine;
        RenderSubsystem& m_render;
        float64 m_fixedElapsedTimeSeconds = 0.0;
    };
} // namespace RVX
