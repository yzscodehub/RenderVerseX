#pragma once

/**
 * @file RenderRuntimeTypes.h
 * @brief Public value-only render runtime configuration and result contracts.
 */

#include "Core/Diagnostics/Trace.h"
#include "Render/Features/RenderFeatureTypes.h"
#include "Render/RenderTransportTypes.h"
#include "RenderContracts/RenderFeatureFactory.h"
#include "RenderContracts/RenderIdentity.h"
#include "RenderContracts/RenderWorkBudget.h"
#include "RHI/RHIPresentation.h"

#include <chrono>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace RVX
{
    enum class RenderExecutorKind : uint8
    {
        None = 0,
        Dedicated = 1,
        InlineTest = 2
    };

    enum class RenderLifecycleState : uint8
    {
        Stopped = 0,
        Starting = 1,
        Running = 2,
        StopRequested = 3,
        Draining = 4,
        Failed = 5
    };

    /**
     * @brief Immutable state of the one-shot Toon-outline qualification admission.
     *
     * RequestToonOutlineQualificationProbe() only reports whether the update
     * owner successfully handed the request to the runtime. The Render owner
     * resolves this value later, before recording the target frame, so callers
     * can fail immediately when that owner rejects the probe instead of
     * treating rejection as a GPU-completion timeout.
     */
    enum class RenderToonOutlineQualificationRequestState : uint8
    {
        NotRequested = 0,
        PendingRenderOwnerAdmission = 1,
        Accepted = 2,
        RejectedByRenderOwner = 3,
        RejectedByRuntimeShutdown = 4
    };

    /** @brief Value-only terminal admission result for the Toon qualification probe. */
    struct RenderToonOutlineQualificationRequestResult
    {
        RenderToonOutlineQualificationRequestState state =
            RenderToonOutlineQualificationRequestState::NotRequested;
        const char* diagnostic = "toon outline qualification probe was not requested";

        [[nodiscard]] constexpr bool IsTerminal() const noexcept
        {
            return state == RenderToonOutlineQualificationRequestState::Accepted ||
                   state == RenderToonOutlineQualificationRequestState::RejectedByRenderOwner ||
                   state == RenderToonOutlineQualificationRequestState::RejectedByRuntimeShutdown;
        }

        [[nodiscard]] constexpr bool IsAccepted() const noexcept
        {
            return state == RenderToonOutlineQualificationRequestState::Accepted;
        }

        [[nodiscard]] constexpr bool IsRejected() const noexcept
        {
            return state == RenderToonOutlineQualificationRequestState::RejectedByRenderOwner ||
                   state == RenderToonOutlineQualificationRequestState::RejectedByRuntimeShutdown;
        }
    };

    /**
     * @brief Immutable state of the one-shot Hi-Z reflection qualification admission.
     *
     * Publishing the request is distinct from Render-owner admission.  The
     * owner resolves the request immediately before consuming the first frame
     * published after the request's linearization point, which prevents an
     * already-published frame from stealing an exact-frame qualification.
     */
    enum class RenderHiZReflectionQualificationRequestState : uint8
    {
        NotRequested = 0,
        PendingRenderOwnerAdmission = 1,
        Accepted = 2,
        RejectedByRenderOwner = 3,
        RejectedByRuntimeShutdown = 4
    };

    /** @brief Value-only Render-owner admission result for the Hi-Z probe. */
    struct RenderHiZReflectionQualificationRequestResult
    {
        RenderHiZReflectionQualificationRequestState state =
            RenderHiZReflectionQualificationRequestState::NotRequested;
        uint64 targetFrameSequence = 0;
        const char* diagnostic =
            "Hi-Z reflection qualification probe was not requested";

        [[nodiscard]] constexpr bool IsTerminal() const noexcept
        {
            return state ==
                       RenderHiZReflectionQualificationRequestState::Accepted ||
                   state == RenderHiZReflectionQualificationRequestState::
                                RejectedByRenderOwner ||
                   state == RenderHiZReflectionQualificationRequestState::
                                RejectedByRuntimeShutdown;
        }

        [[nodiscard]] constexpr bool IsAccepted() const noexcept
        {
            return state ==
                       RenderHiZReflectionQualificationRequestState::Accepted &&
                   targetFrameSequence != 0;
        }

        [[nodiscard]] constexpr bool IsRejected() const noexcept
        {
            return state == RenderHiZReflectionQualificationRequestState::
                                RejectedByRenderOwner ||
                   state == RenderHiZReflectionQualificationRequestState::
                                RejectedByRuntimeShutdown;
        }
    };

    enum class RenderResultClass : uint8
    {
        Success = 0,
        ExpectedPressure = 1,
        RecoverableFrame = 2,
        FrameFatal = 3,
        RuntimeFatal = 4
    };

    enum class RenderFramePublishCode : uint8
    {
        Accepted = 0,
        ReplacedOlder = 1,
        InvalidPacket = 2,
        OutOfOrder = 3,
        ShuttingDown = 4,
        NotRunning = 5,
        SceneUpdateBackpressure = 6,
        InvalidSceneUpdate = 7
    };

    struct RenderFramePublishResult
    {
        RenderFramePublishCode code = RenderFramePublishCode::InvalidPacket;
        RenderResultClass resultClass = RenderResultClass::RecoverableFrame;
        uint64 sequence = 0;
        uint64 replacedSequence = 0;
        uint64 sceneRevision = 0;
        bool sceneUpdateAccepted = false;
        // Current publication stands. Send a fresh full scene next time when
        // the owner's unpresented mutation journal has lost a required prefix.
        bool sceneCheckpointRequested = false;
        // Transport owns this sequence, but the view was known incompatible
        // before mailbox admission. A paired reliable update may still stand.
        bool viewDiscardedForSurface = false;
    };

    enum class RenderResizeCode : uint8
    {
        Accepted = 0,
        CoalescedOlder = 1,
        StaleGeneration = 2,
        InvalidSurface = 3,
        ShuttingDown = 4,
        NotRunning = 5
    };

    struct RenderResizeResult
    {
        RenderResizeCode code = RenderResizeCode::InvalidSurface;
        RenderResultClass resultClass = RenderResultClass::RecoverableFrame;
        uint64 generation = 0;
        uint64 replacedGeneration = 0;
    };

    enum class RenderRuntimeCode : uint8
    {
        None = 0,
        Running = 1,
        StopRequested = 2,
        Stopped = 3,
        InvalidConfiguration = 4,
        InvalidSurface = 5,
        ExecutorStartFailed = 6,
        DeviceCreationFailed = 7,
        SurfaceCreationFailed = 8,
        RenderGraphValidationFailed = 9,
        DeviceLost = 10,
        UnhandledException = 11,
        OwnershipViolation = 12,
        StartupTimedOut = 13,
        ShutdownTimedOut = 14,
        SurfaceNotReady = 15
    };

    enum class RenderTerminalCause : uint8
    {
        None = 0,
        NormalStop = 1,
        StartupFailure = 2,
        DeviceLost = 3,
        UnhandledException = 4,
        OwnershipViolation = 5,
        WatchdogTimeout = 6,
        ExecutorFailure = 7
    };

    enum class RenderTeardownMode : uint8
    {
        None = 0,
        NormalDrain = 1,
        DeviceLostTeardown = 2,
        FatalTimeout = 3
    };

    struct RenderRuntimeResult
    {
        RenderRuntimeCode code = RenderRuntimeCode::None;
        RenderResultClass resultClass = RenderResultClass::Success;
        RenderLifecycleState lifecycle = RenderLifecycleState::Stopped;
        RenderExecutorKind executor = RenderExecutorKind::None;
        RenderTerminalCause terminalCause = RenderTerminalCause::None;
        RenderTeardownMode teardownMode = RenderTeardownMode::None;
        RHIBackendType backend = RHIBackendType::None;
        uint64 frameSequence = 0;
        uint64 requestSequence = 0;
        AssetId assetId{};
        RenderResourceHandle handle{};
        uint64 surfaceGeneration = 0;
        uint32 nativeError = 0;
        std::string message{};
        /** A frame was submitted, but the swap chain did not accept its presentation. */
        bool submissionNotPresented = false;
    };

    enum class RenderShutdownCode : uint8
    {
        None = 0,
        Completed = 1,
        AlreadyStopped = 2,
        DeviceLost = 3,
        TimedOut = 4,
        ExecutorJoinFailed = 5
    };

    struct RenderShutdownResult
    {
        RenderShutdownCode code = RenderShutdownCode::None;
        RenderResultClass resultClass = RenderResultClass::Success;
        RenderLifecycleState lifecycle = RenderLifecycleState::Stopped;
        RenderTerminalCause terminalCause = RenderTerminalCause::None;
        RenderTeardownMode teardownMode = RenderTeardownMode::None;
        RHIBackendType backend = RHIBackendType::None;
        uint64 lastSubmittedFrameSequence = 0;
        uint64 surfaceGeneration = 0;
        uint32 nativeError = 0;
        std::string message{};
    };

    /** Optional scheduling observations for an explicitly instrumented run. */
    enum class RenderWorkerObservation : uint8
    {
        Disabled = 0,
        DefaultPriority,
        NormalPriority,
        PerformanceClass
    };

    struct RenderRuntimeConfig
    {
        RHIBackendType backendType = RHIBackendType::Auto;
        RHISwapChainConfig swapChain{};
        bool enableValidation = true;
        bool enableGPUValidation = false;
        bool allowSoftwareAdapter = false;
        uint32 frameBuffering = 2;
        RenderTransportConfig transports{};
        RenderIterationBudgets iterationBudgets{};
        /** @brief Optional commit/preset identity copied into frame execution receipts. */
        RenderExecutionBuildIdentity executionBuildIdentity{};
        /** @brief Optional correlated diagnostics context; disabled by default. */
        Diagnostics::TraceContext startupTraceContext{};
        std::chrono::milliseconds startupWatchdog{60000};
        std::chrono::milliseconds shutdownWatchdog{30000};
        /** @brief Retain recent source-bound GPU completions for a frame-series observer. */
        bool retainGpuFrameTimingSamples = false;
        /** @brief Record inclusive CPU setup scopes and render-thread creation calls. */
        bool captureGraphSetupTiming = false;
        /** @brief Query backend device-local memory budgets periodically on benchmark frames. */
        bool sampleFrameMemory = false;
        /** Capture all graph work on Graphics, including warm-up and teardown.
         * Never change queue ownership midway through a diagnostic session. */
        bool graphicsOnlyForPassDiagnostics = false;
        RenderWorkerObservation workerObservation = RenderWorkerObservation::Disabled;
        /** Opt a latency-sensitive host into ordinary thread priority, where supported. */
        bool preferNormalWorkerPriority = false;
        /** Optional CPU work budget for a dedicated worker on hybrid Windows systems.
         * Zero leaves placement to the host. Diagnostic modes override this setting. */
        uint64 performanceCoreBudgetNanoseconds = 0;
        /** Optional shared occupancy limits. No live service or RHI references cross this boundary. */
        std::optional<RenderWorkBudgetLimits> workBudget{};
        /** Features besides the built-in ones. The engine adds those of its modules. */
        std::vector<RenderFeatureFactory> features{};

        [[nodiscard]] bool RequestsPerformanceCores() const noexcept
        {
            return workerObservation == RenderWorkerObservation::PerformanceClass ||
                   (workerObservation == RenderWorkerObservation::Disabled && performanceCoreBudgetNanoseconds != 0);
        }

        [[nodiscard]] bool RequestsNormalWorkerPriority() const noexcept
        {
            // Explicit diagnostic controls must remain capable of exercising
            // the unmodified platform bootstrap in the same executable.
            return workerObservation == RenderWorkerObservation::NormalPriority ||
                   workerObservation == RenderWorkerObservation::PerformanceClass ||
                   (workerObservation == RenderWorkerObservation::Disabled && preferNormalWorkerPriority);
        }
    };

    /** @brief Structured exception raised only after runtime startup fails. */
    class RenderSubsystemInitializationError final : public std::runtime_error
    {
    public:
        explicit RenderSubsystemInitializationError(RenderRuntimeResult result)
            : std::runtime_error(result.message.empty()
                                     ? "Render subsystem initialization failed"
                                     : result.message),
              m_result(std::move(result))
        {
        }

        [[nodiscard]] const RenderRuntimeResult& GetResult() const noexcept
        {
            return m_result;
        }

    private:
        RenderRuntimeResult m_result;
    };

    [[nodiscard]] constexpr bool IsDeclaredRenderFramePublishCode(
        RenderFramePublishCode code) noexcept
    {
        return code >= RenderFramePublishCode::Accepted &&
               code <= RenderFramePublishCode::InvalidSceneUpdate;
    }

    [[nodiscard]] constexpr RenderResultClass ClassifyRenderFramePublishCode(
        RenderFramePublishCode code) noexcept
    {
        switch (code)
        {
            case RenderFramePublishCode::Accepted:
                return RenderResultClass::Success;
            case RenderFramePublishCode::ReplacedOlder:
            case RenderFramePublishCode::ShuttingDown:
            case RenderFramePublishCode::NotRunning:
            case RenderFramePublishCode::SceneUpdateBackpressure:
                return RenderResultClass::ExpectedPressure;
            case RenderFramePublishCode::InvalidPacket:
            case RenderFramePublishCode::OutOfOrder:
            case RenderFramePublishCode::InvalidSceneUpdate:
                return RenderResultClass::RecoverableFrame;
        }
        return RenderResultClass::RecoverableFrame;
    }

    [[nodiscard]] constexpr bool IsDeclaredRenderResizeCode(
        RenderResizeCode code) noexcept
    {
        return code >= RenderResizeCode::Accepted &&
               code <= RenderResizeCode::NotRunning;
    }

    [[nodiscard]] constexpr RenderResultClass ClassifyRenderResizeCode(
        RenderResizeCode code) noexcept
    {
        switch (code)
        {
            case RenderResizeCode::Accepted:
                return RenderResultClass::Success;
            case RenderResizeCode::CoalescedOlder:
            case RenderResizeCode::ShuttingDown:
            case RenderResizeCode::NotRunning:
                return RenderResultClass::ExpectedPressure;
            case RenderResizeCode::StaleGeneration:
            case RenderResizeCode::InvalidSurface:
                return RenderResultClass::RecoverableFrame;
        }
        return RenderResultClass::RecoverableFrame;
    }

    [[nodiscard]] constexpr bool IsDeclaredRenderRuntimeCode(
        RenderRuntimeCode code) noexcept
    {
        return code >= RenderRuntimeCode::None &&
               code <= RenderRuntimeCode::SurfaceNotReady;
    }

    [[nodiscard]] constexpr bool IsDeclaredRenderShutdownCode(
        RenderShutdownCode code) noexcept
    {
        return code >= RenderShutdownCode::None &&
               code <= RenderShutdownCode::ExecutorJoinFailed;
    }
} // namespace RVX
