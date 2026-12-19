/**
 * @file RuntimeFrameDriver.cpp
 * @brief RuntimeFrameDriver implementation.
 */

#include "Samples/RuntimeFrameDriver.h"

#include "Engine/Engine.h"
#include "Render/RenderSubsystem.h"
#include "Runtime/Window/WindowSubsystem.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <thread>

namespace RVX
{
    namespace
    {
        constexpr std::chrono::milliseconds RVX_RENDER_PROGRESS_WINDOW{1};
    }

    RuntimeFrameDriver::RuntimeFrameDriver(
        Engine& engine,
        RenderSubsystem& render) noexcept
        : m_engine(engine), m_render(render)
    {
    }

    RenderDiagnosticsSnapshot RuntimeFrameDriver::TickOnce(
        float32 deltaTime)
    {
        return TickOnce(deltaTime, nullptr);
    }

    RenderDiagnosticsSnapshot RuntimeFrameDriver::TickOnce(
        float32 deltaTime, IFramePublicationGate* gate)
    {
        if (!std::isfinite(deltaTime) || deltaTime < 0.0f)
        {
            return m_render.GetDiagnosticsSnapshot();
        }

        const float64 nextFixedElapsedTimeSeconds =
            m_fixedElapsedTimeSeconds + static_cast<float64>(deltaTime);
        if (!std::isfinite(nextFixedElapsedTimeSeconds) ||
            nextFixedElapsedTimeSeconds > static_cast<float64>(
                std::numeric_limits<float32>::max()))
        {
            return m_render.GetDiagnosticsSnapshot();
        }

        if (gate)
            m_engine.TickFixed(deltaTime, nextFixedElapsedTimeSeconds, *gate);
        else
            m_engine.TickFixed(deltaTime, nextFixedElapsedTimeSeconds);
        m_fixedElapsedTimeSeconds = nextFixedElapsedTimeSeconds;
        std::this_thread::yield();
        return m_render.GetDiagnosticsSnapshot();
    }

    void RuntimeFrameDriver::ResetFixedTime() noexcept
    {
        m_fixedElapsedTimeSeconds = 0.0;
    }

    RenderDiagnosticsSnapshot RuntimeFrameDriver::PumpRenderProgressOnce()
    {
        auto diagnostics = m_render.GetDiagnosticsSnapshot();
        const uint64 pumpIteration = diagnostics.pumpIterationCount;
        const RenderLifecycleState lifecycle = diagnostics.lifecycle;
        static_cast<void>(m_render.RequestCompletionPoll());
        const auto deadline = std::chrono::steady_clock::now() +
                              RVX_RENDER_PROGRESS_WINDOW;
        do
        {
            const auto publication = m_render.WaitForDiagnosticsChange(
                diagnostics.publicationSequence, deadline);
            if (publication == nullptr)
            {
                break;
            }
            diagnostics = *publication;
            // An idle counter publication can arrive before the requested
            // completion poll. Keep waiting for an owner iteration.
            if (diagnostics.pumpIterationCount != pumpIteration ||
                diagnostics.lifecycle != lifecycle)
            {
                break;
            }
        } while (std::chrono::steady_clock::now() < deadline);
        return diagnostics;
    }

    RuntimeFrameWaitResult RuntimeFrameDriver::WaitFor(
        const RuntimeFrameWaitRequest& request)
    {
        RuntimeFrameWaitResult result;
        result.diagnostics = m_render.GetDiagnosticsSnapshot();
        if (const auto outcome =
                ResolveWaitOutcome(request, result.diagnostics))
        {
            result.code = *outcome;
            return result;
        }

        const auto deadline =
            std::chrono::steady_clock::now() + request.timeout;
        const WindowSubsystem* const window = request.requireExactPresentation
            ? m_engine.GetSubsystem<WindowSubsystem>()
            : nullptr;
        while (result.ticks < request.maxTicks)
        {
            if (m_engine.ShouldShutdown())
            {
                result.code = RuntimeFrameWaitCode::EngineStopped;
                return result;
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                result.code = RuntimeFrameWaitCode::TimedOut;
                return result;
            }

            const EngineRenderRuntimeDiagnostics engineDiagnostics =
                m_engine.GetRenderRuntimeDiagnostics();
            if (window != nullptr &&
                result.diagnostics.lastPublishedFrameSequence <
                    request.minimumPublishedSequence &&
                IsPublicationBlockedBySuspendedSurface(
                    request, result.diagnostics, engineDiagnostics,
                    window->CaptureRenderSurface()))
            {
                if (request.CanAwaitLoadingSurface() && window->GetWindow() != nullptr)
                {
                    // Poll native messages without advancing simulation, the
                    // target sequence, or the fixed effect clock. A restored
                    // drawable still has to publish and present the exact target.
                    auto* native = window->GetWindow();
                    native->PollEvents();
                    if (native->ShouldClose())
                    {
                        result.code = RuntimeFrameWaitCode::EngineStopped;
                        return result;
                    }
                    const auto retry = std::min(
                        deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(16));
                    const auto publication = m_render.WaitForDiagnosticsChange(
                        result.diagnostics.publicationSequence, retry);
                    if (publication)
                    {
                        result.diagnostics = *publication;
                        if (const auto outcome = ResolveWaitOutcome(request, result.diagnostics))
                        {
                            result.code = *outcome;
                            return result;
                        }
                    }
                    continue;
                }
                result.code = RuntimeFrameWaitCode::SurfaceSuspended;
                return result;
            }
            switch (SelectTickAction(
                request, result.diagnostics, engineDiagnostics))
            {
                case TickAction::Full:
                    result.diagnostics = TickOnce(request.deltaTime);
                    break;
                case TickAction::Observe:
                    break;
                case TickAction::ProgressPoll:
                    static_cast<void>(m_render.RequestCompletionPoll());
                    break;
            }
            ++result.ticks;
            if (const auto outcome =
                    ResolveWaitOutcome(request, result.diagnostics))
            {
                result.code = *outcome;
                return result;
            }

            // Spend one bounded scheduling window per tick. A publication
            // can resolve this wait immediately, while idle diagnostics do
            // not consume another tick or trigger another completion poll.
            const auto progressDeadline = std::min(
                deadline, std::chrono::steady_clock::now() + RVX_RENDER_PROGRESS_WINDOW);
            do
            {
                const auto publication = m_render.WaitForDiagnosticsChange(
                    result.diagnostics.publicationSequence, progressDeadline);
                if (publication == nullptr)
                {
                    break;
                }
                result.diagnostics = *publication;
                if (const auto outcome = ResolveWaitOutcome(request, result.diagnostics))
                {
                    result.code = *outcome;
                    return result;
                }
            } while (std::chrono::steady_clock::now() < progressDeadline);
        }

        result.code = RuntimeFrameWaitCode::TickBudgetExceeded;
        return result;
    }

    RuntimeFrameDriver::TickAction RuntimeFrameDriver::SelectTickAction(
        const RuntimeFrameWaitRequest& request,
        const RenderDiagnosticsSnapshot& diagnostics,
        const EngineRenderRuntimeDiagnostics& engineDiagnostics) noexcept
    {
        if (HasReached(request, diagnostics))
        {
            return TickAction::Observe;
        }
        if (request.pumpRenderProgressOnly)
        {
            return TickAction::ProgressPoll;
        }
        if (!request.advanceEngine)
        {
            return TickAction::Observe;
        }
        const bool publicationStillRequired =
            request.minimumPublishedSequence != 0 &&
            diagnostics.lastPublishedFrameSequence <
                request.minimumPublishedSequence &&
            (!engineDiagnostics.available ||
             engineDiagnostics.requiredSceneFrameSequence <
                 request.minimumPublishedSequence);
        if (publicationStillRequired)
        {
            return TickAction::Full;
        }
        return TickAction::ProgressPoll;
    }

    bool RuntimeFrameDriver::HasReached(
        const RuntimeFrameWaitRequest& request,
        const RenderDiagnosticsSnapshot& diagnostics) noexcept
    {
        const bool published =
            request.minimumPublishedSequence == 0 ||
            diagnostics.lastPublishedFrameSequence >=
                request.minimumPublishedSequence;
        const bool submitted =
            request.minimumSubmittedSequence == 0 ||
            diagnostics.lastSubmittedFrameSequence >=
                request.minimumSubmittedSequence;
        const uint64 target = request.minimumPresentedSequence;
        const bool exactPresentation =
            request.requireExactPresentation && target != 0;
        const bool presented =
            target == 0 ||
            (exactPresentation
                 ? diagnostics.lastPresentedFrameSequence == target &&
                       diagnostics.lastUnpresentedFrameSequence != target
                 : diagnostics.lastPresentedFrameSequence >= target);
        const bool captured =
            request.captureRequestId == 0 ||
            (diagnostics.lastCapture.requestId == request.captureRequestId &&
             diagnostics.lastCapture.IsComplete() &&
             (!exactPresentation ||
              diagnostics.lastCapture.frameSequence == target));
        return published && submitted && presented && captured;
    }

    std::optional<RuntimeFrameWaitCode> RuntimeFrameDriver::ResolveWaitOutcome(
        const RuntimeFrameWaitRequest& request,
        const RenderDiagnosticsSnapshot& diagnostics) noexcept
    {
        if (HasReached(request, diagnostics))
        {
            return RuntimeFrameWaitCode::Reached;
        }
        const uint64 target = request.minimumPresentedSequence;
        const bool exactPresentation =
            request.requireExactPresentation && target != 0;
        if (request.captureRequestId != 0 &&
            diagnostics.lastCapture.requestId == request.captureRequestId &&
            diagnostics.lastCapture.code != RenderFrameCaptureResultCode::None &&
            (!diagnostics.lastCapture.IsComplete() ||
             (exactPresentation &&
              diagnostics.lastCapture.frameSequence != target)))
        {
            return RuntimeFrameWaitCode::CaptureFailed;
        }
        if (diagnostics.lifecycle == RenderLifecycleState::Failed ||
            (diagnostics.lastFailure.available &&
             diagnostics.lastFailure.runtime.resultClass >=
                 RenderResultClass::FrameFatal))
        {
            return RuntimeFrameWaitCode::RuntimeFailed;
        }
        if (exactPresentation &&
            diagnostics.lastUnpresentedFrameSequence == target)
        {
            return RuntimeFrameWaitCode::TargetPresentationSkipped;
        }
        if (exactPresentation && diagnostics.lastPresentedFrameSequence > target)
        {
            return RuntimeFrameWaitCode::TargetPresentationSuperseded;
        }
        return std::nullopt;
    }

    bool RuntimeFrameDriver::IsPublicationBlockedBySuspendedSurface(
        const RuntimeFrameWaitRequest& request,
        const RenderDiagnosticsSnapshot& diagnostics,
        const EngineRenderRuntimeDiagnostics& engineDiagnostics,
        const HAL::NativeSurfaceDesc& observedSurface) noexcept
    {
        const uint64 target = request.minimumPublishedSequence;
        return request.requireExactPresentation && target != 0 &&
               diagnostics.lastPublishedFrameSequence < target &&
               (!engineDiagnostics.available ||
                engineDiagnostics.requiredSceneFrameSequence < target) &&
               diagnostics.surfaceGeneration != 0 &&
               observedSurface.generation >= diagnostics.surfaceGeneration &&
               observedSurface.platform != HAL::NativeSurfacePlatform::None &&
               (observedSurface.width == 0 || observedSurface.height == 0);
    }
} // namespace RVX
