#pragma once

/**
 * @file RenderThreadRuntime.h
 * @brief Private render-thread runtime shell and frame-consumer seam.
 */

#include "RHI/RHIDeviceStatus.h"
#include "Render/RenderDiagnostics.h"
#include "Render/RenderRuntimeTypes.h"
#include "Render/Renderer/RenderSceneDatabase.h"
#include "Render/Runtime/RenderSceneUpdateQueue.h"
#include "RenderContracts/IRenderResourceGateway.h"
#include "RenderContracts/RenderFramePacketV5.h"
#include "HAL/Window/NativeSurface.h"
#include "Resources/RenderUploadAdmission.h"
#include "Runtime/IRenderExecutor.h"
#include "Runtime/RenderControlMailbox.h"
#include "Runtime/RenderDiagnosticsPublisher.h"
#include "Runtime/RenderFrameMailbox.h"
#include "Runtime/RenderResourceGateway.h"
#include "Runtime/RenderThreadGuard.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace RVX
{
namespace RenderRuntimeDetail
{
    [[nodiscard]] constexpr RenderRuntimeCode ClassifyNativeRuntimeStatus(
        RHIDeviceRuntimeStatus status) noexcept
    {
        switch (status)
        {
        case RHIDeviceRuntimeStatus::Ready:
            return RenderRuntimeCode::Running;
        case RHIDeviceRuntimeStatus::DeviceLost:
            return RenderRuntimeCode::DeviceLost;
        default:
            return RenderRuntimeCode::OwnershipViolation;
        }
    }

    [[nodiscard]] constexpr RenderShutdownCode ClassifyFailedNativeDrain(
        RHIDeviceRuntimeStatus status) noexcept
    {
        // A lost completion token alone says nothing about native device
        // health. ECS backend-drain proof requires confirmed device loss.
        return status == RHIDeviceRuntimeStatus::DeviceLost
            ? RenderShutdownCode::DeviceLost
            : RenderShutdownCode::ExecutorJoinFailed;
    }

    struct ReleaseDiagnosticsObservation
    {
        uint32 currentUsage = 0;
        uint32 oldestPendingGeneration = 0;
    };

    [[nodiscard]] constexpr ReleaseDiagnosticsObservation
        ObserveReleaseDiagnostics(uint64 accepted,
                                  uint64 dequeued,
                                  RenderReleaseQueueSnapshot queue) noexcept
    {
        (void)accepted;
        (void)dequeued;
        return ReleaseDiagnosticsObservation{
            queue.pendingCount,
            queue.pendingCount == 0U
                ? 0U
                : queue.oldestPendingGeneration};
    }
} // namespace RenderRuntimeDetail

    /** @brief Render-owned operations invoked only by the runtime owner thread. */
    class IRenderFrameConsumer
    {
    public:
        virtual ~IRenderFrameConsumer() = default;

        virtual RenderRuntimeResult Initialize(
            const RenderRuntimeConfig& config,
            const HAL::NativeSurfaceDesc& surface,
            RenderResourceStatusTable& statusTable) = 0;
        virtual RenderRuntimeResult ApplySurface(
            const HAL::NativeSurfaceDesc& surface) = 0;
        virtual void ProcessRelease(RenderResourceHandle handle) = 0;
        virtual void ProcessUpload(ResourceUploadRequestRef request) = 0;
        /** A retirement failure retains its resources for terminal teardown. */
        [[nodiscard]] virtual bool HasRetirementFailure() const noexcept { return false; }
        /** Called outside transport locks. Busy retains the original FIFO head. */
        virtual RenderUploadAdmission PrepareUpload(const ResourceUploadRequest&)
        {
            return {};
        }
        virtual void ProcessBudgetedUpload(ResourceUploadRequestRef request,
                                           RenderUploadAdmission)
        {
            ProcessUpload(std::move(request));
        }
        /**
         * @brief Consume a v5 frame against the already-applied persistent scene.
         *
         * Set submissionNotPresented when a frame was submitted but the swap
         * chain rejected its presentation. Running still describes the runtime
         * lifecycle if the rejection is recoverable.
         * Return SurfaceNotReady if surface acquisition prevented submission.
         */
        virtual RenderRuntimeResult ConsumeFrameV5(
            const RenderFramePacketV5& packet,
            const RenderSceneDatabase& scene) = 0;
        /**
         * @brief Arm one owner-side GPUScene culling qualification capture.
         *
         * The runtime invokes this only on its Render owner before a later
         * frame can seal GPUScene culling work. Consumers that do not own the
         * GPUScene path deliberately reject the request.
         */
        [[nodiscard]] virtual bool RequestGPUSceneCullingQualificationCapture()
        {
            return false;
        }
        /** @brief Arm one owner-side Direct Opaque physical readback capture. */
        [[nodiscard]] virtual bool
        RequestDirectOpaqueRasterReadbackQualificationCapture()
        {
            return false;
        }
        /** @brief Arm one owner-side complete RenderQuality attachment bundle. */
        [[nodiscard]] virtual bool RequestQualificationCaptureBundle()
        {
            return false;
        }
        /**
         * @brief Return whether the current bundle request reached a terminal state.
         *
         * The default is deliberately fail-closed: a consumer that does not
         * own the concrete qualification bridge must never release the
         * runtime's in-flight admission latch.
         */
        [[nodiscard]] virtual bool
        IsQualificationCaptureBundleTerminal() const noexcept
        {
            return false;
        }
        /** @brief Arm one fixed Render-owned GFX24 performance session. */
        [[nodiscard]] virtual bool RequestRenderQualityPerformanceSession()
        {
            return false;
        }
        /**
         * @brief Project an asynchronous performance-admission failure to the
         * render owner diagnostics before the caller can wait for a frame.
         */
        virtual void RejectRenderQualityPerformanceSessionAdmission(
            const char* diagnostic) noexcept
        {
            (void)diagnostic;
        }
        /** @brief Arm one owner-side physical-exposure qualification probe. */
        [[nodiscard]] virtual bool RequestExposureQualificationProbe()
        {
            return false;
        }
        /** @brief Arm one owner-side physical GTAO visibility probe. */
        [[nodiscard]] virtual bool RequestAmbientOcclusionQualificationProbe()
        {
            return false;
        }
        /** @brief Arm one owner-side Toon lighting/outline qualification probe. */
        [[nodiscard]] virtual bool RequestToonOutlineQualificationProbe()
        {
            return false;
        }
        /** @brief Arm one owner-side Hi-Z reflection route-mask probe. */
        [[nodiscard]] virtual bool RequestHiZReflectionQualificationProbe()
        {
            return false;
        }
        virtual void PollCompletion() = 0;
        virtual void RetireCompleted() = 0;
        /**
         * @brief Newest scene revision, up to the applied one, that no unfinished GPU work predates.
         *
         * Called on the render thread after completion polling. A consumer without GPU work
         * has nothing to wait for.
         */
        [[nodiscard]] virtual uint64 ResolveGpuCompletedSceneRevision(uint64 appliedRevision)
        {
            return appliedRevision;
        }
        /**
         * @brief Return whether owner-thread completion polling remains necessary.
         *
         * The default deliberately reports no pending work so existing test and
         * specialized consumers retain the normal indefinite idle wait unless
         * they explicitly own a GPU-completion source.
         */
        [[nodiscard]] virtual bool HasPendingCompletionWork() const noexcept
        {
            return false;
        }
        /** @brief Copy Render-owned value diagnostics on the owner thread. */
        virtual void PopulateDiagnostics(
            RenderDiagnosticsSnapshot&) const
        {
        }
        /**
         * @brief Copy completion-owned telemetry after non-blocking retirement.
         *
         * This deliberately remains separate from frame-value diagnostics so a
         * delayed completion sample cannot be associated with the frame that
         * happens to be consumed in the same pump iteration.
         */
        virtual void PopulateCompletionDiagnostics(
            RenderDiagnosticsSnapshot&) const
        {
        }
        /**
         * @brief Copy value-only diagnostics captured during consumer teardown.
         *
         * This hook must never map GPU completion data. It is invoked after
         * Shutdown for normal, device-lost, timeout, and fatal teardown paths
         * while the consumer still owns its value snapshot.
         */
        virtual void PopulateTeardownDiagnostics(
            RenderDiagnosticsSnapshot&) const noexcept
        {
        }
        /** @brief Return the latest owned runtime-health snapshot. */
        [[nodiscard]] virtual RenderRuntimeResult QueryRuntimeStatus() const
        {
            RenderRuntimeResult result;
            result.code = RenderRuntimeCode::Running;
            result.lifecycle = RenderLifecycleState::Running;
            return result;
        }
        virtual RenderShutdownResult Shutdown(
            RenderTeardownMode mode) noexcept = 0;
    };

    /** @brief Creates Render-owned runtime objects on the Render Thread. */
    class IRenderRuntimeFactory
    {
    public:
        virtual ~IRenderRuntimeFactory() = default;
        [[nodiscard]] virtual std::unique_ptr<IRenderFrameConsumer>
            CreateFrameConsumer() = 0;
    };

    /** @brief Injectable monotonic time source for watchdog decisions. */
    class IRenderMonotonicClock
    {
    public:
        using TimePoint = std::chrono::steady_clock::time_point;

        virtual ~IRenderMonotonicClock() = default;
        [[nodiscard]] virtual TimePoint Now() const noexcept = 0;
    };

    /** @brief Private lifecycle observation seam used around runtime publication. */
    class IRenderRuntimeLifecycleHook
    {
    public:
        virtual ~IRenderRuntimeLifecycleHook() = default;

        virtual void BeforeStartupAcknowledgement() noexcept = 0;
        virtual void DuringStartupPublication() noexcept
        {
        }
    };

    /** @brief Private process-fatal boundary for an unjoined render executor. */
    class IRenderFatalPolicy
    {
    public:
        virtual ~IRenderFatalPolicy() = default;

        virtual void Terminate(
            const RenderDiagnosticsSnapshot& diagnostics) = 0;
    };

    enum class RenderPublicationPath : uint8
    {
        Frame = 0,
        Resize = 1,
        Reserve = 2,
        Upload = 3,
        Release = 4
    };

    /** @brief Private observation seam after admission and before mutation. */
    class IRenderPublicationHook
    {
    public:
        virtual ~IRenderPublicationHook() = default;

        virtual void BeforeMutation(RenderPublicationPath path) noexcept = 0;
        virtual void BeforeSeal() noexcept
        {
        }
    };

    /** @brief Private latch at the wait predicate-to-registration boundary. */
    class IRenderWaitHook
    {
    public:
        virtual ~IRenderWaitHook() = default;

        virtual void AfterFalseWaitPredicate() noexcept = 0;
    };

    /** @brief Private owner-side observations of scene update and frame acquisition. */
    class IRenderFrameAcquireHook
    {
    public:
        virtual ~IRenderFrameAcquireHook() = default;

        virtual void AfterSceneUpdateAcquired(uint64 /*revision*/) noexcept {}
        virtual void AfterSceneUpdateApplied(uint64 /*revision*/) noexcept {}
        virtual void BeforeFrameAcquire() noexcept = 0;
    };

    class RenderThreadRuntime final : public IRenderExecutorPump,
                                      public IRenderResourceGateway,
                                      public NonMovable
    {
    public:
        RenderThreadRuntime(RenderRuntimeConfig config,
                            HAL::NativeSurfaceDesc surface,
                            RenderExecutorKind executorKind,
                            std::unique_ptr<IRenderExecutor> executor,
                            std::unique_ptr<IRenderFrameConsumer> consumer,
                            std::shared_ptr<IRenderRuntimeLifecycleHook>
                                lifecycleHook = nullptr,
                            std::shared_ptr<IRenderFatalPolicy> fatalPolicy =
                                nullptr,
                            std::shared_ptr<IRenderPublicationHook>
                                publicationHook = nullptr,
                            std::shared_ptr<IRenderWaitHook> waitHook =
                                nullptr,
                            std::shared_ptr<IRenderMonotonicClock> clock =
                                nullptr,
                            std::shared_ptr<IRenderFrameAcquireHook>
                                frameAcquireHook = nullptr);
        RenderThreadRuntime(RenderRuntimeConfig config,
                            HAL::NativeSurfaceDesc surface,
                            RenderExecutorKind executorKind,
                            std::unique_ptr<IRenderExecutor> executor,
                            std::unique_ptr<IRenderRuntimeFactory> factory,
                            std::shared_ptr<IRenderRuntimeLifecycleHook>
                                lifecycleHook = nullptr,
                            std::shared_ptr<IRenderFatalPolicy> fatalPolicy =
                                nullptr,
                            std::shared_ptr<IRenderPublicationHook>
                                publicationHook = nullptr,
                            std::shared_ptr<IRenderWaitHook> waitHook =
                                nullptr,
                            std::shared_ptr<IRenderMonotonicClock> clock =
                                nullptr,
                            std::shared_ptr<IRenderFrameAcquireHook>
                                frameAcquireHook = nullptr);
        ~RenderThreadRuntime() override;

        [[nodiscard]] RenderRuntimeResult Start();
        [[nodiscard]] RenderShutdownResult Stop();

        RenderFramePublishResult TryPublishFrameSet(
            std::unique_ptr<const RenderSceneUpdateBatch> sceneUpdate,
            std::unique_ptr<const RenderFramePacketV5> frameV5);
        RenderResizeResult RequestResize(const HAL::NativeSurfaceDesc& surface);
        [[nodiscard]] RenderDiagnosticsSnapshot
            GetDiagnosticsSnapshot() const;
        [[nodiscard]] std::shared_ptr<const RenderDiagnosticsSnapshot>
            AcquireDiagnosticsSnapshot() const noexcept;
        [[nodiscard]] std::shared_ptr<const RenderDiagnosticsSnapshot>
        WaitForDiagnosticsChange(uint64 observedPublicationSequence,
                                 std::chrono::steady_clock::time_point deadline) const;
        [[nodiscard]] RenderRuntimeResult GetLastRuntimeResult() const;
        [[nodiscard]] RenderShutdownResult GetLastShutdownResult() const;
        [[nodiscard]] bool IsReady() const;
        /**
         * @brief Enter the terminal completion-only drain and wake its owner.
         *
         * The first successful call seals every Update-side publication path.
         * From then until Stop(), owner wakes only poll/retire completion and
         * publish immutable diagnostics; they never acquire scene, frame,
         * upload, release, or resize work.
         */
        [[nodiscard]] bool RequestCompletionPump() noexcept;
        /**
         * @brief Wake the Render owner for one ordinary completion poll.
         *
         * Unlike RequestCompletionPump(), this does not seal publication or
         * enter the terminal completion-only drain.  Scene/frame/resource
         * publication remains available after the owner has polled and
         * retired completed GPU work.
         */
        [[nodiscard]] bool RequestCompletionPoll() noexcept;
        /**
         * @brief Publish one explicit GPUScene culling qualification request.
         *
         * This is a one-shot, publication-safe control path. It does not seal
         * normal frame publication and it never performs completion polling.
         */
        [[nodiscard]] bool RequestGPUSceneCullingQualificationCapture() noexcept;
        /** @brief Publish one explicit Direct Opaque readback qualification request. */
        [[nodiscard]] bool RequestDirectOpaqueRasterReadbackQualificationCapture()
            noexcept;
        /** @brief Publish one complete RenderQuality bundle request to the owner. */
        [[nodiscard]] bool RequestQualificationCaptureBundle() noexcept;
        /** @brief Publish one fixed performance-session request to the owner. */
        [[nodiscard]] bool RequestRenderQualityPerformanceSession() noexcept;
        /** @brief Publish one explicit physical-exposure qualification probe request. */
        [[nodiscard]] bool RequestExposureQualificationProbe() noexcept;
        /** @brief Publish one explicit GTAO visibility probe request. */
        [[nodiscard]] bool RequestAmbientOcclusionQualificationProbe() noexcept;
        /** @brief Publish one explicit Toon lighting/outline probe request. */
        [[nodiscard]] bool RequestToonOutlineQualificationProbe() noexcept;
        /** @brief Publish one explicit Hi-Z reflection route-mask probe request. */
        [[nodiscard]] bool RequestHiZReflectionQualificationProbe() noexcept;
        /** @brief Read the immutable one-shot Render-owner admission result. */
        [[nodiscard]] RenderToonOutlineQualificationRequestResult
        GetToonOutlineQualificationProbeRequestResult() const noexcept;
        /** @brief Read the exact-frame Render-owner admission result for Hi-Z. */
        [[nodiscard]] RenderHiZReflectionQualificationRequestResult
        GetHiZReflectionQualificationProbeRequestResult() const noexcept;

        RenderResourceReserveResult ReserveResource(
            AssetId assetId,
            RenderResourceKind kind) noexcept override;
        RenderUploadEnqueueResult TryEnqueueUpload(
            const ResourceUploadRequestRef& request) noexcept override;
        RenderReleaseResult RequestRelease(
            RenderResourceHandle handle) noexcept override;
        [[nodiscard]] RenderResourceStatus QueryResourceStatus(
            RenderResourceHandle handle) const noexcept override;
        [[nodiscard]] bool IsAvailableForRendering(
            RenderResourceHandle handle) const noexcept override;

        RenderPumpDecision PumpOnce() noexcept override;
        void WaitForWork() noexcept override;
        void Wake() noexcept override;
        void OnUnhandledExecutorException() noexcept override;

    private:
        friend struct RenderThreadRuntimeTestAccess;

        enum class StartupResolution : uint8
        {
            Pending = 0,
            RenderCompleted = 1,
            TimedOut = 2
        };

        using SurfaceControlMailbox =
            BasicRenderControlMailbox<HAL::NativeSurfaceDesc,
                                      HAL::NativeSurfaceDesc>;

        static void GatewayPublicationThunk(
            void* context,
            RenderGatewayPublicationPath path) noexcept;
        static void RuntimeFatalThunk(void* context,
                                      const char* message) noexcept;

        [[nodiscard]] bool IsConfigurationValid() const noexcept;
        void RecordIncompatibleSurfaceDrop(uint64 sequence);
        [[nodiscard]] bool IsSurfaceValid(
            const HAL::NativeSurfaceDesc& surface) const noexcept;
        [[nodiscard]] bool IsRunningForPublication() const noexcept;
        [[nodiscard]] bool IsShuttingDownForPublication() const noexcept;
        [[nodiscard]] HAL::NativeSurfaceDesc GetCurrentSurfaceSnapshot() const;
        void NotifyExecutor() noexcept;
        void TransitionTo(RenderLifecycleState lifecycle,
                          const char* message);
        [[nodiscard]] bool TryClaimTerminalResult(
            const RenderRuntimeResult& result);
        [[nodiscard]] bool TryClaimTerminalResultLocked(
            const RenderRuntimeResult& result);
        [[nodiscard]] bool HasTerminalResult() const;
        void SealPublication() noexcept;
        void SealPublicationLocked() noexcept;
        void StoreRuntimeResult(RenderRuntimeResult result);
        void StoreShutdownResult(RenderShutdownResult result);
        void StoreShutdownResultAndRecordFailure(
            RenderShutdownResult result);
        void RecordFailure(const RenderRuntimeResult& result);
        void PublishDiagnostics();
        void PopulateTeardownDiagnosticsOnRenderThread();
        [[noreturn]] void TerminateAfterFatalDiagnostics();
        RenderPumpDecision InitializeOnRenderThread();
        RenderPumpDecision FinishTimedOutStartupOnRenderThread();
        RenderPumpDecision StopOnRenderThread();
        RenderPumpDecision FailOnRenderThread(RenderRuntimeResult result);
        [[nodiscard]] bool ProcessUploadsOnRenderThread();
        [[nodiscard]] RenderRuntimeResult
            QueryConsumerRuntimeStatusOnRenderThread() const;
        void DiscardPendingWorkOnRenderThread(
            RenderTeardownMode mode) noexcept;
        void ResolveToonOutlineQualificationProbeRequestOnRenderThread();
        void RejectPendingToonOutlineQualificationProbeForShutdown() noexcept;
        void ResolveHiZReflectionQualificationProbeRequestOnRenderThread(
            uint64 targetFrameSequence);
        void RejectPendingHiZReflectionQualificationProbeForShutdown() noexcept;
        [[nodiscard]] bool
        ConsumeQualificationCaptureBundleRequestOnRenderThread() noexcept;
        void RetireQualificationCaptureBundleRequestOnRenderThread() noexcept;

        RenderRuntimeConfig m_config;
        HAL::NativeSurfaceDesc m_initialSurface;
        RenderExecutorKind m_executorKind = RenderExecutorKind::None;
        std::unique_ptr<IRenderExecutor> m_executor;
        std::unique_ptr<IRenderFrameConsumer> m_consumer;
        std::unique_ptr<IRenderRuntimeFactory> m_factory;
        std::shared_ptr<IRenderRuntimeLifecycleHook> m_lifecycleHook;
        std::shared_ptr<IRenderFatalPolicy> m_fatalPolicy;
        std::shared_ptr<IRenderPublicationHook> m_publicationHook;
        std::shared_ptr<IRenderWaitHook> m_waitHook;
        std::shared_ptr<IRenderMonotonicClock> m_clock;
        std::shared_ptr<IRenderFrameAcquireHook> m_frameAcquireHook;
        std::unique_ptr<RenderFrameMailboxV5> m_frameMailboxV5;
        // Only the newest packet can be acquired. Its publication stamp is
        // protected by m_publicationMutex until transferred to the render owner.
        std::chrono::steady_clock::time_point m_latestPublishedAt{};
        struct FrameHandoff
        {
            std::chrono::steady_clock::time_point published;
            std::chrono::steady_clock::time_point acquired;
        };
        FrameHandoff m_pendingHandoff{};
        // Render-thread-only carry retained until its required scene revision
        // has been applied from the reliable update channel.
        std::unique_ptr<const RenderFramePacketV5> m_pendingFrameV5;
        std::unique_ptr<RenderSceneUpdateQueue> m_sceneUpdateQueue;
        RenderSceneDatabase m_renderSceneDatabase;
        // History loss requests a checkpoint without suspending the FIFO.
        // Published reset progress is protected by m_publicationMutex.
        std::atomic<uint64> m_sceneHistoryGapRevision{0};
        uint64 m_lastPublishedFullResetRevision = 0;
        bool m_sceneCheckpointRequired = false;
        std::unique_ptr<SurfaceControlMailbox> m_controlMailbox;
        std::unique_ptr<RenderResourceGateway> m_resourceGateway;
        RenderDiagnosticsPublisher m_diagnosticsPublisher;
        RenderThreadGuard m_renderThreadGuard;

        std::atomic<RenderLifecycleState> m_lifecycle =
            RenderLifecycleState::Stopped;
        std::atomic<StartupResolution> m_startupResolution =
            StartupResolution::Pending;
        std::atomic<bool> m_startupAttempted = false;
        std::atomic<bool> m_started = false;
        std::atomic<bool> m_joined = false;
        std::atomic<bool> m_wakePending = false;
        std::atomic<bool> m_completionOnlyDrainActive = false;
        std::atomic<bool> m_publicationSealed = false;
        std::atomic<bool> m_ownerFatalPending = false;
        std::atomic<bool> m_gpuSceneCullingQualificationRequestIssued = false;
        std::atomic<bool> m_gpuSceneCullingQualificationRequestPending = false;
        std::atomic<bool> m_directOpaqueRasterReadbackQualificationRequestIssued =
            false;
        std::atomic<bool> m_directOpaqueRasterReadbackQualificationRequestPending =
            false;
        // This latch covers queued, armed, and GPU in-flight bundle capture.
        // It is released only after a consumer rejection or a concrete bridge
        // terminal state, never merely because the Render owner dequeued it.
        std::atomic<bool> m_qualificationCaptureBundleRequestIssued = false;
        std::atomic<bool> m_qualificationCaptureBundleRequestPending = false;
        std::atomic<bool> m_qualityPerformanceRequestIssued = false;
        std::atomic<bool> m_qualityPerformanceRequestPending = false;
        std::atomic<bool> m_exposureQualificationProbeRequestIssued = false;
        std::atomic<bool> m_exposureQualificationProbeRequestPending = false;
        std::atomic<bool> m_ambientOcclusionQualificationProbeRequestIssued =
            false;
        std::atomic<bool> m_ambientOcclusionQualificationProbeRequestPending =
            false;
        std::atomic<bool> m_toonOutlineQualificationProbeRequestIssued = false;
        std::atomic<bool> m_toonOutlineQualificationProbeRequestPending = false;
        std::atomic<bool> m_hiZReflectionQualificationProbeRequestIssued = false;
        std::atomic<bool> m_hiZReflectionQualificationProbeRequestPending = false;
        std::atomic<RenderToonOutlineQualificationRequestState>
            m_toonOutlineQualificationProbeRequestState =
                RenderToonOutlineQualificationRequestState::NotRequested;
        std::atomic<RenderHiZReflectionQualificationRequestState>
            m_hiZReflectionQualificationProbeRequestState =
                RenderHiZReflectionQualificationRequestState::NotRequested;
        std::atomic<uint64>
            m_hiZReflectionQualificationProbeTargetFrameSequence = 0;

        mutable std::mutex m_stateMutex;
        std::timed_mutex m_startupArbitrationMutex;
        std::condition_variable m_startupCv;
        bool m_startupAcknowledged = false;
        bool m_terminalResultClaimed = false;
        RenderRuntimeResult m_lastRuntimeResult{};
        RenderShutdownResult m_lastShutdownResult{};
        RenderDiagnosticsSnapshot m_diagnosticsState{};

        // Startup arbitration precedes publication and state; publication
        // precedes state or a transport lock. Release-queue fatal callbacks
        // drop the queue lock before reaching state while publication remains
        // held. No state, wait, or transport owner may re-enter publication.
        mutable std::mutex m_publicationMutex;
        HAL::NativeSurfaceDesc m_currentSurface;
        uint64 m_latestResizeGeneration = 0;
        // The descriptor remains pending while the owner tries to apply it.
        // Frame publication uses it to keep only views the new surface can use.
        std::optional<HAL::NativeSurfaceDesc> m_pendingResizeSurface;
        // Serialized with frame publication. Frames at or below this sequence
        // were authored for the surface superseded by the pending resize.
        uint64 m_pendingResizeFrameSequenceCutoff = 0;
        // Render-thread-only resize awaiting its next native attempt. A
        // newer mailbox value replaces it, with that value's publication cutoff.
        struct PendingSurfaceApplication
        {
            HAL::NativeSurfaceDesc surface;
            uint64 frameSequenceCutoff = 0;
            std::chrono::steady_clock::time_point retryAt{};
        };
        std::optional<PendingSurfaceApplication> m_pendingSurfaceApplication;
        // Render-thread-only compatibility barrier for the active surface.
        uint64 m_surfaceFrameSequenceCutoff = 0;
        // Protected by m_publicationMutex. The one-shot Toon request belongs
        // to the first frame published strictly after this linearization
        // point; an older published or carried packet must not consume it.
        uint64 m_toonOutlineQualificationProbePublishedBaseline = 0;
        // Protected by m_publicationMutex. The Hi-Z request belongs to the
        // first consumable frame published strictly after this sequence.
        uint64 m_hiZReflectionQualificationProbePublishedBaseline = 0;

        std::mutex m_waitMutex;
        std::condition_variable m_waitCv;

        std::atomic<uint64> m_publicationSequence = 0;
        std::atomic<uint64> m_pumpIterationCount = 0;
        std::atomic<uint64> m_idleWaitCount = 0;
        std::atomic<uint64> m_lastPublishedFrameSequence = 0;
        std::atomic<uint64> m_lastAcquiredFrameSequence = 0;
        std::atomic<uint64> m_lastAppliedFrameSequence = 0;
        std::atomic<uint64> m_lastSubmittedFrameSequence = 0;
        std::atomic<uint64> m_lastPresentedFrameSequence = 0;
        std::atomic<uint64> m_gpuCompletedSceneRevision = 0;
        std::atomic<uint64> m_frameReplacementCount = 0;
        std::atomic<uint64> m_surfaceIncompatibleFrameDropCount = 0;
        std::atomic<uint64> m_invalidFrameCount = 0;
        std::atomic<uint64> m_outOfOrderFrameCount = 0;
        std::atomic<uint64> m_resizeAcceptedCount = 0;
        std::atomic<uint64> m_resizeCoalescedCount = 0;
        std::atomic<uint64> m_resizeRejectedCount = 0;
        std::atomic<uint64> m_uploadAcceptedCount = 0;
        std::atomic<uint64> m_uploadPressureCount = 0;
        std::atomic<uint64> m_uploadCompletedCount = 0;
        std::atomic<uint64> m_uploadFailedCount = 0;
        std::atomic<uint64> m_releaseAcceptedCount = 0;
        std::atomic<uint64> m_releaseDequeuedCount = 0;
        std::atomic<uint64> m_releaseCompletedCount = 0;
        std::atomic<uint64> m_releaseStaleCount = 0;
    };
} // namespace RVX
