#include "Runtime/RenderThreadRuntime.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <optional>
#include <utility>

namespace RVX
{
namespace
{
    constexpr std::chrono::milliseconds RVX_RENDER_COMPLETION_WAIT_INTERVAL{2};
    constexpr std::chrono::milliseconds RVX_RENDER_SURFACE_RETRY_INTERVAL{16};

    [[nodiscard]] bool IsDeclaredExecutorKind(
        RenderExecutorKind kind) noexcept
    {
        switch (kind)
        {
            case RenderExecutorKind::None:
            case RenderExecutorKind::Dedicated:
            case RenderExecutorKind::InlineTest:
                return true;
        }
        return false;
    }

    [[nodiscard]] bool IsDeclaredBackendType(
        RHIBackendType backend) noexcept
    {
        switch (backend)
        {
            case RHIBackendType::None:
            case RHIBackendType::Auto:
            case RHIBackendType::DX11:
            case RHIBackendType::DX12:
            case RHIBackendType::Vulkan:
            case RHIBackendType::Metal:
            case RHIBackendType::OpenGL:
                return true;
        }
        return false;
    }

    [[nodiscard]] const char* GetToonOutlineQualificationRequestDiagnostic(
        RenderToonOutlineQualificationRequestState state) noexcept
    {
        switch (state)
        {
            case RenderToonOutlineQualificationRequestState::NotRequested:
                return "toon outline qualification probe was not requested";
            case RenderToonOutlineQualificationRequestState::PendingRenderOwnerAdmission:
                return "toon outline qualification probe is awaiting render-owner admission";
            case RenderToonOutlineQualificationRequestState::Accepted:
                return "toon outline qualification probe was accepted by the render owner";
            case RenderToonOutlineQualificationRequestState::RejectedByRenderOwner:
                return "toon outline qualification probe was rejected by the render owner";
            case RenderToonOutlineQualificationRequestState::RejectedByRuntimeShutdown:
                return "toon outline qualification probe was rejected because the render runtime sealed before admission";
        }
        return "toon outline qualification probe has an invalid admission state";
    }

    [[nodiscard]] const char* GetHiZReflectionQualificationRequestDiagnostic(
        RenderHiZReflectionQualificationRequestState state) noexcept
    {
        switch (state)
        {
            case RenderHiZReflectionQualificationRequestState::NotRequested:
                return "Hi-Z reflection qualification probe was not requested";
            case RenderHiZReflectionQualificationRequestState::
                PendingRenderOwnerAdmission:
                return "Hi-Z reflection qualification probe is awaiting render-owner admission";
            case RenderHiZReflectionQualificationRequestState::Accepted:
                return "Hi-Z reflection qualification probe was accepted by the render owner";
            case RenderHiZReflectionQualificationRequestState::
                RejectedByRenderOwner:
                return "Hi-Z reflection qualification probe was rejected by the render owner";
            case RenderHiZReflectionQualificationRequestState::
                RejectedByRuntimeShutdown:
                return "Hi-Z reflection qualification probe was rejected because the render runtime sealed before admission";
        }
        return "Hi-Z reflection qualification probe has an invalid admission state";
    }

    class TerminatingRenderFatalPolicy final : public IRenderFatalPolicy
    {
    public:
        void Terminate(
            const RenderDiagnosticsSnapshot& diagnostics) override
        {
            static_cast<void>(RenderDiagnosticsPublisher::SaveArtifact(
                diagnostics,
                "RenderRuntimeFatalDiagnostics.json"));
            std::terminate();
        }
    };

    class SteadyRenderMonotonicClock final : public IRenderMonotonicClock
    {
    public:
        [[nodiscard]] TimePoint Now() const noexcept override
        {
            return std::chrono::steady_clock::now();
        }
    };

    RenderRuntimeResult MakeRuntimeResult(RenderRuntimeCode code,
                                          RenderExecutorKind executor,
                                          RHIBackendType backend,
                                          uint64 surfaceGeneration)
    {
        RenderRuntimeResult result;
        result.code = code;
        result.executor = executor;
        result.backend = backend;
        result.surfaceGeneration = surfaceGeneration;

        switch (code)
        {
            case RenderRuntimeCode::None:
                break;
            case RenderRuntimeCode::Running:
                result.lifecycle = RenderLifecycleState::Running;
                break;
            case RenderRuntimeCode::StopRequested:
                result.lifecycle = RenderLifecycleState::StopRequested;
                result.terminalCause = RenderTerminalCause::NormalStop;
                result.teardownMode = RenderTeardownMode::NormalDrain;
                break;
            case RenderRuntimeCode::Stopped:
                result.lifecycle = RenderLifecycleState::Stopped;
                result.terminalCause = RenderTerminalCause::NormalStop;
                result.teardownMode = RenderTeardownMode::NormalDrain;
                break;
            case RenderRuntimeCode::InvalidConfiguration:
            case RenderRuntimeCode::InvalidSurface:
            case RenderRuntimeCode::ExecutorStartFailed:
            case RenderRuntimeCode::DeviceCreationFailed:
            case RenderRuntimeCode::SurfaceCreationFailed:
                result.resultClass = RenderResultClass::RuntimeFatal;
                result.lifecycle = RenderLifecycleState::Failed;
                result.terminalCause = RenderTerminalCause::StartupFailure;
                result.teardownMode = RenderTeardownMode::NormalDrain;
                break;
            case RenderRuntimeCode::RenderGraphValidationFailed:
                result.resultClass = RenderResultClass::FrameFatal;
                result.lifecycle = RenderLifecycleState::Running;
                break;
            case RenderRuntimeCode::SurfaceNotReady:
                result.resultClass = RenderResultClass::RecoverableFrame;
                result.lifecycle = RenderLifecycleState::Running;
                break;
            case RenderRuntimeCode::DeviceLost:
                result.resultClass = RenderResultClass::RuntimeFatal;
                result.lifecycle = RenderLifecycleState::Failed;
                result.terminalCause = RenderTerminalCause::DeviceLost;
                result.teardownMode = RenderTeardownMode::DeviceLostTeardown;
                break;
            case RenderRuntimeCode::UnhandledException:
                result.resultClass = RenderResultClass::RuntimeFatal;
                result.lifecycle = RenderLifecycleState::Failed;
                result.terminalCause = RenderTerminalCause::UnhandledException;
                result.teardownMode = RenderTeardownMode::NormalDrain;
                break;
            case RenderRuntimeCode::OwnershipViolation:
                result.resultClass = RenderResultClass::RuntimeFatal;
                result.lifecycle = RenderLifecycleState::Failed;
                result.terminalCause = RenderTerminalCause::OwnershipViolation;
                result.teardownMode = RenderTeardownMode::NormalDrain;
                break;
            case RenderRuntimeCode::StartupTimedOut:
            case RenderRuntimeCode::ShutdownTimedOut:
                result.resultClass = RenderResultClass::RuntimeFatal;
                result.lifecycle = RenderLifecycleState::Failed;
                result.terminalCause = RenderTerminalCause::WatchdogTimeout;
                result.teardownMode = RenderTeardownMode::FatalTimeout;
                break;
        }
        return result;
    }

    RenderRuntimeResult NormalizeRuntimeResult(
        const RenderRuntimeResult& source,
        RenderExecutorKind executor,
        RHIBackendType fallbackBackend,
        uint64 surfaceGeneration)
    {
        if (!IsDeclaredBackendType(source.backend))
        {
            RenderRuntimeResult result = MakeRuntimeResult(
                RenderRuntimeCode::OwnershipViolation,
                executor,
                RHIBackendType::None,
                source.surfaceGeneration == 0U
                    ? surfaceGeneration
                    : source.surfaceGeneration);
            result.frameSequence = source.frameSequence;
            result.requestSequence = source.requestSequence;
            result.assetId = source.assetId;
            result.handle = source.handle;
            result.nativeError = source.nativeError;
            result.message =
                "Render consumer returned an undeclared backend";
            if (!source.message.empty())
            {
                result.message += " | " + source.message;
            }
            return result;
        }
        if (!IsDeclaredRenderRuntimeCode(source.code))
        {
            RenderRuntimeResult result = MakeRuntimeResult(
                RenderRuntimeCode::OwnershipViolation,
                executor,
                source.backend == RHIBackendType::None
                    ? fallbackBackend
                    : source.backend,
                source.surfaceGeneration == 0U
                    ? surfaceGeneration
                    : source.surfaceGeneration);
            result.frameSequence = source.frameSequence;
            result.requestSequence = source.requestSequence;
            result.assetId = source.assetId;
            result.handle = source.handle;
            result.nativeError = source.nativeError;
            result.message =
                "Render consumer returned an undeclared runtime code";
            return result;
        }
        RenderRuntimeResult result = MakeRuntimeResult(
            source.code, executor, fallbackBackend, surfaceGeneration);
        result.backend = source.backend == RHIBackendType::None
                             ? fallbackBackend
                             : source.backend;
        result.frameSequence = source.frameSequence;
        result.requestSequence = source.requestSequence;
        result.assetId = source.assetId;
        result.handle = source.handle;
        result.nativeError = source.nativeError;
        result.message = source.message;
        result.submissionNotPresented = source.submissionNotPresented;
        return result;
    }

    RenderShutdownResult MakeShutdownResult(RenderShutdownCode code,
                                            RHIBackendType backend,
                                            uint64 frameSequence,
                                            uint64 surfaceGeneration)
    {
        RenderShutdownResult result;
        result.code = code;
        result.backend = backend;
        result.lastSubmittedFrameSequence = frameSequence;
        result.surfaceGeneration = surfaceGeneration;

        switch (code)
        {
            case RenderShutdownCode::None:
                break;
            case RenderShutdownCode::Completed:
                result.terminalCause = RenderTerminalCause::NormalStop;
                result.teardownMode = RenderTeardownMode::NormalDrain;
                break;
            case RenderShutdownCode::AlreadyStopped:
                result.terminalCause = RenderTerminalCause::NormalStop;
                break;
            case RenderShutdownCode::DeviceLost:
                result.resultClass = RenderResultClass::RuntimeFatal;
                result.lifecycle = RenderLifecycleState::Failed;
                result.terminalCause = RenderTerminalCause::DeviceLost;
                result.teardownMode = RenderTeardownMode::DeviceLostTeardown;
                break;
            case RenderShutdownCode::TimedOut:
                result.resultClass = RenderResultClass::RuntimeFatal;
                result.lifecycle = RenderLifecycleState::Failed;
                result.terminalCause = RenderTerminalCause::WatchdogTimeout;
                result.teardownMode = RenderTeardownMode::FatalTimeout;
                break;
            case RenderShutdownCode::ExecutorJoinFailed:
                result.resultClass = RenderResultClass::RuntimeFatal;
                result.lifecycle = RenderLifecycleState::Failed;
                result.terminalCause = RenderTerminalCause::ExecutorFailure;
                result.teardownMode = RenderTeardownMode::FatalTimeout;
                break;
        }
        return result;
    }

    RenderShutdownResult NormalizeShutdownResult(
        const RenderShutdownResult& source,
        RHIBackendType fallbackBackend,
        uint64 frameSequence,
        uint64 surfaceGeneration)
    {
        if (!IsDeclaredBackendType(source.backend))
        {
            RenderShutdownResult result = MakeShutdownResult(
                RenderShutdownCode::ExecutorJoinFailed,
                RHIBackendType::None,
                source.lastSubmittedFrameSequence == 0U
                    ? frameSequence
                    : source.lastSubmittedFrameSequence,
                source.surfaceGeneration == 0U
                    ? surfaceGeneration
                    : source.surfaceGeneration);
            result.nativeError = source.nativeError;
            result.message =
                "Render consumer returned an undeclared backend";
            if (!source.message.empty())
            {
                result.message += " | " + source.message;
            }
            return result;
        }
        if (!IsDeclaredRenderShutdownCode(source.code))
        {
            RenderShutdownResult result = MakeShutdownResult(
                RenderShutdownCode::ExecutorJoinFailed,
                source.backend == RHIBackendType::None
                    ? fallbackBackend
                    : source.backend,
                source.lastSubmittedFrameSequence == 0U
                    ? frameSequence
                    : source.lastSubmittedFrameSequence,
                source.surfaceGeneration == 0U
                    ? surfaceGeneration
                    : source.surfaceGeneration);
            result.nativeError = source.nativeError;
            result.message =
                "Render consumer returned an undeclared shutdown code";
            return result;
        }
        RenderShutdownResult result = MakeShutdownResult(
            source.code, fallbackBackend, frameSequence, surfaceGeneration);
        result.backend = source.backend == RHIBackendType::None
                             ? fallbackBackend
                             : source.backend;
        result.nativeError = source.nativeError;
        result.message = source.message;
        return result;
    }
} // namespace

    RenderThreadRuntime::RenderThreadRuntime(
        RenderRuntimeConfig config,
        HAL::NativeSurfaceDesc surface,
        RenderExecutorKind executorKind,
        std::unique_ptr<IRenderExecutor> executor,
        std::unique_ptr<IRenderFrameConsumer> consumer,
        std::shared_ptr<IRenderRuntimeLifecycleHook> lifecycleHook,
        std::shared_ptr<IRenderFatalPolicy> fatalPolicy,
        std::shared_ptr<IRenderPublicationHook> publicationHook,
        std::shared_ptr<IRenderWaitHook> waitHook,
        std::shared_ptr<IRenderMonotonicClock> clock,
        std::shared_ptr<IRenderFrameAcquireHook> frameAcquireHook)
        : m_config(std::move(config)),
          m_initialSurface(surface),
          m_executorKind(IsDeclaredExecutorKind(executorKind)
                             ? executorKind
                             : RenderExecutorKind::None),
          m_executor(std::move(executor)),
          m_consumer(std::move(consumer)),
          m_lifecycleHook(std::move(lifecycleHook)),
          m_fatalPolicy(std::move(fatalPolicy)),
          m_publicationHook(std::move(publicationHook)),
          m_waitHook(std::move(waitHook)),
          m_clock(std::move(clock)),
          m_frameAcquireHook(std::move(frameAcquireHook)),
          m_currentSurface(surface),
          m_latestResizeGeneration(surface.generation)
    {
        if (!IsDeclaredBackendType(m_config.backendType))
        {
            m_config.backendType = RHIBackendType::None;
        }
        if (m_config.transports.IsValid())
        {
            m_frameMailboxV5 = std::make_unique<RenderFrameMailboxV5>(
                m_config.transports.frameCapacity);
            m_sceneUpdateQueue = std::make_unique<RenderSceneUpdateQueue>(
                m_config.transports.sceneUpdateCapacity);
            m_controlMailbox = std::make_unique<SurfaceControlMailbox>(
                nullptr, nullptr);
            m_resourceGateway = std::make_unique<RenderResourceGateway>(
                m_config.transports,
                nullptr,
                nullptr,
                &RuntimeFatalThunk,
                this,
                &GatewayPublicationThunk,
                this);
        }
        if (m_fatalPolicy == nullptr)
        {
            m_fatalPolicy =
                std::make_shared<TerminatingRenderFatalPolicy>();
        }
        if (m_clock == nullptr)
        {
            m_clock = std::make_shared<SteadyRenderMonotonicClock>();
        }

        m_diagnosticsState.executor = m_executorKind;
        m_diagnosticsState.backend = m_config.backendType;
        m_diagnosticsState.surfaceGeneration = surface.generation;
        m_diagnosticsState.surfaceWidth = surface.width;
        m_diagnosticsState.surfaceHeight = surface.height;
        m_diagnosticsState.frameTransport.capacity =
            m_config.transports.frameCapacity;
        m_diagnosticsState.uploadTransport.requestCapacity =
            m_config.transports.uploadRequestCapacity;
        m_diagnosticsState.uploadTransport.byteCapacity =
            m_config.transports.uploadByteCapacity;
        m_diagnosticsState.releaseTransport.capacity =
            m_config.transports.statusSlotCapacity == 0U
                ? 0U
                : m_config.transports.statusSlotCapacity - 1U;
        PublishDiagnostics();
    }

    RenderThreadRuntime::RenderThreadRuntime(
        RenderRuntimeConfig config,
        HAL::NativeSurfaceDesc surface,
        RenderExecutorKind executorKind,
        std::unique_ptr<IRenderExecutor> executor,
        std::unique_ptr<IRenderRuntimeFactory> factory,
        std::shared_ptr<IRenderRuntimeLifecycleHook> lifecycleHook,
        std::shared_ptr<IRenderFatalPolicy> fatalPolicy,
        std::shared_ptr<IRenderPublicationHook> publicationHook,
        std::shared_ptr<IRenderWaitHook> waitHook,
        std::shared_ptr<IRenderMonotonicClock> clock,
        std::shared_ptr<IRenderFrameAcquireHook> frameAcquireHook)
        : RenderThreadRuntime(std::move(config),
                              surface,
                              executorKind,
                              std::move(executor),
                              std::unique_ptr<IRenderFrameConsumer>{},
                              std::move(lifecycleHook),
                              std::move(fatalPolicy),
                              std::move(publicationHook),
                              std::move(waitHook),
                              std::move(clock),
                              std::move(frameAcquireHook))
    {
        m_factory = std::move(factory);
    }

    RenderThreadRuntime::~RenderThreadRuntime()
    {
        if (m_started.load(std::memory_order_acquire) &&
            !m_joined.load(std::memory_order_acquire))
        {
            (void)Stop();
        }
    }

    RenderRuntimeResult RenderThreadRuntime::Start()
    {
        Diagnostics::TraceSpan startupSpan = Diagnostics::BeginTraceSpan(
            m_config.startupTraceContext,
            "Render.Runtime.Start");
        const RenderLifecycleState lifecycle =
            m_lifecycle.load(std::memory_order_acquire);
        if (lifecycle != RenderLifecycleState::Stopped ||
            m_started.load(std::memory_order_acquire))
        {
            startupSpan.SetAttribute("result", "already-started");
            return GetLastRuntimeResult();
        }

        TransitionTo(RenderLifecycleState::Starting, "startup requested");

        if (!IsConfigurationValid())
        {
            RenderRuntimeResult result = MakeRuntimeResult(
                RenderRuntimeCode::InvalidConfiguration,
                m_executorKind,
                m_config.backendType,
                m_initialSurface.generation);
            result.message = "Invalid render runtime configuration";
            (void)TryClaimTerminalResult(result);
            TransitionTo(RenderLifecycleState::Failed,
                         "configuration validation failed");
            SealPublication();
            PublishDiagnostics();
            startupSpan.SetAttribute("result", "invalid-configuration");
            return result;
        }
        if (!IsSurfaceValid(m_initialSurface))
        {
            RenderRuntimeResult result = MakeRuntimeResult(
                RenderRuntimeCode::InvalidSurface,
                m_executorKind,
                m_config.backendType,
                m_initialSurface.generation);
            result.message = "Invalid initial native surface";
            (void)TryClaimTerminalResult(result);
            TransitionTo(RenderLifecycleState::Failed,
                         "surface validation failed");
            SealPublication();
            PublishDiagnostics();
            startupSpan.SetAttribute("result", "invalid-surface");
            return result;
        }

        const RenderExecutorStartResult executorStart = m_executor->Start(*this);
        if (executorStart.code != RenderExecutorStartCode::Started)
        {
            RenderRuntimeResult result = MakeRuntimeResult(
                RenderRuntimeCode::ExecutorStartFailed,
                m_executorKind,
                m_config.backendType,
                m_initialSurface.generation);
            result.nativeError = executorStart.nativeError;
            result.message = "Render executor failed to start";
            (void)TryClaimTerminalResult(result);
            TransitionTo(RenderLifecycleState::Failed,
                         "executor start failed");
            SealPublication();
            PublishDiagnostics();
            startupSpan.SetAttribute("result", "executor-start-failed");
            return result;
        }

        m_started.store(true, std::memory_order_release);
        NotifyExecutor();

        const auto deadline = m_clock->Now() + m_config.startupWatchdog;
        std::unique_lock lock(m_stateMutex);
        bool startupTimedOut = false;
        if (!m_startupCv.wait_until(lock,
                                    deadline,
                                    [this]() { return m_startupAcknowledged; }))
        {
            lock.unlock();
            std::unique_lock arbitrationLock(
                m_startupArbitrationMutex, std::defer_lock);
            if (!arbitrationLock.try_lock_until(
                    m_clock->Now() +
                    m_config.shutdownWatchdog))
            {
                RenderRuntimeResult timeout = MakeRuntimeResult(
                    RenderRuntimeCode::StartupTimedOut,
                    m_executorKind,
                    m_config.backendType,
                    m_initialSurface.generation);
                timeout.message =
                    "Render runtime startup publication did not converge";
                (void)TryClaimTerminalResult(timeout);
                TransitionTo(RenderLifecycleState::Failed,
                             "startup publication watchdog expired");
                SealPublication();
                RenderShutdownResult shutdown = MakeShutdownResult(
                    RenderShutdownCode::TimedOut,
                    timeout.backend,
                    m_lastSubmittedFrameSequence.load(
                        std::memory_order_acquire),
                    timeout.surfaceGeneration);
                shutdown.message =
                    "Startup publication fatal policy watchdog expired";
                StoreShutdownResultAndRecordFailure(std::move(shutdown));
                PublishDiagnostics();
                TerminateAfterFatalDiagnostics();
            }

            lock.lock();
            if (!m_startupAcknowledged)
            {
                startupTimedOut = true;
                m_startupResolution.store(StartupResolution::TimedOut,
                                          std::memory_order_release);
                RenderRuntimeResult timeout = MakeRuntimeResult(
                    RenderRuntimeCode::StartupTimedOut,
                    m_executorKind,
                    m_config.backendType,
                    m_initialSurface.generation);
                timeout.message =
                    "Render runtime startup watchdog expired";
                (void)TryClaimTerminalResultLocked(timeout);
            }
        }
        const RenderRuntimeResult result = m_lastRuntimeResult;
        lock.unlock();

        if (startupTimedOut)
        {
            TransitionTo(RenderLifecycleState::Failed,
                         "startup watchdog expired");
            SealPublication();
            m_controlMailbox->RequestStop();
            PublishDiagnostics();
            NotifyExecutor();

            const RenderExecutorJoinResult join = m_executor->JoinUntil(
                m_clock->Now() +
                m_config.shutdownWatchdog);
            if (join.code == RenderExecutorJoinCode::Joined)
            {
                m_joined.store(true, std::memory_order_release);
                startupSpan.SetAttribute("result", "startup-timed-out");
                return result;
            }

            RenderShutdownResult shutdown = MakeShutdownResult(
                join.code == RenderExecutorJoinCode::TimedOut
                    ? RenderShutdownCode::TimedOut
                    : RenderShutdownCode::ExecutorJoinFailed,
                result.backend,
                m_lastSubmittedFrameSequence.load(
                    std::memory_order_acquire),
                result.surfaceGeneration);
            shutdown.message =
                join.code == RenderExecutorJoinCode::TimedOut
                    ? "Render executor join watchdog expired"
                    : "Render executor rejected join";
            StoreShutdownResultAndRecordFailure(std::move(shutdown));
            PublishDiagnostics();
            TerminateAfterFatalDiagnostics();
        }

        if (result.code != RenderRuntimeCode::Running)
        {
            const RenderExecutorJoinResult join = m_executor->JoinUntil(
                m_clock->Now() + m_config.shutdownWatchdog);
            if (join.code == RenderExecutorJoinCode::Joined)
            {
                m_joined.store(true, std::memory_order_release);
            }
            else
            {
                RenderShutdownResult shutdown = MakeShutdownResult(
                    join.code == RenderExecutorJoinCode::TimedOut
                        ? RenderShutdownCode::TimedOut
                        : RenderShutdownCode::ExecutorJoinFailed,
                    result.backend,
                    m_lastSubmittedFrameSequence.load(
                        std::memory_order_acquire),
                    result.surfaceGeneration);
                shutdown.message =
                    join.code == RenderExecutorJoinCode::TimedOut
                        ? "Render executor join watchdog expired after startup failure"
                        : "Render executor rejected join after startup failure";
                StoreShutdownResultAndRecordFailure(std::move(shutdown));
                PublishDiagnostics();
                TerminateAfterFatalDiagnostics();
            }
        }
        startupSpan.SetAttribute(
            "result",
            result.code == RenderRuntimeCode::Running ? "running" : "failed");
        return result;
    }

    RenderShutdownResult RenderThreadRuntime::Stop()
    {
        const bool started = m_started.load(std::memory_order_acquire);
        const bool joined = m_joined.load(std::memory_order_acquire);
        if (!started || joined)
        {
            const RenderShutdownResult existing = GetLastShutdownResult();
            if (existing.code != RenderShutdownCode::None)
            {
                return existing;
            }
            const RenderRuntimeResult runtime = GetLastRuntimeResult();
            RenderShutdownResult result = MakeShutdownResult(
                RenderShutdownCode::AlreadyStopped,
                runtime.backend,
                m_lastSubmittedFrameSequence.load(std::memory_order_acquire),
                runtime.surfaceGeneration);
            StoreShutdownResult(result);
            return result;
        }

        const RenderLifecycleState lifecycle =
            m_lifecycle.load(std::memory_order_acquire);
        if (lifecycle != RenderLifecycleState::Failed &&
            lifecycle != RenderLifecycleState::Stopped)
        {
            TransitionTo(RenderLifecycleState::StopRequested,
                         "stop requested");
            const RHIBackendType backend = GetLastRuntimeResult().backend;
            SealPublication();
            const HAL::NativeSurfaceDesc currentSurface =
                GetCurrentSurfaceSnapshot();
            StoreRuntimeResult(MakeRuntimeResult(
                RenderRuntimeCode::StopRequested,
                m_executorKind,
                backend,
                currentSurface.generation));
            m_controlMailbox->RequestStop();
            NotifyExecutor();
        }

        const HAL::NativeSurfaceDesc currentSurface = GetCurrentSurfaceSnapshot();

        const RenderExecutorJoinResult join = m_executor->JoinUntil(
            m_clock->Now() + m_config.shutdownWatchdog);
        if (join.code == RenderExecutorJoinCode::Joined)
        {
            m_joined.store(true, std::memory_order_release);
            return GetLastShutdownResult();
        }

        const RenderShutdownCode code =
            join.code == RenderExecutorJoinCode::TimedOut
                ? RenderShutdownCode::TimedOut
                : RenderShutdownCode::ExecutorJoinFailed;
        const RenderShutdownResult existingShutdown =
            GetLastShutdownResult();
        RenderShutdownResult result = MakeShutdownResult(
            code,
            GetLastRuntimeResult().backend,
            m_lastSubmittedFrameSequence.load(std::memory_order_acquire),
            currentSurface.generation);
        result.message = join.code == RenderExecutorJoinCode::TimedOut
                             ? "Render executor join watchdog expired"
                             : "Render executor rejected join";
        if (existingShutdown.resultClass != RenderResultClass::RuntimeFatal)
        {
            if (join.code == RenderExecutorJoinCode::TimedOut)
            {
                RenderRuntimeResult runtime = MakeRuntimeResult(
                    RenderRuntimeCode::ShutdownTimedOut,
                    m_executorKind,
                    GetLastRuntimeResult().backend,
                    currentSurface.generation);
                runtime.message = result.message;
                (void)TryClaimTerminalResult(runtime);
            }
            else if (GetLastRuntimeResult().resultClass !=
                     RenderResultClass::RuntimeFatal)
            {
                RenderRuntimeResult runtime = MakeRuntimeResult(
                    RenderRuntimeCode::OwnershipViolation,
                    m_executorKind,
                    GetLastRuntimeResult().backend,
                    currentSurface.generation);
                runtime.message = result.message;
                (void)TryClaimTerminalResult(runtime);
            }
            StoreShutdownResultAndRecordFailure(std::move(result));
        }
        TransitionTo(RenderLifecycleState::Failed,
                     "render executor did not join");
        PublishDiagnostics();
        TerminateAfterFatalDiagnostics();
    }

    RenderFramePublishResult RenderThreadRuntime::TryPublishFrameSet(
        std::unique_ptr<const RenderSceneUpdateBatch> sceneUpdate,
        std::unique_ptr<const RenderFramePacketV5> frameV5)
    {
        RenderFramePublishResult result;
        result.sequence = frameV5 != nullptr
                              ? frameV5->GetHeader().sequence
                              : 0;
        result.sceneRevision = sceneUpdate != nullptr
                                   ? sceneUpdate->targetSceneRevision
                                   : frameV5 != nullptr
                                         ? frameV5->GetHeader().requiredSceneRevision
                                         : 0;

        {
            std::lock_guard lock(m_publicationMutex);
            if (IsShuttingDownForPublication())
            {
                result.code = RenderFramePublishCode::ShuttingDown;
            }
            else if (!IsRunningForPublication())
            {
                result.code = RenderFramePublishCode::NotRunning;
            }
            else if (frameV5 == nullptr ||
                     !CompleteRenderFramePacketV5Validator{}(*frameV5))
            {
                result.code = RenderFramePublishCode::InvalidPacket;
            }
            else if ((sceneUpdate != nullptr &&
                      (!sceneUpdate->IsStructurallyValid() ||
                       frameV5->GetHeader().requiredSceneRevision !=
                           sceneUpdate->targetSceneRevision)) ||
                     (sceneUpdate == nullptr &&
                      (frameV5->GetHeader().requiredSceneRevision == 0 ||
                       m_sceneUpdateQueue->GetSnapshot().lastPublishedRevision <
                           frameV5->GetHeader().requiredSceneRevision)))
            {
                result.code = RenderFramePublishCode::InvalidSceneUpdate;
            }
            else if (result.sequence <=
                     m_lastPublishedFrameSequence.load(std::memory_order_acquire))
            {
                result.code = RenderFramePublishCode::OutOfOrder;
            }
            else
            {
                if (m_publicationHook != nullptr)
                {
                    m_publicationHook->BeforeMutation(
                        RenderPublicationPath::Frame);
                }

                const bool hasSceneUpdate = sceneUpdate != nullptr;
                const bool publishesFullReset = hasSceneUpdate && sceneUpdate->fullReset;
                RenderSceneUpdatePublishResult updateResult;
                if (hasSceneUpdate)
                {
                    updateResult =
                        m_sceneUpdateQueue->TryPublish(std::move(sceneUpdate));
                }
                if (!hasSceneUpdate || updateResult.IsAccepted())
                {
                    result.sceneUpdateAccepted = updateResult.IsAccepted();
                    if (publishesFullReset)
                        m_lastPublishedFullResetRevision = result.sceneRevision;
                    const uint64 gap =
                        m_sceneHistoryGapRevision.load(std::memory_order_acquire);
                    result.sceneCheckpointRequested =
                        gap != 0 && m_lastPublishedFullResetRevision <= gap;
                    const auto& header = frameV5->GetHeader();
                    const auto& target = m_pendingResizeSurface ? *m_pendingResizeSurface : m_currentSurface;
                    if (header.surfaceGeneration != target.generation ||
                        header.outputWidth != target.width || header.outputHeight != target.height)
                    {
                        // The sequence is now terminal. Do not evict a compatible
                        // view, even between applying a resize and acquiring it.
                        result.code = RenderFramePublishCode::Accepted;
                        result.viewDiscardedForSurface = true;
                        RecordIncompatibleSurfaceDrop(result.sequence);
                    }
                    else
                    {
                        const RenderFrameMailboxPublishResult v5Result =
                            m_frameMailboxV5->TryPublish(std::move(frameV5));
                        if (v5Result.code == RenderFrameMailboxPublishCode::Accepted)
                        {
                            result.code = RenderFramePublishCode::Accepted;
                        }
                        else if (v5Result.code == RenderFrameMailboxPublishCode::ReplacedOldest)
                        {
                            result.code = RenderFramePublishCode::ReplacedOlder;
                            result.replacedSequence = v5Result.replacedSequence;
                            m_frameReplacementCount.fetch_add(1, std::memory_order_relaxed);
                        }
                        else
                        {
                            result.code = RenderFramePublishCode::InvalidPacket;
                        }
                        if (result.code != RenderFramePublishCode::InvalidPacket &&
                            m_config.captureGraphSetupTiming)
                        {
                            m_latestPublishedAt = std::chrono::steady_clock::now();
                        }
                    }
                    if (result.code != RenderFramePublishCode::InvalidPacket)
                    {
                        m_lastPublishedFrameSequence.store(
                            result.sequence, std::memory_order_release);
                    }
                }
                else if (updateResult.code == RenderSceneUpdatePublishCode::Full)
                {
                    result.code =
                        RenderFramePublishCode::SceneUpdateBackpressure;
                }
                else
                {
                    result.code = RenderFramePublishCode::InvalidSceneUpdate;
                }
            }
        }

        result.resultClass = ClassifyRenderFramePublishCode(result.code);
        if (result.code == RenderFramePublishCode::Accepted ||
            result.code == RenderFramePublishCode::ReplacedOlder)
        {
            NotifyExecutor();
        }
        return result;
    }

    void RenderThreadRuntime::RecordIncompatibleSurfaceDrop(uint64 sequence)
    {
        m_surfaceIncompatibleFrameDropCount.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(m_stateMutex);
        m_diagnosticsState.lastUnpresentedFrameSequence = std::max(
            m_diagnosticsState.lastUnpresentedFrameSequence, sequence);
    }

    RenderResizeResult RenderThreadRuntime::RequestResize(
        const HAL::NativeSurfaceDesc& surface)
    {
        RenderResizeResult result;
        result.generation = surface.generation;
        {
            std::lock_guard lock(m_publicationMutex);
            if (IsShuttingDownForPublication())
            {
                result.code = RenderResizeCode::ShuttingDown;
            }
            else if (!IsRunningForPublication())
            {
                result.code = RenderResizeCode::NotRunning;
            }
            else if (!IsSurfaceValid(surface))
            {
                result.code = RenderResizeCode::InvalidSurface;
                m_resizeRejectedCount.fetch_add(1,
                                                std::memory_order_relaxed);
            }
            else
            {
                if (m_publicationHook != nullptr)
                {
                    m_publicationHook->BeforeMutation(
                        RenderPublicationPath::Resize);
                }
                if (surface.generation <= m_latestResizeGeneration)
                {
                    result.code = RenderResizeCode::StaleGeneration;
                    m_resizeRejectedCount.fetch_add(
                        1, std::memory_order_relaxed);
                }
                else
                {
                    result.replacedGeneration = m_pendingResizeSurface
                        ? m_pendingResizeSurface->generation : 0;
                    const bool published = m_controlMailbox->TryPublishResize(
                        surface.generation, surface);
                    if (!published)
                    {
                        result.code = RenderResizeCode::StaleGeneration;
                        m_resizeRejectedCount.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                    else
                    {
                        m_latestResizeGeneration = surface.generation;
                        m_pendingResizeSurface = surface;
                        m_pendingResizeFrameSequenceCutoff =
                            m_lastPublishedFrameSequence.load(
                                std::memory_order_acquire);
                        if (result.replacedGeneration == 0U)
                        {
                            result.code = RenderResizeCode::Accepted;
                            m_resizeAcceptedCount.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                        else
                        {
                            result.code = RenderResizeCode::CoalescedOlder;
                            m_resizeCoalescedCount.fetch_add(
                                1, std::memory_order_relaxed);
                        }
                    }
                }
            }
        }
        result.resultClass = ClassifyRenderResizeCode(result.code);
        if (result.code == RenderResizeCode::Accepted ||
            result.code == RenderResizeCode::CoalescedOlder)
        {
            NotifyExecutor();
        }
        return result;
    }

    RenderDiagnosticsSnapshot
        RenderThreadRuntime::GetDiagnosticsSnapshot() const
    {
        return m_diagnosticsPublisher.GetSnapshot();
    }

    std::shared_ptr<const RenderDiagnosticsSnapshot>
        RenderThreadRuntime::AcquireDiagnosticsSnapshot() const noexcept
    {
        return m_diagnosticsPublisher.AcquireShared();
    }

    std::shared_ptr<const RenderDiagnosticsSnapshot>
        RenderThreadRuntime::WaitForDiagnosticsChange(
            uint64 observedPublicationSequence,
            std::chrono::steady_clock::time_point deadline) const
    {
        return m_diagnosticsPublisher.WaitForChange(observedPublicationSequence, deadline);
    }

    RenderRuntimeResult RenderThreadRuntime::GetLastRuntimeResult() const
    {
        std::lock_guard lock(m_stateMutex);
        return m_lastRuntimeResult;
    }

    RenderShutdownResult RenderThreadRuntime::GetLastShutdownResult() const
    {
        std::lock_guard lock(m_stateMutex);
        return m_lastShutdownResult;
    }

    bool RenderThreadRuntime::IsReady() const
    {
        std::lock_guard lock(m_publicationMutex);
        if (m_publicationSealed.load(std::memory_order_acquire) ||
            m_lifecycle.load(std::memory_order_acquire) !=
                RenderLifecycleState::Running)
        {
            return false;
        }
        const RenderRuntimeResult result = GetLastRuntimeResult();
        return result.lifecycle == RenderLifecycleState::Running &&
               result.terminalCause == RenderTerminalCause::None &&
               result.teardownMode == RenderTeardownMode::None;
    }

    bool RenderThreadRuntime::RequestCompletionPump() noexcept
    {
        if (!m_completionOnlyDrainActive.load(std::memory_order_acquire))
        {
            if (m_publicationHook != nullptr)
            {
                m_publicationHook->BeforeSeal();
            }
            std::lock_guard lock(m_publicationMutex);
            if (!m_completionOnlyDrainActive.load(
                    std::memory_order_relaxed))
            {
                if (m_publicationSealed.load(std::memory_order_acquire) ||
                    m_lifecycle.load(std::memory_order_acquire) !=
                        RenderLifecycleState::Running)
                {
                    return false;
                }
                const RenderRuntimeResult result = GetLastRuntimeResult();
                if (result.lifecycle != RenderLifecycleState::Running ||
                    result.terminalCause != RenderTerminalCause::None ||
                    result.teardownMode != RenderTeardownMode::None)
                {
                    return false;
                }
                m_completionOnlyDrainActive.store(true,
                                                  std::memory_order_release);
                SealPublicationLocked();
            }
        }
        else if (m_lifecycle.load(std::memory_order_acquire) !=
                 RenderLifecycleState::Running)
        {
            return false;
        }

        Wake();
        return true;
    }

    bool RenderThreadRuntime::RequestCompletionPoll() noexcept
    {
        {
            std::lock_guard lock(m_publicationMutex);
            if (m_publicationSealed.load(std::memory_order_acquire) ||
                m_completionOnlyDrainActive.load(std::memory_order_acquire) ||
                m_lifecycle.load(std::memory_order_acquire) !=
                    RenderLifecycleState::Running)
            {
                return false;
            }
            const RenderRuntimeResult result = GetLastRuntimeResult();
            if (result.lifecycle != RenderLifecycleState::Running ||
                result.terminalCause != RenderTerminalCause::None ||
                result.teardownMode != RenderTeardownMode::None)
            {
                return false;
            }
        }

        // The ordinary pump always polls and retires completion after any
        // queued work.  A wake is therefore sufficient and intentionally
        // preserves all publication paths for a later ECS removal frame.
        Wake();
        return true;
    }

    bool RenderThreadRuntime::RequestGPUSceneCullingQualificationCapture()
        noexcept
    {
        {
            std::lock_guard lock(m_publicationMutex);
            if (m_publicationSealed.load(std::memory_order_acquire) ||
                m_completionOnlyDrainActive.load(std::memory_order_acquire) ||
                m_lifecycle.load(std::memory_order_acquire) !=
                    RenderLifecycleState::Running)
            {
                return false;
            }
            const RenderRuntimeResult result = GetLastRuntimeResult();
            if (result.lifecycle != RenderLifecycleState::Running ||
                result.terminalCause != RenderTerminalCause::None ||
                result.teardownMode != RenderTeardownMode::None)
            {
                return false;
            }

            bool expected = false;
            if (!m_gpuSceneCullingQualificationRequestIssued
                     .compare_exchange_strong(expected,
                                              true,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire))
            {
                return false;
            }
            m_gpuSceneCullingQualificationRequestPending.store(
                true, std::memory_order_release);
        }

        // This explicit request must wake an otherwise idle owner, but does
        // not alter the normal no-request completion/wait behavior.
        Wake();
        return true;
    }

    bool RenderThreadRuntime::RequestDirectOpaqueRasterReadbackQualificationCapture()
        noexcept
    {
        {
            std::lock_guard lock(m_publicationMutex);
            if (m_publicationSealed.load(std::memory_order_acquire) ||
                m_completionOnlyDrainActive.load(std::memory_order_acquire) ||
                m_lifecycle.load(std::memory_order_acquire) !=
                    RenderLifecycleState::Running)
            {
                return false;
            }
            const RenderRuntimeResult result = GetLastRuntimeResult();
            if (result.lifecycle != RenderLifecycleState::Running ||
                result.terminalCause != RenderTerminalCause::None ||
                result.teardownMode != RenderTeardownMode::None)
            {
                return false;
            }

            bool expected = false;
            if (!m_directOpaqueRasterReadbackQualificationRequestIssued
                     .compare_exchange_strong(expected,
                                              true,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire))
            {
                return false;
            }
            m_directOpaqueRasterReadbackQualificationRequestPending.store(
                true, std::memory_order_release);
        }
        Wake();
        return true;
    }

    bool RenderThreadRuntime::RequestQualificationCaptureBundle() noexcept
    {
        {
            std::lock_guard lock(m_publicationMutex);
            if (m_publicationSealed.load(std::memory_order_acquire) ||
                m_completionOnlyDrainActive.load(std::memory_order_acquire) ||
                m_lifecycle.load(std::memory_order_acquire) !=
                    RenderLifecycleState::Running)
            {
                return false;
            }
            const RenderRuntimeResult result = GetLastRuntimeResult();
            if (result.lifecycle != RenderLifecycleState::Running ||
                result.terminalCause != RenderTerminalCause::None ||
                result.teardownMode != RenderTeardownMode::None)
            {
                return false;
            }

            bool expected = false;
            if (!m_qualificationCaptureBundleRequestIssued
                     .compare_exchange_strong(expected,
                                              true,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire))
            {
                return false;
            }
            m_qualificationCaptureBundleRequestPending.store(
                true, std::memory_order_release);
        }
        Wake();
        return true;
    }

    bool RenderThreadRuntime::RequestRenderQualityPerformanceSession() noexcept
    {
        {
            std::lock_guard lock(m_publicationMutex);
            if (m_publicationSealed.load(std::memory_order_acquire) ||
                m_completionOnlyDrainActive.load(std::memory_order_acquire) ||
                m_lifecycle.load(std::memory_order_acquire) !=
                    RenderLifecycleState::Running)
            {
                return false;
            }
            const RenderRuntimeResult result = GetLastRuntimeResult();
            if (result.lifecycle != RenderLifecycleState::Running ||
                result.terminalCause != RenderTerminalCause::None ||
                result.teardownMode != RenderTeardownMode::None)
            {
                return false;
            }

            bool expected = false;
            if (!m_qualityPerformanceRequestIssued.compare_exchange_strong(
                    expected,
                    true,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire))
            {
                return false;
            }
            m_qualityPerformanceRequestPending.store(
                true, std::memory_order_release);
        }
        Wake();
        return true;
    }

    bool RenderThreadRuntime::RequestExposureQualificationProbe() noexcept
    {
        {
            std::lock_guard lock(m_publicationMutex);
            if (m_publicationSealed.load(std::memory_order_acquire) ||
                m_completionOnlyDrainActive.load(std::memory_order_acquire) ||
                m_lifecycle.load(std::memory_order_acquire) !=
                    RenderLifecycleState::Running)
            {
                return false;
            }
            const RenderRuntimeResult result = GetLastRuntimeResult();
            if (result.lifecycle != RenderLifecycleState::Running ||
                result.terminalCause != RenderTerminalCause::None ||
                result.teardownMode != RenderTeardownMode::None)
            {
                return false;
            }

            bool expected = false;
            if (!m_exposureQualificationProbeRequestIssued
                     .compare_exchange_strong(expected,
                                              true,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire))
            {
                return false;
            }
            m_exposureQualificationProbeRequestPending.store(
                true, std::memory_order_release);
        }

        // This explicit request only publishes work for the Render owner. It
        // never maps the exposure state or fabricates completion on Update.
        Wake();
        return true;
    }

    bool RenderThreadRuntime::RequestAmbientOcclusionQualificationProbe()
        noexcept
    {
        {
            std::lock_guard lock(m_publicationMutex);
            if (m_publicationSealed.load(std::memory_order_acquire) ||
                m_completionOnlyDrainActive.load(std::memory_order_acquire) ||
                m_lifecycle.load(std::memory_order_acquire) !=
                    RenderLifecycleState::Running)
            {
                return false;
            }
            const RenderRuntimeResult result = GetLastRuntimeResult();
            if (result.lifecycle != RenderLifecycleState::Running ||
                result.terminalCause != RenderTerminalCause::None ||
                result.teardownMode != RenderTeardownMode::None)
            {
                return false;
            }

            bool expected = false;
            if (!m_ambientOcclusionQualificationProbeRequestIssued
                     .compare_exchange_strong(expected,
                                              true,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire))
            {
                return false;
            }
            m_ambientOcclusionQualificationProbeRequestPending.store(
                true, std::memory_order_release);
        }

        Wake();
        return true;
    }

    bool RenderThreadRuntime::RequestToonOutlineQualificationProbe() noexcept
    {
        {
            std::lock_guard lock(m_publicationMutex);
            if (m_publicationSealed.load(std::memory_order_acquire) ||
                m_completionOnlyDrainActive.load(std::memory_order_acquire) ||
                m_lifecycle.load(std::memory_order_acquire) !=
                    RenderLifecycleState::Running)
            {
                return false;
            }
            const RenderRuntimeResult result = GetLastRuntimeResult();
            if (result.lifecycle != RenderLifecycleState::Running ||
                result.terminalCause != RenderTerminalCause::None ||
                result.teardownMode != RenderTeardownMode::None)
            {
                return false;
            }

            bool expected = false;
            if (!m_toonOutlineQualificationProbeRequestIssued
                     .compare_exchange_strong(expected,
                                              true,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire))
            {
                return false;
            }
            m_toonOutlineQualificationProbePublishedBaseline =
                m_lastPublishedFrameSequence.load(std::memory_order_acquire);
            m_toonOutlineQualificationProbeRequestPending.store(
                true, std::memory_order_release);
            m_toonOutlineQualificationProbeRequestState.store(
                RenderToonOutlineQualificationRequestState::PendingRenderOwnerAdmission,
                std::memory_order_release);
        }

        Wake();
        return true;
    }

    bool RenderThreadRuntime::RequestHiZReflectionQualificationProbe() noexcept
    {
        {
            std::lock_guard lock(m_publicationMutex);
            if (m_publicationSealed.load(std::memory_order_acquire) ||
                m_completionOnlyDrainActive.load(std::memory_order_acquire) ||
                m_lifecycle.load(std::memory_order_acquire) !=
                    RenderLifecycleState::Running)
            {
                return false;
            }
            const RenderRuntimeResult result = GetLastRuntimeResult();
            if (result.lifecycle != RenderLifecycleState::Running ||
                result.terminalCause != RenderTerminalCause::None ||
                result.teardownMode != RenderTeardownMode::None)
            {
                return false;
            }

            bool expected = false;
            if (!m_hiZReflectionQualificationProbeRequestIssued
                     .compare_exchange_strong(expected,
                                              true,
                                              std::memory_order_acq_rel,
                                              std::memory_order_acquire))
            {
                return false;
            }
            m_hiZReflectionQualificationProbePublishedBaseline =
                m_lastPublishedFrameSequence.load(std::memory_order_acquire);
            m_hiZReflectionQualificationProbeTargetFrameSequence.store(
                0, std::memory_order_release);
            m_hiZReflectionQualificationProbeRequestPending.store(
                true, std::memory_order_release);
            m_hiZReflectionQualificationProbeRequestState.store(
                RenderHiZReflectionQualificationRequestState::
                    PendingRenderOwnerAdmission,
                std::memory_order_release);
        }

        Wake();
        return true;
    }

    RenderToonOutlineQualificationRequestResult
    RenderThreadRuntime::GetToonOutlineQualificationProbeRequestResult() const
        noexcept
    {
        const RenderToonOutlineQualificationRequestState state =
            m_toonOutlineQualificationProbeRequestState.load(
                std::memory_order_acquire);
        return {
            .state = state,
            .diagnostic = GetToonOutlineQualificationRequestDiagnostic(state)
        };
    }

    RenderHiZReflectionQualificationRequestResult
    RenderThreadRuntime::GetHiZReflectionQualificationProbeRequestResult() const
        noexcept
    {
        const RenderHiZReflectionQualificationRequestState state =
            m_hiZReflectionQualificationProbeRequestState.load(
                std::memory_order_acquire);
        return {
            .state = state,
            .targetFrameSequence =
                m_hiZReflectionQualificationProbeTargetFrameSequence.load(
                    std::memory_order_acquire),
            .diagnostic =
                GetHiZReflectionQualificationRequestDiagnostic(state)
        };
    }

    RenderResourceReserveResult RenderThreadRuntime::ReserveResource(
        AssetId assetId,
        RenderResourceKind kind) noexcept
    {
        std::lock_guard lock(m_publicationMutex);
        if (m_publicationSealed.load(std::memory_order_acquire))
        {
            RenderResourceReserveResult result;
            result.code = RenderResourceReserveCode::ShuttingDown;
            return result;
        }
        return m_resourceGateway != nullptr
                   ? m_resourceGateway->ReserveResource(assetId, kind)
                   : RenderResourceReserveResult{};
    }

    RenderUploadEnqueueResult RenderThreadRuntime::TryEnqueueUpload(
        const ResourceUploadRequestRef& request) noexcept
    {
        {
            std::lock_guard lock(m_publicationMutex);
            if (m_publicationSealed.load(std::memory_order_acquire))
            {
                return RenderUploadEnqueueResult{
                    RenderUploadEnqueueCode::ShuttingDown};
            }
            if (m_resourceGateway == nullptr)
            {
                return {};
            }
            const RenderGatewayUploadEnqueueResult observed =
                m_resourceGateway->TryEnqueueUploadObserved(request);
            const RenderUploadEnqueueResult result = observed.result;
            if (result.code == RenderUploadEnqueueCode::Accepted)
            {
                m_uploadAcceptedCount.fetch_add(
                    1, std::memory_order_relaxed);
            }
            else if (result.code ==
                         RenderUploadEnqueueCode::QueueFullByCount ||
                     result.code ==
                         RenderUploadEnqueueCode::QueueFullByBytes)
            {
                m_uploadPressureCount.fetch_add(
                    1, std::memory_order_relaxed);
            }
            if (result.code != RenderUploadEnqueueCode::Accepted)
            {
                return result;
            }
        }
        NotifyExecutor();
        return RenderUploadEnqueueResult{RenderUploadEnqueueCode::Accepted};
    }

    RenderReleaseResult RenderThreadRuntime::RequestRelease(
        RenderResourceHandle handle) noexcept
    {
        {
            std::lock_guard lock(m_publicationMutex);
            if (m_publicationSealed.load(std::memory_order_acquire))
            {
                return RenderReleaseResult{
                    RenderReleaseCode::ShuttingDown};
            }
            if (m_resourceGateway == nullptr)
            {
                return {};
            }
            const RenderGatewayReleaseResult observed =
                m_resourceGateway->RequestReleaseObserved(handle);
            const RenderReleaseResult result = observed.result;
            if (result.code == RenderReleaseCode::Accepted)
            {
                m_releaseAcceptedCount.fetch_add(
                    1, std::memory_order_relaxed);
            }
            else if (result.code == RenderReleaseCode::StaleGeneration)
            {
                m_releaseStaleCount.fetch_add(
                    1, std::memory_order_relaxed);
            }
            if (result.code != RenderReleaseCode::Accepted)
            {
                return result;
            }
        }
        NotifyExecutor();
        return RenderReleaseResult{RenderReleaseCode::Accepted};
    }

    RenderResourceStatus RenderThreadRuntime::QueryResourceStatus(
        RenderResourceHandle handle) const noexcept
    {
        return m_resourceGateway != nullptr
                   ? m_resourceGateway->QueryResourceStatus(handle)
                   : RenderResourceStatus{};
    }

    bool RenderThreadRuntime::IsAvailableForRendering(
        RenderResourceHandle handle) const noexcept
    {
        return m_resourceGateway != nullptr &&
               m_resourceGateway->IsAvailableForRendering(handle);
    }

    bool RenderThreadRuntime::ProcessUploadsOnRenderThread()
    {
        const auto& limits = m_config.iterationBudgets;
        const auto deadline = m_clock->Now() + limits.uploadTime;
        uint64 remaining = limits.uploadBytes;
        uint32 count = 0;
        while (count < limits.uploadRequestCount && remaining != 0U &&
               m_clock->Now() < deadline && !m_consumer->HasRetirementFailure())
        {
            if (m_controlMailbox->IsStopRequested() ||
                m_completionOnlyDrainActive.load(std::memory_order_acquire))
            {
                break;
            }
            std::optional<RenderUploadAdmission> admission;
            {
                // Only this owner removes uploads. Producers can append while
                // preparation runs, but cannot move or replace the head.
                const auto head = m_resourceGateway->PeekUpload();
                if (!head)
                    break;
                const uint64 bytes = head->GetDerivedPayloadBytes();
                if (count != 0U && bytes > remaining)
                    break;
                // A large first request owns this iteration to avoid starvation.
                remaining = bytes >= remaining ? 0U : remaining - bytes;
                if (m_config.workBudget.has_value())
                {
                    const auto status = m_resourceGateway->GetStatusTable().Query(
                        head->GetHandle());
                    const auto expected = head->GetOperation() ==
                            RenderResourceContentOperation::Replace
                        ? RenderResourcePublicState::ReplacementQueued
                        : RenderResourcePublicState::UploadQueued;
                    if (status.code == RenderResourceStatusCode::Current &&
                        status.state == expected)
                    {
                        admission.emplace(m_consumer->PrepareUpload(*head));
                        if (admission->result == RenderBudgetResult::Busy)
                            break;
                    }
                    else
                    {
                        // A released generation must not wait for a budget.
                        admission.emplace().result = RenderBudgetResult::Stale;
                    }
                    if (m_controlMailbox->IsStopRequested() ||
                        m_completionOnlyDrainActive.load(std::memory_order_acquire))
                    {
                        break;
                    }
                }
            }
            // Drop the peek reference before terminal status publication.
            auto request = m_resourceGateway->TryDequeueUpload();
            if (admission)
                m_consumer->ProcessBudgetedUpload(std::move(request), std::move(*admission));
            else
                m_consumer->ProcessUpload(std::move(request));
            ++count;
        }
        return count != 0U;
    }

    RenderPumpDecision RenderThreadRuntime::PumpOnce() noexcept
    {
        try
        {
            m_wakePending.store(false, std::memory_order_release);
            m_pumpIterationCount.fetch_add(1, std::memory_order_relaxed);

            if (!m_startupAttempted.exchange(true,
                                             std::memory_order_acq_rel))
            {
                return InitializeOnRenderThread();
            }
            if (m_ownerFatalPending.exchange(false,
                                             std::memory_order_acq_rel))
            {
                return FailOnRenderThread(GetLastRuntimeResult());
            }
            const RenderLifecycleState lifecycle =
                m_lifecycle.load(std::memory_order_acquire);
            if (m_controlMailbox->IsStopRequested() ||
                lifecycle == RenderLifecycleState::StopRequested ||
                lifecycle == RenderLifecycleState::Draining)
            {
                return StopOnRenderThread();
            }
            if (lifecycle != RenderLifecycleState::Running)
            {
                return RenderPumpDecision::Stop;
            }
            if (m_renderThreadGuard.ValidateCurrentThread() !=
                RenderThreadGuardCode::Owner)
            {
                RenderRuntimeResult result = MakeRuntimeResult(
                    RenderRuntimeCode::OwnershipViolation,
                    m_executorKind,
                    GetLastRuntimeResult().backend,
                    GetCurrentSurfaceSnapshot().generation);
                result.message = "Render pump executed on a non-owner thread";
                return FailOnRenderThread(std::move(result));
            }

            RenderRuntimeResult health =
                QueryConsumerRuntimeStatusOnRenderThread();
            if (health.code != RenderRuntimeCode::Running)
            {
                return FailOnRenderThread(std::move(health));
            }

            if (m_completionOnlyDrainActive.load(std::memory_order_acquire))
            {
                m_consumer->PollCompletion();
                m_consumer->RetireCompleted();
                m_gpuCompletedSceneRevision.store(
                    m_consumer->ResolveGpuCompletedSceneRevision(m_renderSceneDatabase.GetRevision()),
                    std::memory_order_release);
                {
                    std::lock_guard lock(m_stateMutex);
                    m_consumer->PopulateCompletionDiagnostics(
                        m_diagnosticsState);
                }
                RetireQualificationCaptureBundleRequestOnRenderThread();
                health = QueryConsumerRuntimeStatusOnRenderThread();
                if (health.code != RenderRuntimeCode::Running)
                {
                    return FailOnRenderThread(std::move(health));
                }
                PublishDiagnostics();
                return RenderPumpDecision::Idle;
            }

            bool progressed = false;
            if (m_gpuSceneCullingQualificationRequestPending.exchange(
                    false, std::memory_order_acq_rel))
            {
                // The consumer owns SceneRenderer and executes this arm on
                // the Render owner before it can record the next frame's
                // GPUScene finalize pass. Rejection is intentionally
                // fail-closed at the explicit qualification caller: no
                // fallback capture or synchronous readback is attempted.
                static_cast<void>(
                    m_consumer->RequestGPUSceneCullingQualificationCapture());
                progressed = true;
            }
            if (m_directOpaqueRasterReadbackQualificationRequestPending.exchange(
                    false, std::memory_order_acq_rel))
            {
                static_cast<void>(m_consumer
                    ->RequestDirectOpaqueRasterReadbackQualificationCapture());
                progressed = true;
            }
            if (ConsumeQualificationCaptureBundleRequestOnRenderThread())
            {
                progressed = true;
            }
            if (m_qualityPerformanceRequestPending.exchange(
                    false, std::memory_order_acq_rel))
            {
                if (!m_consumer->RequestRenderQualityPerformanceSession())
                {
                    m_consumer->RejectRenderQualityPerformanceSessionAdmission(
                        "RenderThreadRuntime could not arm the requested GFX24 performance session.");
                }
                progressed = true;
            }
            if (m_exposureQualificationProbeRequestPending.exchange(
                    false, std::memory_order_acq_rel))
            {
                // Exposure probes are armed only by the Render owner. The
                // request never implies a readback or completed evidence.
                static_cast<void>(
                    m_consumer->RequestExposureQualificationProbe());
                progressed = true;
            }
            if (m_ambientOcclusionQualificationProbeRequestPending.exchange(
                    false, std::memory_order_acq_rel))
            {
                static_cast<void>(
                    m_consumer->RequestAmbientOcclusionQualificationProbe());
                progressed = true;
            }
            BasicRenderControlBatch<HAL::NativeSurfaceDesc,
                                    HAL::NativeSurfaceDesc>
                controls;
            {
                std::lock_guard lock(m_publicationMutex);
                controls = m_controlMailbox->AcquireLatest();
                if (controls.resize.has_value())
                {
                    m_pendingSurfaceApplication = PendingSurfaceApplication{
                        .surface = controls.resize->value,
                        .frameSequenceCutoff = m_pendingResizeFrameSequenceCutoff};
                }
            }
            if (controls.stopRequested)
            {
                return StopOnRenderThread();
            }
            if (m_pendingSurfaceApplication &&
                std::chrono::steady_clock::now() >= m_pendingSurfaceApplication->retryAt)
            {
                auto& pending = *m_pendingSurfaceApplication;
                const auto& surface = pending.surface;
                RenderRuntimeResult surfaceResult = NormalizeRuntimeResult(
                    m_consumer->ApplySurface(surface),
                    m_executorKind,
                    GetLastRuntimeResult().backend,
                    surface.generation);
                if (surfaceResult.code == RenderRuntimeCode::SurfaceNotReady)
                {
                    pending.retryAt = std::chrono::steady_clock::now() +
                        RVX_RENDER_SURFACE_RETRY_INTERVAL;
                }
                else
                {
                    if (surfaceResult.code != RenderRuntimeCode::Running)
                    {
                        return FailOnRenderThread(std::move(surfaceResult));
                    }
                    health = QueryConsumerRuntimeStatusOnRenderThread();
                    if (health.code != RenderRuntimeCode::Running)
                    {
                        return FailOnRenderThread(std::move(health));
                    }
                    {
                        std::lock_guard lock(m_publicationMutex);
                        m_currentSurface = surface;
                        // A newer request may have arrived during the native
                        // call. Its pending marker and cutoff still gate frames.
                        if (m_pendingResizeSurface &&
                            m_pendingResizeSurface->generation == surface.generation)
                        {
                            m_pendingResizeSurface.reset();
                            m_pendingResizeFrameSequenceCutoff = 0;
                        }
                    }
                    m_surfaceFrameSequenceCutoff = std::max(
                        m_surfaceFrameSequenceCutoff, pending.frameSequenceCutoff);
                    m_pendingSurfaceApplication.reset();
                    if (m_pendingFrameV5 != nullptr &&
                        m_pendingFrameV5->GetHeader().sequence <=
                            m_surfaceFrameSequenceCutoff)
                    {
                        RecordIncompatibleSurfaceDrop(
                            m_pendingFrameV5->GetHeader().sequence);
                        m_pendingFrameV5.reset();
                    }
                    progressed = true;
                }
            }

            bool sceneUpdatesValid = !m_sceneCheckpointRequired;
            // The reliable FIFO can refill while the render thread is applying
            // updates. Yield to frames, uploads and completion polling after
            // at most one queue capacity, even under continuous publication.
            for (uint32 count = 0; count < m_config.transports.sceneUpdateCapacity; ++count)
            {
                auto update = m_sceneUpdateQueue->AcquireNext();
                if (!update)
                    break;
                if (m_frameAcquireHook != nullptr)
                    m_frameAcquireHook->AfterSceneUpdateAcquired(update->targetSceneRevision);
                progressed = true;
                if (m_sceneCheckpointRequired && !update->fullReset)
                {
                    sceneUpdatesValid = false;
                    continue;
                }
                const RenderSceneUpdateApplyResult apply =
                    m_renderSceneDatabase.Apply(*update);
                if (!apply.IsApplied())
                {
                    // Queue admission does not establish database validity.
                    // Supersede even an already published, but rejected, reset.
                    m_sceneHistoryGapRevision.store(
                        update->targetSceneRevision, std::memory_order_release);
                    m_sceneCheckpointRequired = true;
                    sceneUpdatesValid = false;
                    RenderRuntimeResult updateFailure = MakeRuntimeResult(
                        RenderRuntimeCode::RenderGraphValidationFailed,
                        m_executorKind,
                        GetLastRuntimeResult().backend,
                        GetCurrentSurfaceSnapshot().generation);
                    updateFailure.message =
                        "persistent RenderScene rejected an update batch; FullReset required";
                    StoreRuntimeResult(updateFailure);
                    RecordFailure(updateFailure);
                    continue;
                }
                if (m_frameAcquireHook != nullptr)
                    m_frameAcquireHook->AfterSceneUpdateApplied(apply.acceptedRevision);
                // A missing journal prefix only invalidates presentation
                // evidence. Continue to apply and display reliable deltas.
                m_sceneHistoryGapRevision.store(
                    m_renderSceneDatabase.GetChangeHistoryGapRevision(),
                    std::memory_order_release);
                if (update->fullReset)
                {
                    m_sceneCheckpointRequired = false;
                    sceneUpdatesValid = true;
                }
            }

            // The pump-start exchange above is only an opportunistic fast
            // path. Serialize a second request handoff with frame publication
            // and AcquireLatest so a request that arrives after that first
            // exchange, but before this target frame is acquired, still arms
            // this exact frame rather than leaking into the next one.
            if (m_frameAcquireHook != nullptr)
            {
                m_frameAcquireHook->BeforeFrameAcquire();
            }
            bool qualificationRequestBeforeFrameAcquire = false;
            RenderFrameAcquireResultV5 acquiredFrameV5;
            FrameHandoff acquiredHandoff{};
            {
                std::lock_guard lock(m_publicationMutex);
                qualificationRequestBeforeFrameAcquire =
                    m_gpuSceneCullingQualificationRequestPending.exchange(
                        false, std::memory_order_acq_rel);
                // A pending surface holds the latest view in the mailbox.
                if (!m_pendingResizeSurface)
                {
                    acquiredFrameV5 = m_frameMailboxV5->AcquireLatest();
                    if (m_config.captureGraphSetupTiming && acquiredFrameV5.packet)
                        acquiredHandoff = {m_latestPublishedAt, std::chrono::steady_clock::now()};
                }
            }
            if (qualificationRequestBeforeFrameAcquire)
            {
                // The target packet is now owned by this Render pump, and the
                // consumer arm occurs before it can reach ConsumeFrameV5.
                static_cast<void>(
                    m_consumer->RequestGPUSceneCullingQualificationCapture());
                progressed = true;
            }
            bool directReadbackRequestBeforeFrameAcquire = false;
            {
                std::lock_guard lock(m_publicationMutex);
                directReadbackRequestBeforeFrameAcquire =
                    m_directOpaqueRasterReadbackQualificationRequestPending.exchange(
                        false, std::memory_order_acq_rel);
            }
            if (directReadbackRequestBeforeFrameAcquire)
            {
                static_cast<void>(m_consumer
                    ->RequestDirectOpaqueRasterReadbackQualificationCapture());
                progressed = true;
            }
            if (ConsumeQualificationCaptureBundleRequestOnRenderThread())
            {
                progressed = true;
            }
            bool qualityPerformanceRequestBeforeFrameAcquire = false;
            {
                std::lock_guard lock(m_publicationMutex);
                qualityPerformanceRequestBeforeFrameAcquire =
                    m_qualityPerformanceRequestPending.exchange(
                        false, std::memory_order_acq_rel);
            }
            if (qualityPerformanceRequestBeforeFrameAcquire)
            {
                if (!m_consumer->RequestRenderQualityPerformanceSession())
                {
                    m_consumer->RejectRenderQualityPerformanceSessionAdmission(
                        "RenderThreadRuntime could not arm the requested GFX24 performance session before frame acquisition.");
                }
                progressed = true;
            }
            bool exposureProbeRequestBeforeFrameAcquire = false;
            {
                std::lock_guard lock(m_publicationMutex);
                exposureProbeRequestBeforeFrameAcquire =
                    m_exposureQualificationProbeRequestPending.exchange(
                        false, std::memory_order_acq_rel);
            }
            if (exposureProbeRequestBeforeFrameAcquire)
            {
                static_cast<void>(
                    m_consumer->RequestExposureQualificationProbe());
                progressed = true;
            }
            bool ambientOcclusionProbeRequestBeforeFrameAcquire = false;
            {
                std::lock_guard lock(m_publicationMutex);
                ambientOcclusionProbeRequestBeforeFrameAcquire =
                    m_ambientOcclusionQualificationProbeRequestPending.exchange(
                        false, std::memory_order_acq_rel);
            }
            if (ambientOcclusionProbeRequestBeforeFrameAcquire)
            {
                static_cast<void>(
                    m_consumer->RequestAmbientOcclusionQualificationProbe());
                progressed = true;
            }
            if (acquiredFrameV5.packet != nullptr)
            {
                m_frameReplacementCount.fetch_add(
                    acquiredFrameV5.discardedCount,
                    std::memory_order_relaxed);
                const auto& header = acquiredFrameV5.packet->GetHeader();
                // The surface is only applied by this render owner. A high
                // sequence alone does not make a late old-generation view safe.
                if (header.sequence <= m_surfaceFrameSequenceCutoff ||
                    header.surfaceGeneration != m_currentSurface.generation ||
                    header.outputWidth != m_currentSurface.width ||
                    header.outputHeight != m_currentSurface.height)
                {
                    RecordIncompatibleSurfaceDrop(header.sequence);
                }
                else if (m_pendingFrameV5 == nullptr ||
                         acquiredFrameV5.packet->GetHeader().sequence >
                             m_pendingFrameV5->GetHeader().sequence)
                {
                    m_pendingFrameV5 = std::move(acquiredFrameV5.packet);
                    if (m_config.captureGraphSetupTiming)
                        m_pendingHandoff = acquiredHandoff;
                }
                // A dropped view is terminal for exact waiters. Do not skip
                // over a compatible carry still awaiting its scene revision.
                const uint64 acquiredSequence = m_pendingFrameV5 != nullptr
                    ? m_pendingFrameV5->GetHeader().sequence
                    : header.sequence;
                m_lastAcquiredFrameSequence.store(
                    acquiredSequence, std::memory_order_release);
                progressed = true;
            }

            const auto releaseDeadline =
                m_clock->Now() +
                m_config.iterationBudgets.releaseTime;
            for (uint32 count = 0;
                 count < m_config.iterationBudgets.releaseCount &&
                 m_clock->Now() < releaseDeadline;
                 ++count)
            {
                const RenderResourceHandle handle =
                    m_resourceGateway->TryDequeueRelease();
                if (!handle.IsValid())
                {
                    break;
                }
                m_consumer->ProcessRelease(handle);
                m_releaseDequeuedCount.fetch_add(
                    1, std::memory_order_relaxed);
                progressed = true;
                if (m_consumer->HasRetirementFailure())
                    break;
            }

            if (ProcessUploadsOnRenderThread())
                progressed = true;

            health = QueryConsumerRuntimeStatusOnRenderThread();
            if (health.code != RenderRuntimeCode::Running)
            {
                return FailOnRenderThread(std::move(health));
            }

            bool canConsumePendingFrame = false;
            if (m_pendingFrameV5 != nullptr)
            {
                // This also gates carries. A new resize can arrive during
                // release or upload processing after the mailbox acquisition.
                std::lock_guard lock(m_publicationMutex);
                canConsumePendingFrame = !m_pendingResizeSurface &&
                    !m_controlMailbox->IsStopRequested();
            }
            if (canConsumePendingFrame)
            {
                // A carry from a previous pump can become consumable without
                // a new mailbox acquisition. Give the owner one final ordered
                // handoff before consuming it so a request accepted during
                // this pump remains attached to this exact carried frame.
                bool qualificationRequestBeforeFrameConsume = false;
                {
                    std::lock_guard lock(m_publicationMutex);
                    qualificationRequestBeforeFrameConsume =
                        m_gpuSceneCullingQualificationRequestPending.exchange(
                            false, std::memory_order_acq_rel);
                }
                if (qualificationRequestBeforeFrameConsume)
                {
                    static_cast<void>(
                        m_consumer->RequestGPUSceneCullingQualificationCapture());
                    progressed = true;
                }
                bool directReadbackRequestBeforeFrameConsume = false;
                {
                    std::lock_guard lock(m_publicationMutex);
                    directReadbackRequestBeforeFrameConsume =
                        m_directOpaqueRasterReadbackQualificationRequestPending.exchange(
                            false, std::memory_order_acq_rel);
                }
                if (directReadbackRequestBeforeFrameConsume)
                {
                    static_cast<void>(m_consumer
                        ->RequestDirectOpaqueRasterReadbackQualificationCapture());
                    progressed = true;
                }
                if (ConsumeQualificationCaptureBundleRequestOnRenderThread())
                {
                    progressed = true;
                }
                bool qualityPerformanceRequestBeforeFrameConsume = false;
                {
                    std::lock_guard lock(m_publicationMutex);
                    qualityPerformanceRequestBeforeFrameConsume =
                        m_qualityPerformanceRequestPending.exchange(
                            false, std::memory_order_acq_rel);
                }
                if (qualityPerformanceRequestBeforeFrameConsume)
                {
                    if (!m_consumer->RequestRenderQualityPerformanceSession())
                    {
                        m_consumer->RejectRenderQualityPerformanceSessionAdmission(
                            "RenderThreadRuntime could not arm the requested GFX24 performance session before frame consumption.");
                    }
                    progressed = true;
                }
                bool exposureProbeRequestBeforeFrameConsume = false;
                {
                    std::lock_guard lock(m_publicationMutex);
                    exposureProbeRequestBeforeFrameConsume =
                        m_exposureQualificationProbeRequestPending.exchange(
                            false, std::memory_order_acq_rel);
                }
                if (exposureProbeRequestBeforeFrameConsume)
                {
                    static_cast<void>(
                        m_consumer->RequestExposureQualificationProbe());
                    progressed = true;
                }
                bool ambientOcclusionProbeRequestBeforeFrameConsume = false;
                {
                    std::lock_guard lock(m_publicationMutex);
                    ambientOcclusionProbeRequestBeforeFrameConsume =
                        m_ambientOcclusionQualificationProbeRequestPending.exchange(
                            false, std::memory_order_acq_rel);
                }
                if (ambientOcclusionProbeRequestBeforeFrameConsume)
                {
                    static_cast<void>(
                        m_consumer->RequestAmbientOcclusionQualificationProbe());
                    progressed = true;
                }
                const uint64 requiredRevision =
                    m_pendingFrameV5->GetHeader().requiredSceneRevision;
                if (sceneUpdatesValid && !m_sceneCheckpointRequired &&
                    m_renderSceneDatabase.GetRevision() >= requiredRevision)
                {
                    const uint64 sequence =
                        m_pendingFrameV5->GetHeader().sequence;
                    bool toonOutlineProbeRequestForFrame = false;
                    {
                        std::lock_guard lock(m_publicationMutex);
                        if (sequence >
                                m_toonOutlineQualificationProbePublishedBaseline &&
                            m_toonOutlineQualificationProbeRequestPending.load(
                                std::memory_order_acquire))
                        {
                            toonOutlineProbeRequestForFrame =
                                m_toonOutlineQualificationProbeRequestPending
                                    .exchange(false,
                                              std::memory_order_acq_rel);
                        }
                    }
                    if (toonOutlineProbeRequestForFrame)
                    {
                        ResolveToonOutlineQualificationProbeRequestOnRenderThread();
                        progressed = true;
                    }
                    bool hiZReflectionProbeRequestForFrame = false;
                    {
                        std::lock_guard lock(m_publicationMutex);
                        if (sequence >
                                m_hiZReflectionQualificationProbePublishedBaseline &&
                            m_hiZReflectionQualificationProbeRequestPending.load(
                                std::memory_order_acquire))
                        {
                            hiZReflectionProbeRequestForFrame =
                                m_hiZReflectionQualificationProbeRequestPending
                                    .exchange(false,
                                              std::memory_order_acq_rel);
                        }
                    }
                    if (hiZReflectionProbeRequestForFrame)
                    {
                        ResolveHiZReflectionQualificationProbeRequestOnRenderThread(
                            sequence);
                        progressed = true;
                    }
                    const auto consumeStart = std::chrono::steady_clock::now();
                    RenderRuntimeResult frameResult =
                        m_consumer->ConsumeFrameV5(
                            *m_pendingFrameV5,
                            m_renderSceneDatabase);
                    const auto consumeEnd = std::chrono::steady_clock::now();
                    frameResult = NormalizeRuntimeResult(
                        std::move(frameResult),
                        m_executorKind,
                        GetLastRuntimeResult().backend,
                        GetCurrentSurfaceSnapshot().generation);
                    frameResult.frameSequence = sequence;
                    const bool frameConsumed =
                        frameResult.code == RenderRuntimeCode::Running;
                    const uint64 appliedSceneRevision =
                        m_renderSceneDatabase.GetRevision();
                    if (frameResult.submissionNotPresented ||
                        frameResult.code == RenderRuntimeCode::SurfaceNotReady)
                    {
                        std::lock_guard lock(m_stateMutex);
                        m_diagnosticsState.lastUnpresentedFrameSequence = std::max(
                            m_diagnosticsState.lastUnpresentedFrameSequence, sequence);
                    }
                    if (frameConsumed || frameResult.submissionNotPresented)
                    {
                        m_lastAppliedFrameSequence.store(
                            sequence, std::memory_order_release);
                        m_lastSubmittedFrameSequence.store(
                            sequence, std::memory_order_release);
                    }
                    if (frameConsumed && !frameResult.submissionNotPresented)
                    {
                        bool sceneReceiptConfirmed = false;
                        const uint32 objectCount = static_cast<uint32>(
                            m_renderSceneDatabase.GetPrimitiveCount());
                        const uint32 lightCount = static_cast<uint32>(
                            m_renderSceneDatabase.GetLightCount());
                        {
                            std::lock_guard lock(m_stateMutex);
                            // Frame-feature diagnostics describe the last
                            // successfully consumed and presented frame.  A
                            // rejected attempt is retained by lastFailure and
                            // must not overwrite that completed-frame value
                            // snapshot with mixed sequence/provenance.
                            m_consumer->PopulateDiagnostics(m_diagnosticsState);
                            // A submission can outlive a rejected Present. Keep the
                            // journal until this owner confirms the actual applied
                            // revision, even when the packet required an older one.
                            const auto& receipt =
                                m_diagnosticsState.mutationEvidence.presentedScene;
                            sceneReceiptConfirmed =
                                receipt.IsValid() &&
                                receipt.completedPresentedFrameSequence == sequence &&
                                receipt.databaseInstanceId ==
                                    m_renderSceneDatabase.GetInstanceId() &&
                                receipt.requiredSceneRevision == requiredRevision &&
                                receipt.appliedSceneRevision == appliedSceneRevision;
                            RenderCpuFrameTimingDiagnostics& cpuTiming =
                                m_diagnosticsState.cpuFrameTiming;
                            if (cpuTiming.phases.IsAvailable())
                            {
                                const bool provenanceMatches =
                                    cpuTiming.sourceFrameSequence == sequence &&
                                    cpuTiming.requiredSceneRevision ==
                                        requiredRevision &&
                                    cpuTiming.appliedSceneRevision ==
                                        appliedSceneRevision;
                                if (provenanceMatches)
                                {
                                    RenderCpuFramePhaseDurations phases =
                                        *cpuTiming.phases.GetValue();
                                    phases.acceptedFrameTotal =
                                        static_cast<uint64>(
                                            std::chrono::duration_cast<
                                                std::chrono::nanoseconds>(
                                                consumeEnd - consumeStart)
                                                .count());
                                    phases.handoff.reset();
                                    if (m_config.captureGraphSetupTiming)
                                    {
                                        using namespace std::chrono;
                                        const auto& stamp = m_pendingHandoff;
                                        phases.handoff = RenderCpuFramePhaseDurations::Handoff{
                                            static_cast<uint64>(duration_cast<nanoseconds>(
                                                stamp.acquired - stamp.published).count()),
                                            static_cast<uint64>(duration_cast<nanoseconds>(
                                                consumeStart - stamp.acquired).count())};
                                    }
                                    cpuTiming.phases =
                                        DiagnosticValue<
                                            RenderCpuFramePhaseDurations>::Available(
                                            phases);
                                }
                                else
                                {
                                    cpuTiming = {};
                                    cpuTiming.phases = DiagnosticValue<
                                        RenderCpuFramePhaseDurations>::Unavailable(
                                        "The render consumer returned CPU phase timing with stale frame or scene provenance.");
                                }
                            }
                            m_diagnosticsState.sceneValues =
                                RenderSceneValueDiagnostics{
                                    true,
                                    sequence,
                                    appliedSceneRevision,
                                    requiredRevision,
                                    objectCount,
                                    lightCount,
                                    m_renderSceneDatabase.ComputeLightStateHash()};
                            m_diagnosticsState.frameFeatures.extraction =
                                m_pendingFrameV5->GetExtractionDiagnostics();
                        }
                        if (sceneReceiptConfirmed)
                        {
                            m_renderSceneDatabase.AcknowledgeChangesThrough(
                                appliedSceneRevision);
                        }
                        m_lastPresentedFrameSequence.store(
                            sequence, std::memory_order_release);
                    }
                    else if (frameResult.resultClass ==
                             RenderResultClass::RuntimeFatal)
                    {
                        return FailOnRenderThread(std::move(frameResult));
                    }
                    else if (!frameConsumed &&
                             frameResult.code != RenderRuntimeCode::SurfaceNotReady)
                    {
                        StoreRuntimeResult(frameResult);
                        RecordFailure(frameResult);
                    }
                    m_pendingFrameV5.reset();
                }
            }

            health = QueryConsumerRuntimeStatusOnRenderThread();
            if (health.code != RenderRuntimeCode::Running)
            {
                return FailOnRenderThread(std::move(health));
            }

            m_consumer->PollCompletion();
            m_consumer->RetireCompleted();
            m_gpuCompletedSceneRevision.store(
                m_consumer->ResolveGpuCompletedSceneRevision(m_renderSceneDatabase.GetRevision()),
                std::memory_order_release);
            uint64 terminalViewSequence = 0;
            {
                std::lock_guard lock(m_stateMutex);
                // Completion diagnostics are explicitly delayed data. Do not
                // call PopulateDiagnostics here: that would project current
                // frame values onto a previous GPU completion sample.
                m_consumer->PopulateCompletionDiagnostics(m_diagnosticsState);
                terminalViewSequence = m_diagnosticsState.lastUnpresentedFrameSequence;
            }
            if (!m_pendingFrameV5 && terminalViewSequence >
                m_lastAcquiredFrameSequence.load(std::memory_order_relaxed))
            {
                // A publication-side drop cannot move acquisition past a
                // usable view still waiting in the mailbox for its surface.
                std::lock_guard lock(m_publicationMutex);
                if (!m_pendingResizeSurface && m_frameMailboxV5->GetPendingCount() == 0U)
                {
                    m_lastAcquiredFrameSequence.store(
                        terminalViewSequence, std::memory_order_release);
                }
            }
            RetireQualificationCaptureBundleRequestOnRenderThread();
            health = QueryConsumerRuntimeStatusOnRenderThread();
            if (health.code != RenderRuntimeCode::Running)
            {
                return FailOnRenderThread(std::move(health));
            }
            PublishDiagnostics();
            return progressed ? RenderPumpDecision::Progressed
                              : RenderPumpDecision::Idle;
        }
        catch (...)
        {
            OnUnhandledExecutorException();
            return RenderPumpDecision::Stop;
        }
    }

    void RenderThreadRuntime::WaitForWork() noexcept
    {
        try
        {
            m_idleWaitCount.fetch_add(1, std::memory_order_relaxed);
            PublishDiagnostics();
        }
        catch (...)
        {
        }
        // The last owner pass may have found a busy head or exhausted its
        // deadline. No producer notification is required when capacity returns.
        const bool uploadRetryPending = m_config.workBudget.has_value() &&
            !m_completionOnlyDrainActive.load(std::memory_order_acquire) &&
            m_resourceGateway != nullptr && m_resourceGateway->GetRetainedUploadCount() != 0U;
        std::unique_lock lock(m_waitMutex);
        const bool completionPollPending =
            m_consumer != nullptr && m_consumer->HasPendingCompletionWork();
        const auto shouldWake = [this]() {
            const bool shouldWake =
                m_wakePending.load(std::memory_order_acquire) ||
                m_ownerFatalPending.load(std::memory_order_acquire) ||
                (m_controlMailbox != nullptr &&
                 m_controlMailbox->IsStopRequested());
            if (!shouldWake && m_waitHook != nullptr)
            {
                m_waitHook->AfterFalseWaitPredicate();
            }
            return shouldWake;
        };
        auto deadline = std::chrono::steady_clock::time_point::max();
        if (completionPollPending || uploadRetryPending)
        {
            // GPU completion and budget release may lack callbacks.
            deadline = std::chrono::steady_clock::now() +
                RVX_RENDER_COMPLETION_WAIT_INTERVAL;
        }
        if (m_pendingSurfaceApplication &&
            !m_completionOnlyDrainActive.load(std::memory_order_acquire))
        {
            deadline = std::min(deadline, m_pendingSurfaceApplication->retryAt);
        }
        if (deadline != std::chrono::steady_clock::time_point::max())
        {
            m_waitCv.wait_until(lock, deadline, shouldWake);
            return;
        }
        m_waitCv.wait(lock, shouldWake);
    }

    void RenderThreadRuntime::Wake() noexcept
    {
        {
            std::lock_guard lock(m_waitMutex);
            m_wakePending.store(true, std::memory_order_release);
        }
        m_waitCv.notify_all();
    }

    void RenderThreadRuntime::OnUnhandledExecutorException() noexcept
    {
        try
        {
            RenderRuntimeResult result = MakeRuntimeResult(
                RenderRuntimeCode::UnhandledException,
                m_executorKind,
                GetLastRuntimeResult().backend,
                GetCurrentSurfaceSnapshot().generation);
            result.message = "Unhandled exception escaped the render pump";
            (void)TryClaimTerminalResult(result);
            const RenderRuntimeResult terminal = GetLastRuntimeResult();
            SealPublication();
            TransitionTo(RenderLifecycleState::Failed,
                         "unhandled executor exception");
            const bool onOwnerThread =
                m_renderThreadGuard.QueryCurrentThread() ==
                RenderThreadGuardCode::Owner;
            if (m_consumer != nullptr && onOwnerThread)
            {
                DiscardPendingWorkOnRenderThread(terminal.teardownMode);
                RenderShutdownResult shutdown = NormalizeShutdownResult(
                    m_consumer->Shutdown(terminal.teardownMode),
                    terminal.backend,
                    m_lastSubmittedFrameSequence.load(
                        std::memory_order_acquire),
                    terminal.surfaceGeneration);
                PopulateTeardownDiagnosticsOnRenderThread();
                StoreShutdownResultAndRecordFailure(std::move(shutdown));
                m_consumer.reset();
            }
            const bool acknowledgeStartup =
                onOwnerThread || m_consumer == nullptr;
            if (acknowledgeStartup)
            {
                std::lock_guard lock(m_stateMutex);
                m_startupAcknowledged = true;
            }
            if (acknowledgeStartup)
            {
                m_startupCv.notify_all();
            }
            PublishDiagnostics();
        }
        catch (...)
        {
        }
        Wake();
    }

    void RenderThreadRuntime::GatewayPublicationThunk(
        void* context,
        RenderGatewayPublicationPath path) noexcept
    {
        auto* runtime = static_cast<RenderThreadRuntime*>(context);
        if (runtime->m_publicationHook == nullptr)
        {
            return;
        }

        RenderPublicationPath runtimePath = RenderPublicationPath::Reserve;
        if (path == RenderGatewayPublicationPath::Upload)
        {
            runtimePath = RenderPublicationPath::Upload;
        }
        else if (path == RenderGatewayPublicationPath::Release)
        {
            runtimePath = RenderPublicationPath::Release;
        }
        runtime->m_publicationHook->BeforeMutation(runtimePath);
    }

    void RenderThreadRuntime::RuntimeFatalThunk(void* context,
                                                const char* message) noexcept
    {
        auto* runtime = static_cast<RenderThreadRuntime*>(context);
        try
        {
            RenderRuntimeResult result = MakeRuntimeResult(
                RenderRuntimeCode::OwnershipViolation,
                runtime->m_executorKind,
                runtime->GetLastRuntimeResult().backend,
                runtime->m_currentSurface.generation);
            result.message = message != nullptr ? message :
                                                  "Render transport invariant failed";
            (void)runtime->TryClaimTerminalResult(result);
            runtime->SealPublicationLocked();
            runtime->m_ownerFatalPending.store(true,
                                               std::memory_order_release);
            // Fatal transport publication is itself a wake source. Do not
            // rely on the outer producer path reaching its normal wake site.
            runtime->Wake();
        }
        catch (...)
        {
            std::terminate();
        }
    }

    bool RenderThreadRuntime::IsConfigurationValid() const noexcept
    {
        return m_config.backendType != RHIBackendType::None &&
               IsSwapChainConfigValid(m_config.swapChain) &&
               m_config.frameBuffering >= 2U &&
               m_config.frameBuffering <= 4U &&
               m_config.transports.IsValid() &&
               m_config.iterationBudgets.IsValid() &&
               m_config.startupWatchdog >
                   std::chrono::milliseconds::zero() &&
               m_config.shutdownWatchdog >
                   std::chrono::milliseconds::zero() &&
               m_executorKind != RenderExecutorKind::None &&
               m_executor != nullptr &&
               (m_consumer != nullptr || m_factory != nullptr) &&
               m_clock != nullptr &&
               m_frameMailboxV5 != nullptr &&
               m_sceneUpdateQueue != nullptr &&
               m_controlMailbox != nullptr &&
               m_resourceGateway != nullptr;
    }

    bool RenderThreadRuntime::IsSurfaceValid(
        const HAL::NativeSurfaceDesc& surface) const noexcept
    {
        RHIBackendType backend = GetLastRuntimeResult().backend;
        if (backend == RHIBackendType::None)
        {
            backend = m_config.backendType;
        }
        if (backend != RHIBackendType::Auto)
        {
            return IsNativeSurfaceValidFor(surface, backend);
        }
        return surface.IsValid();
    }

    bool RenderThreadRuntime::IsRunningForPublication() const noexcept
    {
        return m_lifecycle.load(std::memory_order_acquire) ==
               RenderLifecycleState::Running;
    }

    bool RenderThreadRuntime::IsShuttingDownForPublication() const noexcept
    {
        if (m_publicationSealed.load(std::memory_order_acquire))
        {
            return true;
        }
        const RenderLifecycleState lifecycle =
            m_lifecycle.load(std::memory_order_acquire);
        return lifecycle == RenderLifecycleState::StopRequested ||
               lifecycle == RenderLifecycleState::Draining;
    }

    HAL::NativeSurfaceDesc RenderThreadRuntime::GetCurrentSurfaceSnapshot() const
    {
        std::lock_guard lock(m_publicationMutex);
        return m_currentSurface;
    }

    void RenderThreadRuntime::NotifyExecutor() noexcept
    {
        if (m_executor != nullptr)
        {
            m_executor->NotifyWork();
        }
    }

    void RenderThreadRuntime::TransitionTo(RenderLifecycleState lifecycle,
                                           const char* message)
    {
        const RenderLifecycleState previous =
            m_lifecycle.exchange(lifecycle, std::memory_order_acq_rel);
        if (previous == lifecycle)
        {
            return;
        }

        std::lock_guard lock(m_stateMutex);
        RenderLifecycleTransitionDiagnostics transition;
        transition.from = previous;
        transition.to = lifecycle;
        transition.sequence = m_diagnosticsState.transitionCount + 1U;
        transition.message = message != nullptr ? message : "";
        const uint64 index = std::min<uint64>(
            m_diagnosticsState.transitionCount,
            RVX_RENDER_DIAGNOSTICS_TRANSITION_CAPACITY - 1U);
        if (m_diagnosticsState.transitionCount >=
            RVX_RENDER_DIAGNOSTICS_TRANSITION_CAPACITY)
        {
            std::move(m_diagnosticsState.transitions.begin() + 1,
                      m_diagnosticsState.transitions.end(),
                      m_diagnosticsState.transitions.begin());
        }
        m_diagnosticsState.transitions[index] = transition;
        ++m_diagnosticsState.transitionCount;
        m_diagnosticsState.lastTransition = std::move(transition);
        m_diagnosticsState.lifecycle = lifecycle;
    }

    bool RenderThreadRuntime::TryClaimTerminalResult(
        const RenderRuntimeResult& result)
    {
        std::lock_guard lock(m_stateMutex);
        return TryClaimTerminalResultLocked(result);
    }

    bool RenderThreadRuntime::TryClaimTerminalResultLocked(
        const RenderRuntimeResult& result)
    {
        if (m_terminalResultClaimed)
        {
            if (!result.message.empty() &&
                m_diagnosticsState.lastFailure.context.find(result.message) ==
                    std::string::npos)
            {
                if (!m_diagnosticsState.lastFailure.context.empty())
                {
                    m_diagnosticsState.lastFailure.context += " | ";
                }
                m_diagnosticsState.lastFailure.context += result.message;
            }
            return false;
        }

        m_terminalResultClaimed = true;
        m_lastRuntimeResult = result;
        m_diagnosticsState.lastFailure.available = true;
        m_diagnosticsState.lastFailure.runtime = result;
        m_diagnosticsState.lastFailure.context = result.message;
        return true;
    }

    bool RenderThreadRuntime::HasTerminalResult() const
    {
        std::lock_guard lock(m_stateMutex);
        return m_terminalResultClaimed;
    }

    void RenderThreadRuntime::SealPublication() noexcept
    {
        if (m_publicationHook != nullptr)
        {
            m_publicationHook->BeforeSeal();
        }
        std::lock_guard lock(m_publicationMutex);
        SealPublicationLocked();
    }

    void RenderThreadRuntime::SealPublicationLocked() noexcept
    {
        m_publicationSealed.store(true, std::memory_order_release);
        RejectPendingToonOutlineQualificationProbeForShutdown();
        RejectPendingHiZReflectionQualificationProbeForShutdown();
        if (m_resourceGateway != nullptr)
        {
            m_resourceGateway->BeginShutdown();
        }
    }

    bool RenderThreadRuntime::
        ConsumeQualificationCaptureBundleRequestOnRenderThread() noexcept
    {
        std::lock_guard lock(m_publicationMutex);
        if (!m_qualificationCaptureBundleRequestPending.exchange(
                false, std::memory_order_acq_rel))
        {
            return false;
        }

        const bool accepted =
            !m_publicationSealed.load(std::memory_order_acquire) &&
            m_consumer != nullptr &&
            m_consumer->RequestQualificationCaptureBundle();
        if (!accepted)
        {
            // A rejected arm owns no bridge state. Release immediately so a
            // caller can retry without waiting for a terminal GPU state.
            m_qualificationCaptureBundleRequestIssued.store(
                false, std::memory_order_release);
        }
        return true;
    }

    void RenderThreadRuntime::
        RetireQualificationCaptureBundleRequestOnRenderThread() noexcept
    {
        std::lock_guard lock(m_publicationMutex);
        if (!m_qualificationCaptureBundleRequestIssued.load(
                std::memory_order_acquire) ||
            m_qualificationCaptureBundleRequestPending.load(
                std::memory_order_acquire) || m_consumer == nullptr)
        {
            return;
        }
        if (m_consumer->IsQualificationCaptureBundleTerminal())
        {
            m_qualificationCaptureBundleRequestIssued.store(
                false, std::memory_order_release);
        }
    }

    void RenderThreadRuntime::ResolveToonOutlineQualificationProbeRequestOnRenderThread()
    {
        // Serialize Render-owner admission with publication sealing.  Without
        // this lock, shutdown could publish a terminal rejection after the
        // pending flag was consumed but before the consumer callback, allowing
        // an owner-side probe to be armed after the runtime had sealed.
        std::lock_guard lock(m_publicationMutex);
        if (m_publicationSealed.load(std::memory_order_acquire))
        {
            RejectPendingToonOutlineQualificationProbeForShutdown();
            return;
        }
        const bool accepted = m_consumer != nullptr &&
                              m_consumer->RequestToonOutlineQualificationProbe();
        RenderToonOutlineQualificationRequestState expected =
            RenderToonOutlineQualificationRequestState::PendingRenderOwnerAdmission;
        const RenderToonOutlineQualificationRequestState resolved =
            accepted ? RenderToonOutlineQualificationRequestState::Accepted
                     : RenderToonOutlineQualificationRequestState::RejectedByRenderOwner;
        static_cast<void>(m_toonOutlineQualificationProbeRequestState
                              .compare_exchange_strong(expected,
                                                       resolved,
                                                       std::memory_order_acq_rel,
                                                       std::memory_order_acquire));
    }

    void RenderThreadRuntime::RejectPendingToonOutlineQualificationProbeForShutdown()
        noexcept
    {
        m_toonOutlineQualificationProbeRequestPending.store(
            false, std::memory_order_release);
        RenderToonOutlineQualificationRequestState expected =
            RenderToonOutlineQualificationRequestState::PendingRenderOwnerAdmission;
        static_cast<void>(m_toonOutlineQualificationProbeRequestState
                              .compare_exchange_strong(
                                  expected,
                                  RenderToonOutlineQualificationRequestState::RejectedByRuntimeShutdown,
                                  std::memory_order_acq_rel,
                                  std::memory_order_acquire));
    }

    void RenderThreadRuntime::
        ResolveHiZReflectionQualificationProbeRequestOnRenderThread(
            uint64 targetFrameSequence)
    {
        // Admission and shutdown are serialized with the same publication
        // lock. The target sequence is published before Accepted so readers
        // cannot observe a terminal success without its exact-frame identity.
        std::lock_guard lock(m_publicationMutex);
        if (m_publicationSealed.load(std::memory_order_acquire))
        {
            RejectPendingHiZReflectionQualificationProbeForShutdown();
            return;
        }
        const bool accepted =
            targetFrameSequence != 0 && m_consumer != nullptr &&
            m_consumer->RequestHiZReflectionQualificationProbe();
        if (accepted)
        {
            m_hiZReflectionQualificationProbeTargetFrameSequence.store(
                targetFrameSequence, std::memory_order_release);
        }
        RenderHiZReflectionQualificationRequestState expected =
            RenderHiZReflectionQualificationRequestState::
                PendingRenderOwnerAdmission;
        const RenderHiZReflectionQualificationRequestState resolved =
            accepted
                ? RenderHiZReflectionQualificationRequestState::Accepted
                : RenderHiZReflectionQualificationRequestState::
                      RejectedByRenderOwner;
        static_cast<void>(m_hiZReflectionQualificationProbeRequestState
                              .compare_exchange_strong(expected,
                                                       resolved,
                                                       std::memory_order_acq_rel,
                                                       std::memory_order_acquire));
    }

    void RenderThreadRuntime::
        RejectPendingHiZReflectionQualificationProbeForShutdown() noexcept
    {
        m_hiZReflectionQualificationProbeRequestPending.store(
            false, std::memory_order_release);
        RenderHiZReflectionQualificationRequestState expected =
            RenderHiZReflectionQualificationRequestState::
                PendingRenderOwnerAdmission;
        static_cast<void>(m_hiZReflectionQualificationProbeRequestState
                              .compare_exchange_strong(
                                  expected,
                                  RenderHiZReflectionQualificationRequestState::
                                      RejectedByRuntimeShutdown,
                                  std::memory_order_acq_rel,
                                  std::memory_order_acquire));
    }

    void RenderThreadRuntime::StoreRuntimeResult(RenderRuntimeResult result)
    {
        std::lock_guard lock(m_stateMutex);
        if (m_terminalResultClaimed)
        {
            return;
        }
        m_lastRuntimeResult = std::move(result);
    }

    void RenderThreadRuntime::StoreShutdownResult(RenderShutdownResult result)
    {
        std::lock_guard lock(m_stateMutex);
        if (m_lastShutdownResult.resultClass ==
            RenderResultClass::RuntimeFatal)
        {
            return;
        }
        m_lastShutdownResult = std::move(result);
    }

    void RenderThreadRuntime::StoreShutdownResultAndRecordFailure(
        RenderShutdownResult result)
    {
        std::lock_guard lock(m_stateMutex);
        const bool alreadyFatal =
            m_lastShutdownResult.resultClass ==
            RenderResultClass::RuntimeFatal;
        const std::string supplementalContext = result.message;
        if (!alreadyFatal)
        {
            m_lastShutdownResult = std::move(result);
        }

        if (m_lastShutdownResult.resultClass !=
            RenderResultClass::RuntimeFatal)
        {
            return;
        }

        m_diagnosticsState.lastFailure.available = true;
        m_diagnosticsState.lastFailure.shutdown = m_lastShutdownResult;
        if (!supplementalContext.empty() &&
            m_diagnosticsState.lastFailure.context.find(
                supplementalContext) == std::string::npos)
        {
            if (!m_diagnosticsState.lastFailure.context.empty())
            {
                m_diagnosticsState.lastFailure.context += " | ";
            }
            m_diagnosticsState.lastFailure.context += supplementalContext;
        }
    }

    void RenderThreadRuntime::RecordFailure(
        const RenderRuntimeResult& result)
    {
        std::lock_guard lock(m_stateMutex);
        if (m_terminalResultClaimed &&
            m_diagnosticsState.lastFailure.runtime.code != result.code)
        {
            if (!result.message.empty())
            {
                if (!m_diagnosticsState.lastFailure.context.empty())
                {
                    m_diagnosticsState.lastFailure.context += " | ";
                }
                m_diagnosticsState.lastFailure.context += result.message;
            }
            return;
        }
        m_diagnosticsState.lastFailure.available = true;
        m_diagnosticsState.lastFailure.runtime = result;
        m_diagnosticsState.lastFailure.context = result.message;
    }

    void RenderThreadRuntime::PublishDiagnostics()
    {
        RenderDiagnosticsSnapshot snapshot;
        {
            std::lock_guard lock(m_stateMutex);
            snapshot = m_diagnosticsState;
            snapshot.executor = m_executorKind;
            snapshot.lifecycle =
                m_lifecycle.load(std::memory_order_acquire);
            const RHIBackendType resultBackend = m_lastRuntimeResult.backend;
            snapshot.backend = resultBackend == RHIBackendType::None
                                   ? m_config.backendType
                                   : resultBackend;
        }
        {
            std::lock_guard lock(m_publicationMutex);
            snapshot.surfaceGeneration = m_currentSurface.generation;
            snapshot.surfaceWidth = m_currentSurface.width;
            snapshot.surfaceHeight = m_currentSurface.height;
        }

        snapshot.publicationSequence =
            m_publicationSequence.fetch_add(1, std::memory_order_relaxed) + 1U;
        snapshot.pumpIterationCount =
            m_pumpIterationCount.load(std::memory_order_relaxed);
        snapshot.idleWaitCount =
            m_idleWaitCount.load(std::memory_order_relaxed);
        snapshot.lastPublishedFrameSequence =
            m_lastPublishedFrameSequence.load(std::memory_order_acquire);
        snapshot.lastAcquiredFrameSequence =
            m_lastAcquiredFrameSequence.load(std::memory_order_acquire);
        snapshot.lastAppliedFrameSequence =
            m_lastAppliedFrameSequence.load(std::memory_order_acquire);
        snapshot.lastSubmittedFrameSequence =
            m_lastSubmittedFrameSequence.load(std::memory_order_acquire);
        snapshot.lastPresentedFrameSequence =
            m_lastPresentedFrameSequence.load(std::memory_order_acquire);
        snapshot.gpuCompletedSceneRevision = m_gpuCompletedSceneRevision.load(std::memory_order_acquire);
        snapshot.resizeAcceptedCount =
            m_resizeAcceptedCount.load(std::memory_order_relaxed);
        snapshot.resizeCoalescedCount =
            m_resizeCoalescedCount.load(std::memory_order_relaxed);
        snapshot.resizeRejectedCount =
            m_resizeRejectedCount.load(std::memory_order_relaxed);

        if (m_frameMailboxV5 != nullptr)
        {
            const RenderFrameMailboxSnapshot frameQueue =
                m_frameMailboxV5->GetSnapshot();
            snapshot.frameTransport.currentUsage = frameQueue.pendingCount;
            snapshot.frameTransport.highWaterMark =
                frameQueue.highWaterMark;
        }
        snapshot.frameTransport.replacements =
            m_frameReplacementCount.load(std::memory_order_relaxed);
        snapshot.frameTransport.surfaceIncompatibleDrops =
            m_surfaceIncompatibleFrameDropCount.load(
                std::memory_order_relaxed);
        snapshot.frameTransport.invalidPackets =
            m_invalidFrameCount.load(std::memory_order_relaxed);
        snapshot.frameTransport.outOfOrderRejections =
            m_outOfOrderFrameCount.load(std::memory_order_relaxed);

        if (m_resourceGateway != nullptr)
        {
            const RenderUploadQueueSnapshot uploadQueue =
                m_resourceGateway->GetUploadQueueSnapshot();
            snapshot.uploadTransport.currentRequestUsage =
                uploadQueue.retainedCount;
            snapshot.uploadTransport.currentByteUsage =
                uploadQueue.retainedBytes;
            snapshot.uploadTransport.requestHighWaterMark =
                uploadQueue.requestHighWaterMark;
            snapshot.uploadTransport.byteHighWaterMark =
                uploadQueue.byteHighWaterMark;
        }
        snapshot.uploadTransport.pressureOutcomes =
            m_uploadPressureCount.load(std::memory_order_relaxed);
        snapshot.uploadTransport.acceptedCount =
            m_uploadAcceptedCount.load(std::memory_order_relaxed);
        snapshot.uploadTransport.completedCount =
            m_uploadCompletedCount.load(std::memory_order_relaxed);
        snapshot.uploadTransport.failedCount =
            m_uploadFailedCount.load(std::memory_order_relaxed);
        const uint64 releaseAccepted =
            m_releaseAcceptedCount.load(std::memory_order_relaxed);
        const uint64 releaseDequeued =
            m_releaseDequeuedCount.load(std::memory_order_relaxed);
        const RenderReleaseQueueSnapshot releaseQueue =
            m_resourceGateway != nullptr
                ? m_resourceGateway->GetReleaseQueueSnapshot()
                : RenderReleaseQueueSnapshot{};
        const RenderRuntimeDetail::ReleaseDiagnosticsObservation
            releaseObservation =
                RenderRuntimeDetail::ObserveReleaseDiagnostics(
                    releaseAccepted,
                    releaseDequeued,
                    releaseQueue);
        snapshot.releaseTransport.currentUsage =
            releaseObservation.currentUsage;
        snapshot.releaseTransport.highWaterMark =
            releaseQueue.highWaterMark;
        snapshot.releaseTransport.acceptedCount =
            releaseAccepted;
        snapshot.releaseTransport.completedCount =
            m_releaseCompletedCount.load(std::memory_order_relaxed);
        snapshot.releaseTransport.staleCount =
            m_releaseStaleCount.load(std::memory_order_relaxed);
        snapshot.releaseTransport.oldestPendingGeneration =
            releaseObservation.oldestPendingGeneration;

        m_diagnosticsPublisher.Publish(std::move(snapshot));
    }

    void RenderThreadRuntime::PopulateTeardownDiagnosticsOnRenderThread()
    {
        if (m_consumer == nullptr)
        {
            return;
        }
        std::lock_guard lock(m_stateMutex);
        m_consumer->PopulateTeardownDiagnostics(m_diagnosticsState);
    }

    [[noreturn]] void RenderThreadRuntime::TerminateAfterFatalDiagnostics()
    {
        m_fatalPolicy->Terminate(GetDiagnosticsSnapshot());
        std::terminate();
    }

    RenderPumpDecision RenderThreadRuntime::InitializeOnRenderThread()
    {
        Diagnostics::TraceSpan initializationSpan = Diagnostics::BeginTraceSpan(
            m_config.startupTraceContext,
            "Render.Thread.Initialize");
        if (m_renderThreadGuard.BindCurrentThread() !=
            RenderThreadGuardCode::Owner)
        {
            RenderRuntimeResult result = MakeRuntimeResult(
                RenderRuntimeCode::OwnershipViolation,
                m_executorKind,
                m_config.backendType,
                m_initialSurface.generation);
            result.message = "Render thread ownership could not be established";
            initializationSpan.SetAttribute("result", "ownership-violation");
            return FailOnRenderThread(std::move(result));
        }

        {
            std::lock_guard lock(m_stateMutex);
            m_diagnosticsState.renderThreadIdentityHash =
                static_cast<uint64>(std::hash<std::thread::id>{}(
                    m_renderThreadGuard.GetOwnerThreadId()));
        }

        if (m_startupResolution.load(std::memory_order_acquire) ==
            StartupResolution::TimedOut)
        {
            return FinishTimedOutStartupOnRenderThread();
        }

        if (m_consumer == nullptr && m_factory != nullptr)
        {
            m_consumer = m_factory->CreateFrameConsumer();
            m_factory.reset();
        }
        if (m_consumer == nullptr)
        {
            RenderRuntimeResult result = MakeRuntimeResult(
                RenderRuntimeCode::DeviceCreationFailed,
                m_executorKind,
                m_config.backendType,
                m_initialSurface.generation);
            result.message = "Render runtime factory did not create a frame consumer";
            initializationSpan.SetAttribute("result", "consumer-creation-failed");
            return FailOnRenderThread(std::move(result));
        }

        RenderRuntimeResult result = NormalizeRuntimeResult(
            m_consumer->Initialize(m_config,
                                   m_initialSurface,
                                   m_resourceGateway->GetStatusTable()),
            m_executorKind,
            m_config.backendType,
            m_initialSurface.generation);
        if (result.code == RenderRuntimeCode::Running)
        {
            RenderRuntimeResult health =
                QueryConsumerRuntimeStatusOnRenderThread();
            if (health.code != RenderRuntimeCode::Running)
            {
                result = std::move(health);
            }
        }
        if (result.code == RenderRuntimeCode::Running)
        {
            // Device identity is Render-owned state.  Publish it as part of
            // the successful startup snapshot so consumers that freeze their
            // benchmark fingerprint before the first frame do not observe an
            // empty adapter or driver field.
            std::lock_guard lock(m_stateMutex);
            m_consumer->PopulateDiagnostics(m_diagnosticsState);
        }
        if (m_lifecycleHook != nullptr)
        {
            m_lifecycleHook->BeforeStartupAcknowledgement();
        }

        std::unique_lock arbitrationLock(m_startupArbitrationMutex);
        if (m_lifecycleHook != nullptr)
        {
            m_lifecycleHook->DuringStartupPublication();
        }
        if (m_startupResolution.load(std::memory_order_acquire) ==
            StartupResolution::TimedOut)
        {
            arbitrationLock.unlock();
            return FinishTimedOutStartupOnRenderThread();
        }
        if (HasTerminalResult())
        {
            arbitrationLock.unlock();
            return FailOnRenderThread(GetLastRuntimeResult());
        }
        if (result.code != RenderRuntimeCode::Running)
        {
            (void)TryClaimTerminalResult(result);
            SealPublication();
            RenderShutdownResult shutdown = NormalizeShutdownResult(
                m_consumer->Shutdown(result.teardownMode),
                result.backend,
                m_lastSubmittedFrameSequence.load(
                    std::memory_order_acquire),
                result.surfaceGeneration);
            PopulateTeardownDiagnosticsOnRenderThread();
            StoreShutdownResultAndRecordFailure(std::move(shutdown));
            m_consumer.reset();
            TransitionTo(RenderLifecycleState::Failed, "startup failed");
            PublishDiagnostics();
            m_startupResolution.store(StartupResolution::RenderCompleted,
                                      std::memory_order_release);
            {
                std::lock_guard lock(m_stateMutex);
                m_startupAcknowledged = true;
            }
            m_startupCv.notify_all();
            initializationSpan.SetAttribute("result", "consumer-initialization-failed");
            return RenderPumpDecision::Stop;
        }

        StoreRuntimeResult(result);
        TransitionTo(RenderLifecycleState::Running, "startup acknowledged");
        PublishDiagnostics();
        m_startupResolution.store(StartupResolution::RenderCompleted,
                                  std::memory_order_release);
        {
            std::lock_guard lock(m_stateMutex);
            m_startupAcknowledged = true;
        }
        m_startupCv.notify_all();
        initializationSpan.SetAttribute("result", "running");
        return RenderPumpDecision::Progressed;
    }

    RenderPumpDecision
        RenderThreadRuntime::FinishTimedOutStartupOnRenderThread()
    {
        const RenderRuntimeResult runtime = GetLastRuntimeResult();
        RenderShutdownResult shutdown;
        if (m_consumer != nullptr)
        {
            shutdown = NormalizeShutdownResult(
                m_consumer->Shutdown(RenderTeardownMode::FatalTimeout),
                runtime.backend,
                m_lastSubmittedFrameSequence.load(std::memory_order_acquire),
                runtime.surfaceGeneration);
            PopulateTeardownDiagnosticsOnRenderThread();
        }
        else
        {
            shutdown = MakeShutdownResult(
                RenderShutdownCode::Completed,
                runtime.backend,
                m_lastSubmittedFrameSequence.load(std::memory_order_acquire),
                runtime.surfaceGeneration);
        }
        m_consumer.reset();
        StoreShutdownResultAndRecordFailure(std::move(shutdown));
        TransitionTo(RenderLifecycleState::Failed,
                     "late startup acknowledgement rejected");
        PublishDiagnostics();
        {
            std::lock_guard lock(m_stateMutex);
            m_startupAcknowledged = true;
        }
        m_startupCv.notify_all();
        return RenderPumpDecision::Stop;
    }

    RenderPumpDecision RenderThreadRuntime::StopOnRenderThread()
    {
        TransitionTo(RenderLifecycleState::Draining, "draining accepted work");
        const RenderRuntimeResult runtime = GetLastRuntimeResult();
        const HAL::NativeSurfaceDesc currentSurface = GetCurrentSurfaceSnapshot();
        const RenderTeardownMode mode =
            runtime.terminalCause == RenderTerminalCause::DeviceLost
                ? RenderTeardownMode::DeviceLostTeardown
                : RenderTeardownMode::NormalDrain;
        SealPublication();
        DiscardPendingWorkOnRenderThread(mode);
        RenderShutdownResult shutdown;
        if (m_consumer != nullptr)
        {
            shutdown = NormalizeShutdownResult(
                m_consumer->Shutdown(mode),
                runtime.backend,
                m_lastSubmittedFrameSequence.load(std::memory_order_acquire),
                currentSurface.generation);
            if (mode == RenderTeardownMode::NormalDrain &&
                shutdown.code == RenderShutdownCode::Completed)
            {
                // Shutdown may resolve the only remaining delayed GPU sample.
                // Copy that completion-owned data before the consumer destroys
                // its RenderContext; fatal/device-lost paths intentionally skip
                // this handoff because they must not map completion data.
                std::lock_guard lock(m_stateMutex);
                m_consumer->PopulateCompletionDiagnostics(m_diagnosticsState);
            }
            PopulateTeardownDiagnosticsOnRenderThread();
        }
        else
        {
            shutdown = MakeShutdownResult(
                RenderShutdownCode::Completed,
                runtime.backend,
                m_lastSubmittedFrameSequence.load(std::memory_order_acquire),
                currentSurface.generation);
        }
        m_consumer.reset();
        StoreShutdownResultAndRecordFailure(shutdown);
        if (shutdown.resultClass == RenderResultClass::RuntimeFatal ||
            HasTerminalResult())
        {
            if (shutdown.resultClass == RenderResultClass::RuntimeFatal)
            {
                if (!HasTerminalResult())
                {
                    RenderRuntimeCode runtimeCode =
                        RenderRuntimeCode::OwnershipViolation;
                    if (shutdown.code == RenderShutdownCode::DeviceLost)
                    {
                        runtimeCode = RenderRuntimeCode::DeviceLost;
                    }
                    else if (shutdown.code == RenderShutdownCode::TimedOut)
                    {
                        runtimeCode = RenderRuntimeCode::ShutdownTimedOut;
                    }
                    RenderRuntimeResult shutdownRuntime = MakeRuntimeResult(
                        runtimeCode,
                        m_executorKind,
                        shutdown.backend,
                        currentSurface.generation);
                    shutdownRuntime.nativeError = shutdown.nativeError;
                    shutdownRuntime.message = shutdown.message;
                    (void)TryClaimTerminalResult(shutdownRuntime);
                }
            }
            TransitionTo(RenderLifecycleState::Failed, "shutdown failed");
        }
        else
        {
            StoreRuntimeResult(MakeRuntimeResult(
                RenderRuntimeCode::Stopped,
                m_executorKind,
                runtime.backend,
                currentSurface.generation));
            TransitionTo(RenderLifecycleState::Stopped, "stop acknowledged");
        }
        PublishDiagnostics();
        return RenderPumpDecision::Stop;
    }

    RenderPumpDecision RenderThreadRuntime::FailOnRenderThread(
        RenderRuntimeResult result)
    {
        const HAL::NativeSurfaceDesc currentSurface = GetCurrentSurfaceSnapshot();
        (void)TryClaimTerminalResult(result);
        result = GetLastRuntimeResult();
        SealPublication();
        TransitionTo(RenderLifecycleState::Failed, "runtime fatal failure");
        if (m_consumer != nullptr)
        {
            DiscardPendingWorkOnRenderThread(result.teardownMode);
            RenderShutdownResult shutdown = NormalizeShutdownResult(
                m_consumer->Shutdown(result.teardownMode),
                result.backend,
                m_lastSubmittedFrameSequence.load(std::memory_order_acquire),
                currentSurface.generation);
            PopulateTeardownDiagnosticsOnRenderThread();
            StoreShutdownResultAndRecordFailure(std::move(shutdown));
            m_consumer.reset();
        }
        {
            std::lock_guard lock(m_stateMutex);
            m_startupAcknowledged = true;
        }
        m_startupCv.notify_all();
        PublishDiagnostics();
        return RenderPumpDecision::Stop;
    }

    RenderRuntimeResult
        RenderThreadRuntime::QueryConsumerRuntimeStatusOnRenderThread() const
    {
        if (m_consumer == nullptr)
        {
            RenderRuntimeResult result = MakeRuntimeResult(
                RenderRuntimeCode::OwnershipViolation,
                m_executorKind,
                GetLastRuntimeResult().backend,
                GetCurrentSurfaceSnapshot().generation);
            result.message = "Render consumer is unavailable while running";
            return result;
        }
        return NormalizeRuntimeResult(
            m_consumer->QueryRuntimeStatus(),
            m_executorKind,
            GetLastRuntimeResult().backend,
            GetCurrentSurfaceSnapshot().generation);
    }

    void RenderThreadRuntime::DiscardPendingWorkOnRenderThread(
        RenderTeardownMode mode) noexcept
    {
        if (m_frameMailboxV5 != nullptr)
        {
            RenderFrameAcquireResultV5 discarded =
                m_frameMailboxV5->AcquireLatest();
            m_frameReplacementCount.fetch_add(
                discarded.discardedCount +
                    (discarded.packet != nullptr ? 1U : 0U),
                std::memory_order_relaxed);
        }
        m_pendingFrameV5.reset();
        m_pendingSurfaceApplication.reset();
        if (m_sceneUpdateQueue != nullptr)
        {
            while (m_sceneUpdateQueue->AcquireNext() != nullptr)
            {
            }
            m_renderSceneDatabase.Clear();
            m_sceneCheckpointRequired = false;
        }
        if (m_controlMailbox != nullptr)
        {
            static_cast<void>(m_controlMailbox->AcquireLatest());
        }
        if (m_resourceGateway == nullptr)
        {
            return;
        }

        const RenderResourceFailureCode failure =
            mode == RenderTeardownMode::DeviceLostTeardown
                ? RenderResourceFailureCode::DeviceLost
                : RenderResourceFailureCode::Cancelled;
        const uint32 cancelledUploads =
            m_resourceGateway->CancelPendingUploadsOnRenderThread(failure);
        m_uploadFailedCount.fetch_add(cancelledUploads,
                                      std::memory_order_relaxed);

        while (true)
        {
            if (m_resourceGateway->GetReleaseQueueSnapshot().pendingCount ==
                0U)
            {
                break;
            }
            const RenderResourceHandle handle =
                m_resourceGateway->TryDequeueRelease();
            if (!handle.IsValid())
            {
                continue;
            }
            if (m_consumer != nullptr)
            {
                try
                {
                    m_consumer->ProcessRelease(handle);
                }
                catch (...)
                {
                }
            }
            m_releaseDequeuedCount.fetch_add(1,
                                             std::memory_order_relaxed);
        }
    }
} // namespace RVX
