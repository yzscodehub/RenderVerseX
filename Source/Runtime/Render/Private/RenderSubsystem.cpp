/**
 * @file RenderSubsystem.cpp
 * @brief RenderSubsystem implementation
 */

#include "Render/RenderSubsystem.h"
#include "Context/RenderContextInternal.h"
#include "Context/RenderFrameTimingHistory.h"
#include "Core/Diagnostics/Trace.h"
#include "Core/Hash/SHA256.h"
#include "Core/Log.h"
#include "Graph/RenderSetupRecorder.h"
#include "RayTracing/DiffuseGICompletion.h"
#include "Render/Context/RenderContext.h"
#include "Render/Renderer/RenderScene.h"
#include "Render/Renderer/SceneRenderer.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderRetirementQueue.h"
#include "Resources/RenderSubmissionTracker.h"
#include "Resources/RenderUploadAdmission.h"
#include "Resources/RenderUploadProcessor.h"
#include "Runtime/DedicatedRenderExecutor.h"
#include "Runtime/RenderThreadPlatform.h"
#include "Runtime/RenderThreadRuntime.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace RVX
{

namespace
{
    class ClearPresentFrameConsumer final : public IRenderFrameConsumer,
                                            public NonMovable
    {
    public:
        explicit ClearPresentFrameConsumer(
            ShaderProgramProviderFactory shaderProgramProviderFactory,
            std::shared_ptr<RenderWorkBudget> workBudget)
            : m_shaderProgramProviderFactory(
                  std::move(shaderProgramProviderFactory))
            , m_workBudget(std::move(workBudget))
        {
        }

        RenderRuntimeResult Initialize(
            const RenderRuntimeConfig& config,
            const HAL::NativeSurfaceDesc& surface,
            RenderResourceStatusTable& statusTable) override
        {
            m_startupTraceContext = config.startupTraceContext;
            m_retainGpuFrameTimingSamples = config.retainGpuFrameTimingSamples;
            m_captureGraphSetupTiming = config.captureGraphSetupTiming;
            m_sampleFrameMemory = config.sampleFrameMemory;
            RenderRuntimeResult result;
            m_workerObservation = config.workerObservation;
            if (m_workerObservation != RenderWorkerObservation::Disabled)
            {
                const bool supportedMode =
                    m_workerObservation == RenderWorkerObservation::DefaultPriority ||
                    m_workerObservation == RenderWorkerObservation::NormalPriority ||
                    m_workerObservation == RenderWorkerObservation::PerformanceClass;
                if (!supportedMode || !m_captureGraphSetupTiming || !CaptureRenderWorkerSample().available)
                {
                    result.code = RenderRuntimeCode::InvalidConfiguration;
                    result.message = "The requested render-worker observation is unavailable";
                    return result;
                }
            }
            // This consumer is created by the dedicated executor. Only this
            // worker may change its own scheduling preference.
            if (config.RequestsNormalWorkerPriority())
            {
                if (TryUseNormalRenderWorkerPriority())
                {
                    RVX_CORE_INFO("Render worker running at normal thread priority");
                }
                else if (m_workerObservation != RenderWorkerObservation::Disabled)
                {
                    result.code = RenderRuntimeCode::InvalidConfiguration;
                    result.message = "The requested render-worker priority is unavailable";
                    return result;
                }
                else
                {
                    RVX_CORE_WARN("Render worker could not confirm normal thread priority");
                }
            }
            m_workerBudget.Reset(m_workerObservation == RenderWorkerObservation::Disabled
                ? config.performanceCoreBudgetNanoseconds : 0);
            if (m_workerObservation == RenderWorkerObservation::PerformanceClass)
            {
                if (!TryPreferPerformanceRenderCores())
                {
                    result.code = RenderRuntimeCode::InvalidConfiguration;
                    result.message = "The requested performance-class CPU sets are unavailable";
                    return result;
                }
                RVX_CORE_INFO("Render worker selected performance-class CPU sets");
            }
            RHIBackendType backend = config.backendType;
            if (backend == RHIBackendType::Auto)
            {
                backend = SelectBestBackend();
            }
            result.backend = backend;
            result.surfaceGeneration = surface.generation;
            if (!IsNativeSurfaceValidFor(surface, backend))
            {
                result.code = RenderRuntimeCode::InvalidSurface;
                result.message = "Initial surface is invalid for the selected backend";
                return result;
            }

            m_context = std::make_unique<RenderContext>();
            RenderContextConfig contextConfig;
            contextConfig.backendType = backend;
            contextConfig.enableValidation = config.enableValidation;
            contextConfig.enableGPUValidation = config.enableGPUValidation;
            contextConfig.allowSoftwareAdapter =
                config.allowSoftwareAdapter;
            contextConfig.swapChain = config.swapChain;
            contextConfig.frameBuffering = config.frameBuffering;
            contextConfig.appName = "RenderVerseX";
            if (!m_context->Initialize(contextConfig, surface))
            {
                m_context.reset();
                result.code = RenderRuntimeCode::DeviceCreationFailed;
                result.message = "Render device creation failed";
                return result;
            }
            if (!m_context->CreateSwapChain(surface))
            {
                m_context->Shutdown();
                m_context.reset();
                result.code = RenderRuntimeCode::SurfaceCreationFailed;
                result.message = "Render surface creation failed";
                return result;
            }

            RenderSubmissionTracker* submissionTracker =
                RenderContextInternalAccess::GetSubmissionTracker(*m_context);
            if (submissionTracker == nullptr ||
                !m_retirementQueue.Initialize(submissionTracker) ||
                !m_resourceRegistry.Initialize(&statusTable,
                                               &m_retirementQueue) ||
                !m_uploadProcessor.Initialize(m_context->GetDevice(),
                                              &statusTable,
                                              &m_resourceRegistry,
                                              submissionTracker))
            {
                m_resourceRegistry.Shutdown();
                m_context->Shutdown();
                m_context.reset();
                result.code = RenderRuntimeCode::DeviceCreationFailed;
                result.message = "Render resource runtime initialization failed";
                return result;
            }
            m_uploadProcessor.SetWorkBudget(m_workBudget);

            std::unique_ptr<IShaderProgramProvider> shaderProgramProvider =
                m_shaderProgramProviderFactory
                ? m_shaderProgramProviderFactory()
                : nullptr;
            if (!shaderProgramProvider)
            {
                m_uploadProcessor.Shutdown();
                m_resourceRegistry.Shutdown();
                m_context->Shutdown();
                m_context.reset();
                result.code = RenderRuntimeCode::DeviceCreationFailed;
                result.message =
                    "Render shader program provider is unavailable";
                return result;
            }

            m_sceneRenderer = std::make_unique<SceneRenderer>(
                std::move(shaderProgramProvider));
            m_sceneRenderer->SetExecutionBuildIdentity(
                config.executionBuildIdentity);
            m_sceneRenderer->Initialize(m_context.get(),
                                        &m_resourceRegistry,
                                        &m_retirementQueue,
                                        config.graphicsOnlyForPassDiagnostics,
                                        m_workBudget);
            if (!m_sceneRenderer->IsInitialized())
            {
                m_sceneRenderer.reset();
                m_uploadProcessor.Shutdown();
                m_resourceRegistry.Shutdown();
                m_context->Shutdown();
                m_context.reset();
                result.code = RenderRuntimeCode::DeviceCreationFailed;
                result.message = "Packet renderer initialization failed";
                return result;
            }
            m_sceneRenderer->SetSurfaceCompatibilityKey(surface.generation);

            result.code = RenderRuntimeCode::Running;
            return result;
        }

        RenderRuntimeResult ApplySurface(
            const HAL::NativeSurfaceDesc& surface) override
        {
            RenderRuntimeResult result;
            result.code = RenderRuntimeCode::Running;
            result.backend = m_context != nullptr && m_context->GetDevice() != nullptr
                                 ? m_context->GetDevice()->GetBackendType()
                                 : RHIBackendType::None;
            result.surfaceGeneration = surface.generation;
            if (m_context == nullptr || m_context->GetDevice() == nullptr ||
                !IsNativeSurfaceValidFor(surface, result.backend))
            {
                result.code = RenderRuntimeCode::InvalidSurface;
                result.message = "Surface update is invalid";
                return result;
            }

            const auto updateKind = m_context->ClassifyNativeSurfaceUpdate(surface);
            if (updateKind == HAL::NativeSurfaceUpdateKind::MetadataOnly)
            {
                // No native allocation changed. Never manufacture a backend
                // resize receipt or consume a presentation image for a DPI edit.
                if (!m_context->UpdateSurfaceMetadata(surface))
                {
                    auto failure = MakeDeviceRuntimeResult();
                    failure.surfaceGeneration = surface.generation;
                    if (failure.code == RenderRuntimeCode::Running)
                    {
                        failure.code = RenderRuntimeCode::SurfaceNotReady;
                        failure.message = "Native surface metadata update deferred";
                    }
                    return failure;
                }
                m_sceneRenderer->SetSurfaceCompatibilityKey(surface.generation);
                return result;
            }
            auto applied = RHISwapChainResizeResult::Failed;
            if (updateKind == HAL::NativeSurfaceUpdateKind::Resize)
            {
                if (m_preparedResizeGeneration != surface.generation)
                {
                    if (!m_context->WaitForSurfaceGeneration())
                    {
                        auto failure = MakeDeviceRuntimeResult();
                        failure.surfaceGeneration = surface.generation;
                        if (failure.code == RenderRuntimeCode::Running)
                        {
                            failure.code = RenderRuntimeCode::OwnershipViolation;
                            failure.message = "Surface generation completion was lost";
                        }
                        return failure;
                    }
                    if (m_sceneRenderer != nullptr)
                    {
                        m_sceneRenderer->PrepareForSwapChainResize();
                    }
                    static_cast<void>(m_retirementQueue.Poll());
                    m_preparedResizeGeneration = surface.generation;
                }
                applied = m_context->TryResizeSwapChain(surface);
            }
            else if (updateKind == HAL::NativeSurfaceUpdateKind::Replace &&
                     m_context->GetDevice()->SupportsSurfaceRebind(
                         m_context->GetSurface(), surface))
            {
                if (!m_context->WaitForSurfaceGeneration())
                {
                    auto failure = MakeDeviceRuntimeResult();
                    failure.surfaceGeneration = surface.generation;
                    if (failure.code == RenderRuntimeCode::Running)
                    {
                        failure.code = RenderRuntimeCode::OwnershipViolation;
                        failure.message = "Surface generation completion was lost";
                    }
                    return failure;
                }
                if (m_sceneRenderer != nullptr)
                {
                    m_sceneRenderer->PrepareForSwapChainResize();
                }
                static_cast<void>(m_retirementQueue.Poll());
                applied = m_context->CreateSwapChain(surface)
                    ? RHISwapChainResizeResult::Applied : RHISwapChainResizeResult::Failed;
            }
            else if (m_pendingClearGeneration == surface.generation &&
                     m_context->GetSurface().generation == surface.generation &&
                     HAL::HasSameNativeSurfaceProperties(m_context->GetSurface(), surface))
            {
                // The native resize has committed already. Retry acquisition,
                // or rebuild a chain reported out of date during the clear.
                applied = m_context->NeedsSwapChainRecreation()
                    ? RecreateSwapChain() : RHISwapChainResizeResult::Applied;
            }
            if (applied != RHISwapChainResizeResult::Applied)
            {
                auto failure = MakeDeviceRuntimeResult();
                failure.surfaceGeneration = surface.generation;
                if (failure.code == RenderRuntimeCode::Running)
                {
                    if (applied == RHISwapChainResizeResult::Retry)
                    {
                        failure.code = RenderRuntimeCode::SurfaceNotReady;
                        failure.message = "Native resize deferred";
                    }
                    else
                    {
                        failure.code = RenderRuntimeCode::SurfaceCreationFailed;
                        failure.message = "Surface update could not be applied";
                    }
                }
                return failure;
            }
            m_preparedResizeGeneration = 0;
            m_pendingClearGeneration = surface.generation;
            m_sceneRenderer->SetSurfaceCompatibilityKey(surface.generation);
            // Old packets cannot be used to verify the resized surface.
            result = PresentDeterministicClear(surface.generation);
            RenderContextInternalAccess::RecordResizeClear(
                *m_context, result.code == RenderRuntimeCode::SurfaceNotReady);
            if (result.code == RenderRuntimeCode::Running)
            {
                m_pendingClearGeneration = 0;
            }
            return result;
        }

        void ProcessRelease(RenderResourceHandle handle) override
        {
            m_uploadProcessor.ProcessRelease(handle);
        }

        void ProcessUpload(ResourceUploadRequestRef request) override
        {
            SubmitUpload(std::move(request), nullptr);
        }

        RenderUploadAdmission PrepareUpload(const ResourceUploadRequest& request) override
        {
            auto admission = m_uploadProcessor.PrepareUpload(request);
            if (admission.result == RenderBudgetResult::Busy)
                ++m_deferredUploads;
            return admission;
        }

        void ProcessBudgetedUpload(ResourceUploadRequestRef request,
                                   RenderUploadAdmission admission) override
        {
            SubmitUpload(std::move(request), &admission);
        }

        void SubmitUpload(ResourceUploadRequestRef request, RenderUploadAdmission* admission)
        {
            if (!request)
                return;
            const uint64 sequence = request->GetSequence();
            const uint64 sourceRevision = request->GetSourceRevision();
            const uint64 bytes = request->GetDerivedPayloadBytes();
            const RenderResourceKind kind = request->GetKind();
            const RenderUploadProcessCode result = admission
                ? m_uploadProcessor.ProcessBudgetedUpload(std::move(request), std::move(*admission))
                : m_uploadProcessor.ProcessUpload(std::move(request));
            if (result == RenderUploadProcessCode::BudgetExceeded)
                ++m_deniedUploads;
            if (result == RenderUploadProcessCode::Accepted)
            {
                Diagnostics::RecordTraceInstant(
                    m_startupTraceContext,
                    "UploadSubmitted",
                    {{"requestSequence", sequence},
                     {"sourceRevision", sourceRevision},
                     {"bytes", bytes},
                     {"kind", static_cast<uint64>(kind)}});
            }
        }

        RenderRuntimeResult ConsumeFrameV5(
            const RenderFramePacketV5& packet,
            const RenderSceneDatabase& scene) override
        {
            RenderRuntimeResult result;
            result.code = RenderRuntimeCode::Running;
            result.frameSequence = packet.GetHeader().sequence;
            if (m_context == nullptr || !m_context->HasSwapChain())
            {
                result.code = RenderRuntimeCode::SurfaceCreationFailed;
                result.message = "Cannot consume a v5 frame without a surface";
                return result;
            }
            if (m_sceneRenderer == nullptr)
            {
                result.code = RenderRuntimeCode::OwnershipViolation;
                result.message = "Packet renderer is unavailable";
                return result;
            }

            if (m_context->NeedsSwapChainRecreation())
            {
                const auto rebuilt = RecreateSwapChain();
                if (rebuilt == RHISwapChainResizeResult::Failed)
                {
                    result = MakeDeviceRuntimeResult();
                    if (result.code == RenderRuntimeCode::Running)
                    {
                        result.code = RenderRuntimeCode::OwnershipViolation;
                        result.message =
                            "Presentation surface recreation failed to retire the previous back buffers";
                    }
                    return result;
                }
                if (rebuilt != RHISwapChainResizeResult::Applied || m_context->NeedsSwapChainRecreation())
                {
                    result.code = RenderRuntimeCode::SurfaceNotReady;
                    result.message = "The native presentation surface is unavailable";
                    return result;
                }
            }

            bool lowerClassAtBothEnds = m_workerBudget.Enabled() && IsRenderWorkerOnLowerClass();
            const auto acceptedFrameStart = std::chrono::steady_clock::now();
            std::shared_ptr<RenderSetupTiming> setup;
            std::optional<RenderSetupRecorder> recorder;
            if (m_captureGraphSetupTiming)
            {
                setup = std::make_shared<RenderSetupTiming>();
                setup->sourceFrameSequence = packet.GetHeader().sequence;
                setup->measurements.reserve(224);
                setup->performanceClassSelected =
                    m_workerObservation == RenderWorkerObservation::PerformanceClass;
                setup->normalPriorityRequested = setup->performanceClassSelected ||
                    m_workerObservation == RenderWorkerObservation::NormalPriority;
                recorder.emplace(*setup, m_workerObservation == RenderWorkerObservation::Disabled
                    ? nullptr : &CaptureRenderWorkerSample);
                RenderSetupRecorder::ObserveWorker(RenderSetupWorkerPoint::Apply);
            }
            const auto frameApplyStart = acceptedFrameStart;
            const RenderFrameApplyResult applyResult =
                m_sceneRenderer->ApplyFrameV5(packet,
                                              scene,
                                              m_resourceRegistry);
            RenderCpuFramePhaseDurations phases;
            phases.frameApply = ElapsedNanoseconds(frameApplyStart);
            if (!applyResult.IsApplied())
            {
                result.code = RenderRuntimeCode::RenderGraphValidationFailed;
                result.message =
                    "v5 frame or persistent RenderScene was rejected before recording, code=" +
                    std::to_string(static_cast<uint32>(applyResult.code));
                return result;
            }
            std::chrono::steady_clock::time_point presentReturned{};
            result = PresentAcceptedFrame(
                packet.GetHeader().sequence,
                m_context->GetSurface().generation,
                packet.GetCaptureRequest(),
                phases,
                presentReturned,
                lowerClassAtBothEnds);
            if (recorder)
                RenderSetupRecorder::ObserveWorker(RenderSetupWorkerPoint::End);
            recorder.reset();
            if (result.code == RenderRuntimeCode::Running &&
                !result.submissionNotPresented)
            {
                phases.acceptedFrameTotal =
                    ElapsedNanoseconds(acceptedFrameStart);
                RenderCpuFrameTimingDiagnostics timing;
                timing.sourceFrameSequence = packet.GetHeader().sequence;
                timing.requiredSceneRevision =
                    packet.GetHeader().requiredSceneRevision;
                timing.appliedSceneRevision = scene.GetRevision();
                if (m_lastCpuFrameTiming.sourceFrameSequence != 0 &&
                    timing.sourceFrameSequence - 1 == m_lastCpuFrameTiming.sourceFrameSequence &&
                    result.surfaceGeneration == m_previousPresentSurfaceGeneration &&
                    presentReturned > m_previousPresentReturned)
                {
                    timing.presentIntervalNanoseconds = static_cast<uint64>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            presentReturned - m_previousPresentReturned).count());
                }
                m_previousPresentReturned = presentReturned;
                m_previousPresentSurfaceGeneration = result.surfaceGeneration;
                if (m_workerBudget.Enabled())
                {
                    // Visibility is nested inside frameApply. Exclude surface
                    // acquisition, queue submission, vertical sync and Present.
                    const uint64 work = phases.frameApply + phases.renderPrepare + phases.policy +
                        phases.graphBuild + phases.graphCompile + phases.graphRealizeRecord;
                    if (m_workerBudget.Observe(work, timing.presentIntervalNanoseconds != 0,
                                               lowerClassAtBothEnds))
                    {
                        const bool selected = TryPreferPerformanceRenderCores();
                        RVX_CORE_INFO("Render worker exceeded its CPU budget on lower-class cores "
                                      "for three consecutive frames at sequence {}. Performance CPU sets {}",
                                      timing.sourceFrameSequence, selected ? "selected" : "unavailable");
                    }
                }
                timing.phases = DiagnosticValue<RenderCpuFramePhaseDurations>::Available(
                    phases);
                timing.graphSetup = std::move(setup);
                if (m_sampleFrameMemory)
                {
                    const auto* device = m_context->GetDevice();
                    timing.memoryQuerySupported = device && device->GetCapabilities().supportsMemoryBudgetQuery;
                    if (timing.memoryQuerySupported && timing.sourceFrameSequence % 30u == 0u)
                    {
                        const auto memoryQueryBegin = std::chrono::steady_clock::now();
                        const RHIMemoryStats memory = device->GetMemoryStats();
                        timing.memoryQueryNanoseconds = ElapsedNanoseconds(memoryQueryBegin);
                        timing.deviceLocalBudgetBytes = memory.budgetBytes;
                        timing.deviceLocalUsageBytes = memory.currentUsageBytes;
                    }
                }
                m_lastCpuFrameTiming = std::move(timing);

                RenderQualityPerformanceCpuTiming performanceTiming;
                performanceTiming.extraction =
                    RenderQualityPerformanceDuration::Available(
                        packet.GetExtractionDiagnostics()
                            .extractionDurationNanoseconds);
                performanceTiming.visibilityAndDrawPlanning =
                    RenderQualityPerformanceDuration::Available(
                        phases.visibilityAndDrawPlanning);
                performanceTiming.frameApply =
                    RenderQualityPerformanceDuration::Available(
                        phases.frameApply);
                performanceTiming.frameBeginAcquire =
                    RenderQualityPerformanceDuration::Available(
                        phases.frameBeginAcquire);
                performanceTiming.renderPrepare =
                    RenderQualityPerformanceDuration::Available(
                        phases.renderPrepare);
                performanceTiming.policy =
                    RenderQualityPerformanceDuration::Available(
                        phases.policy);
                performanceTiming.graphBuild =
                    RenderQualityPerformanceDuration::Available(
                        phases.graphBuild);
                performanceTiming.graphCompile =
                    RenderQualityPerformanceDuration::Available(
                        phases.graphCompile);
                performanceTiming.graphRealizeRecord =
                    RenderQualityPerformanceDuration::Available(
                        phases.graphRealizeRecord);
                performanceTiming.frameEndSubmit =
                    RenderQualityPerformanceDuration::Available(
                        phases.frameEndSubmit);
                performanceTiming.present =
                    RenderQualityPerformanceDuration::Available(
                        phases.present);
                performanceTiming.acceptedFrameTotal =
                    RenderQualityPerformanceDuration::Available(
                        phases.acceptedFrameTotal);
                static_cast<void>(
                    m_sceneRenderer->RecordRenderQualityPerformanceCpuTiming(
                        packet.GetViewFamily().identity,
                        performanceTiming));
            }
            return result;
        }

        bool RequestGPUSceneCullingQualificationCapture() override
        {
            return m_sceneRenderer != nullptr &&
                   m_sceneRenderer->ArmGPUSceneCullingQualificationCapture();
        }

        bool RequestDirectOpaqueRasterReadbackQualificationCapture() override
        {
            return m_sceneRenderer != nullptr &&
                   m_sceneRenderer
                       ->ArmDirectOpaqueRasterReadbackQualificationCapture();
        }

        bool RequestQualificationCaptureBundle() override
        {
            return m_sceneRenderer != nullptr &&
                   m_sceneRenderer->ArmQualificationCaptureBundle();
        }

        [[nodiscard]] bool IsQualificationCaptureBundleTerminal()
            const noexcept override
        {
            if (m_sceneRenderer == nullptr)
            {
                return false;
            }
            const QualificationCaptureState state =
                m_sceneRenderer->GetQualificationCaptureDiagnostics().state;
            return state == QualificationCaptureState::Completed ||
                   state == QualificationCaptureState::Rejected;
        }

        bool RequestRenderQualityPerformanceSession() override
        {
            return m_sceneRenderer != nullptr &&
                   m_sceneRenderer->ArmRenderQualityPerformanceSession();
        }

        void RejectRenderQualityPerformanceSessionAdmission(
            const char* diagnostic) noexcept override
        {
            if (m_sceneRenderer != nullptr)
            {
                m_sceneRenderer->RejectRenderQualityPerformanceSessionAdmission(
                    diagnostic);
            }
        }

        bool RequestExposureQualificationProbe() override
        {
            return m_sceneRenderer != nullptr &&
                   m_sceneRenderer->ArmExposureQualificationProbe();
        }

        bool RequestAmbientOcclusionQualificationProbe() override
        {
            return m_sceneRenderer != nullptr &&
                   m_sceneRenderer
                       ->ArmAmbientOcclusionQualificationProbe();
        }

        bool RequestToonOutlineQualificationProbe() override
        {
            return m_sceneRenderer != nullptr &&
                   m_sceneRenderer->ArmToonOutlineQualificationProbe();
        }

        bool RequestHiZReflectionQualificationProbe() override
        {
            return m_sceneRenderer != nullptr &&
                   m_sceneRenderer->ArmHiZReflectionQualificationProbe();
        }

        void PollCompletion() override
        {
            static_cast<void>(m_uploadProcessor.PollCompletion());
            RenderGpuFrameTimingSampleBatch graphicsTerminalSpans;
            if (m_context != nullptr)
            {
                // Drain RenderContext's source-bound Graphics prelude-to-
                // terminal samples before any GFX24 per-pass timing owner is allowed to
                // finalize. The session binds source frame + completion value
                // from this batch to the same pass-query owner.
                m_context->PollFrameTiming();
                static_cast<void>(
                    m_context->ConsumeGpuFrameTimingSamples(
                        graphicsTerminalSpans));
                RetainGpuFrameTimingSamples(graphicsTerminalSpans);
            }
            if (m_sceneRenderer != nullptr && m_context != nullptr)
            {
                if (m_workBudget)
                {
                    // Read the uploader first. If the fence signals between
                    // the two checks, its pending flag schedules another poll.
                    m_sceneRenderer->PollGPUSceneBudgetCompletions();
                    RenderContextInternalAccess::PollCompletedFrameGraphExecutions(*m_context);
                }
                if (RenderSubmissionTracker* const tracker =
                        RenderContextInternalAccess::GetSubmissionTracker(
                            *m_context))
                {
                    m_sceneRenderer->PollRenderQualityPerformanceCompletion(
                        *tracker, graphicsTerminalSpans);
                    m_sceneRenderer->PollGPUSceneCullingQualificationCompletion(
                        *tracker);
                }
            }
        }

        void RetireCompleted() override
        {
            static_cast<void>(m_retirementQueue.Poll());
        }

        [[nodiscard]] bool HasPendingCompletionWork() const noexcept override
        {
            return m_uploadProcessor.HasPendingCompletionWork() ||
                   (m_workBudget && m_sceneRenderer && m_sceneRenderer->HasPendingGPUSceneBudgetCompletion()) ||
                   m_retirementQueue.GetDiagnostics().entryCount != 0U ||
                   (m_sceneRenderer != nullptr &&
                    m_sceneRenderer
                        ->HasPendingGPUSceneCullingQualificationCompletion()) ||
                   (m_sceneRenderer != nullptr &&
                    m_sceneRenderer
                        ->HasPendingDirectOpaqueRasterReadbackQualificationCompletion()) ||
                   (m_sceneRenderer != nullptr &&
                    m_sceneRenderer->HasPendingQualificationCaptureCompletion()) ||
                   (m_sceneRenderer != nullptr &&
                    m_sceneRenderer
                        ->HasPendingRenderQualityPerformanceCompletion()) ||
                   (m_sceneRenderer != nullptr &&
                    m_sceneRenderer
                        ->HasPendingExposureQualificationCompletion()) ||
                   (m_sceneRenderer != nullptr &&
                    m_sceneRenderer
                        ->HasPendingAmbientOcclusionQualificationCompletion()) ||
                   (m_sceneRenderer != nullptr &&
                    m_sceneRenderer
                        ->HasPendingToonOutlineQualificationCompletion()) ||
                   (m_sceneRenderer != nullptr &&
                    m_sceneRenderer
                        ->HasPendingHiZReflectionQualificationCompletion());
        }

        void PopulateDiagnostics(
            RenderDiagnosticsSnapshot& outDiagnostics) const override
        {
            PopulateWorkBudget(outDiagnostics.workBudget);
            outDiagnostics.lastCapture = m_lastCaptureResult;
            outDiagnostics.cpuFrameTiming = m_lastCpuFrameTiming;
            PopulateGpuTimingDiagnostics(outDiagnostics);
            if (m_context != nullptr && m_context->GetDevice() != nullptr)
            {
                const RHICapabilities& capabilities =
                    m_context->GetDevice()->GetCapabilities();
                outDiagnostics.adapterName = capabilities.adapterName;
                outDiagnostics.driverVersion = capabilities.driverVersion;
                const std::string capabilityReportJson =
                    ExportRHICapabilityReportJson(
                        BuildRHICapabilityReport(capabilities));
                outDiagnostics.capabilityReportSha256 =
                    Hash::FormatSHA256Digest(
                        Hash::ComputeSHA256(capabilityReportJson));
            }
            // PopulateDiagnostics executes on the RenderThreadRuntime owner
            // thread.  Query the queue here so the value-only sample
            // projection describes an observed retirement state rather than
            // an update-thread default snapshot.
            outDiagnostics.retirement = m_retirementQueue.GetDiagnostics();
            if (m_sceneRenderer == nullptr)
            {
                return;
            }

            PopulateRenderQualityDiagnostics(outDiagnostics);

            const SceneRendererFrameDiagnostics& frame =
                m_sceneRenderer->GetFrameDiagnostics();
            const SceneEnvironmentIBLStats ibl =
                m_sceneRenderer->GetEnvironmentIBLStats();
            const SceneRayTracingFrameStats rayTracing =
                m_sceneRenderer->GetRayTracingFrameStats();

            RenderGraphLifetimeDiagnostics lifetime;
            lifetime.frameSequence =
                m_sceneRenderer->GetLastPresentedFrameSequence();
            if (const RenderGraph* graph = m_sceneRenderer->GetRenderGraph())
            {
                // The lifetime snapshot only needs counters. Avoid rebuilding
                // pass descriptions and the submission plan under the owner lock.
                const auto& stats = graph->GetCompileStats();
                lifetime.planHash = stats.planHash;
                lifetime.physicalRealizationCount = stats.physicalRealizationCount;
                lifetime.partialRealizationRollbackCount =
                    stats.partialRealizationRollbackCount;
            }
            if (const TransientResourcePool* pool =
                    m_sceneRenderer->GetTransientResourcePool())
            {
                const TransientResourcePool::Stats poolStats =
                    pool->GetStats();
                lifetime.available = lifetime.planHash != 0;
                lifetime.physicalTextureAllocationCount =
                    poolStats.texturePoolSize;
                lifetime.physicalBufferAllocationCount =
                    poolStats.bufferPoolSize;
                lifetime.totalPooledMemoryBytes =
                    poolStats.totalPooledMemory;
                lifetime.texturePoolMissCount = poolStats.textureMisses;
                lifetime.bufferPoolMissCount = poolStats.bufferMisses;
                lifetime.transientViewCount = poolStats.textureViewCount;
                lifetime.transientViewMissCount =
                    poolStats.textureViewMisses;
                lifetime.transientViewCreationFailureCount =
                    poolStats.textureViewCreationFailureCount;
                lifetime.recordingTextureLeases =
                    poolStats.recordingTextureLeases;
                lifetime.recordingBufferLeases =
                    poolStats.recordingBufferLeases;
                lifetime.inFlightTextureLeases =
                    poolStats.inFlightTextureLeases;
                lifetime.inFlightBufferLeases =
                    poolStats.inFlightBufferLeases;
                lifetime.leaseCommitCount = poolStats.leaseCommitCount;
                lifetime.leaseAbortCount = poolStats.leaseAbortCount;
                lifetime.leaseDeviceLostCount =
                    poolStats.leaseDeviceLostCount;
                lifetime.leaseValidationFailureCount =
                    poolStats.leaseValidationFailureCount;
                lifetime.completionRetirementCount =
                    poolStats.completionRetirementCount;
            }
            if (m_context != nullptr && m_context->GetDevice() != nullptr)
            {
                const RHINativeValidationDiagnostics nativeValidation =
                    m_context->GetDevice()
                        ->GetNativeValidationDiagnostics();
                outDiagnostics.nativeValidation.available =
                    nativeValidation.available;
                outDiagnostics.nativeValidation.enabled =
                    nativeValidation.enabled;
                outDiagnostics.nativeValidation.readComplete =
                    nativeValidation.readComplete;
                outDiagnostics.nativeValidation.messageCount =
                    nativeValidation.messageCount;
                outDiagnostics.nativeValidation.warningCount =
                    nativeValidation.warningCount;
                outDiagnostics.nativeValidation.errorCount =
                    nativeValidation.errorCount;
                outDiagnostics.nativeValidation.corruptionCount =
                    nativeValidation.corruptionCount;

                const RHIDescriptorDiagnostics descriptors =
                    m_context->GetDevice()->GetDescriptorDiagnostics();
                const auto copyDescriptor = [](
                    const RHIDescriptorAllocatorStats& source,
                    RenderDescriptorAllocatorDiagnostics& target)
                {
                    target.currentPages = source.currentPages;
                    target.peakPages = source.peakPages;
                    target.activeDescriptors = source.activeDescriptors;
                    target.peakActiveDescriptors =
                        source.peakActiveDescriptors;
                    target.allocationFailures = source.allocationFailures;
                    target.validationFailures = source.validationFailures;
                };
                copyDescriptor(descriptors.resourceViews,
                               lifetime.descriptors.resourceViews);
                copyDescriptor(descriptors.samplers,
                               lifetime.descriptors.samplers);
                copyDescriptor(descriptors.renderTargets,
                               lifetime.descriptors.renderTargets);
                copyDescriptor(descriptors.depthStencils,
                               lifetime.descriptors.depthStencils);
            }
            outDiagnostics.renderGraphLifetime = std::move(lifetime);

            RenderFrameFeatureDiagnostics features;
            features.available = true;
            features.diffuseGIRequested = frame.diffuseGIRequested;
            features.diffuseGI = frame.diffuseGI;
            features.executionReceipt = frame.presentedExecutionReceipt;
            features.frameSequence =
                m_sceneRenderer->GetLastPresentedFrameSequence();
            features.renderAttempted = frame.renderAttempted;
            features.rendered = frame.rendered;
            features.graphBuilt = frame.graphBuilt;
            features.graphCompiled = frame.graphCompiled;
            features.mutationEvidence = frame.mutationEvidence;
            features.renderGraphTotalPasses = frame.renderGraphTotalPasses;
            features.visibleObjectCount =
                static_cast<uint32>(frame.visibleObjectCount);
            features.renderSceneLightCount =
                static_cast<uint32>(frame.renderSceneLightCount);
            features.requestedPostProcessEffectCount =
                frame.requestedPostProcessEffectCount;
            features.enabledPostProcessEffectCount =
                frame.enabledPostProcessEffectCount;
            features.unsupportedPostProcessSkippedCount =
                frame.unsupportedPostProcessSkippedCount;
            features.postProcessGraphPassCount =
                frame.postProcessGraphPassCount;
            features.clusteredLightingInitialized =
                frame.clusteredLightingInitialized;
            features.clusteredLightingActiveClusters =
                frame.clusteredLightingActiveClusters;
            features.textureIBLEnabled = ibl.textureIBLEnabled;
            features.stationaryRasterCoverage = frame.stationaryRasterCoverage;
            features.vegetationVelocityDraws = frame.vegetationVelocityDraws;
            features.environmentIBL.requested = ibl.requested;
            features.environmentIBL.enabled = ibl.textureIBLEnabled;
            features.environmentIBL.prefilteredMipLevels =
                ibl.prefilteredMipLevels;
            features.environmentIBL.intensity = ibl.intensity;
            features.environmentIBL.reason = ibl.fallbackReason;
            features.environmentIBL.localIrradianceRequested = ibl.localIrradianceRequested;
            features.environmentIBL.localIrradianceReady = ibl.localIrradianceReady;
            features.environmentIBL.localIrradianceExecutedFrame = ibl.localIrradianceExecutedFrame;
            features.environmentIBL.localIrradiancePresentedFrame = ibl.localIrradiancePresentedFrame;
            features.material.presentedBindingsAvailable =
                frame.presentedMaterialBindingsAvailable;
            features.material.presentedBindingsOverflow =
                frame.presentedMaterialBindingsOverflow;
            features.material.presentedBindings =
                frame.presentedMaterialBindings;
            features.skinning.presentedReceiptsAvailable =
                frame.presentedSkinningPalettesAvailable;
            features.skinning.presentedReceiptsOverflow =
                frame.presentedSkinningPalettesOverflow;
            features.skinning.presentedReceipts =
                frame.presentedSkinningPalettes;
            features.transparent.available = true;
            features.transparent.orderValid = frame.transparentOrderValid;
            features.transparent.orderHash = frame.transparentOrderHash;
            features.transparent.rejectedNonFiniteDepthCount =
                frame.transparentRejectedNonFiniteDepthCount;
            features.transparent.candidateDrawItemCount =
                frame.transparentCandidateDrawItemCount;
            features.transparent.preparedDrawItemCount =
                frame.transparentPreparedDrawItemCount;
            features.transparent.executedPacketCount =
                frame.transparentExecutedPacketCount;
            features.transparent.executedDrawCount =
                frame.transparentExecutedDrawCount;
            features.transparent.alphaBlendDrawCount =
                frame.transparentAlphaBlendDrawCount;
            features.transparent.premultipliedDrawCount =
                frame.transparentPremultipliedDrawCount;
            features.transparent.additiveDrawCount =
                frame.transparentAdditiveDrawCount;
            features.transparent.thinTransmissionDrawCount =
                frame.transparentThinTransmissionDrawCount;
            features.transparent.opaqueSceneColorPyramidReady =
                frame.transparentOpaqueSceneColorPyramidReady;
            features.transparent.opaqueSceneColorPyramidBuilt =
                frame.transparentOpaqueSceneColorPyramidBuilt;
            features.transparent.reactiveMaskAttachmentBound =
                frame.transparentReactiveMaskAttachmentBound;
            features.transparent.reactiveMaskWriteDrawCount =
                frame.transparentReactiveMaskWriteDrawCount;
            features.transparent.translucencyPriorityBucketCount =
                frame.transparentTranslucencyPriorityBucketCount;
            features.transparent.translucencyFallbackCount =
                frame.transparentTranslucencyFallbackCount;
            features.transparent.skippedMaterialBindingCount =
                frame.transparentSkippedMaterialBindingCount;
            features.transparent.skippedResourceCount =
                frame.transparentSkippedResourceCount;
            features.transparent.skippedExecutionDrawCount =
                frame.transparentSkippedExecutionDrawCount;
            features.transparent.materialBindingCount =
                frame.transparentMaterialBindingCount;
            features.transparent.materialFallbackBindingCount =
                frame.transparentMaterialFallbackBindingCount;
            features.transparent.materialTextureFlags =
                frame.transparentMaterialTextureFlags;
            features.transparent.materialFallbackTextureFlags =
                frame.transparentMaterialFallbackTextureFlags;
            features.transparent.noWork = frame.transparentNoWork;
            features.transparent.preflightFailed =
                frame.transparentPreflightFailed;
            features.transparent.executionFailed =
                frame.transparentExecutionFailed;

            for (const RenderPassStatus& status : frame.passStatuses)
            {
                if (status.name == "SkyboxPass")
                {
                    features.skybox.requested = status.requestedEnabled;
                    features.skybox.supported = status.supported;
                    features.skybox.enabled = status.enabled;
                    features.skybox.reason = status.unsupportedReason;
                }
            }
            features.directionalShadow.available =
                frame.directionalShadowAvailable;
            features.directionalShadow.requested =
                frame.directionalShadowRequested;
            features.directionalShadow.supported =
                frame.directionalShadowSupported;
            features.directionalShadow.outputReady =
                frame.directionalShadowOutputReady;
            features.directionalShadow.samplingEnabled =
                frame.directionalShadowSamplingEnabled;
            features.directionalShadow.requestedCascadeCount =
                frame.directionalShadowRequestedCascadeCount;
            features.directionalShadow.producedCascadeCount =
                frame.directionalShadowProducedCascadeCount;
            features.directionalShadow.resolvedCascadeCount =
                frame.directionalShadowResolvedCascadeCount;
            features.directionalShadow.shadowMapSize =
                frame.directionalShadowMapSize;
            features.directionalShadow.shadowCasterCount =
                frame.directionalShadowCasterCount;
            features.directionalShadow.drawCount =
                frame.directionalShadowDrawCount;
            features.directionalShadow.reason =
                frame.directionalShadowReason;

            features.localLighting.available = frame.localLightingAvailable;
            features.localLighting.pointLightRequested =
                frame.pointLightRequestedCount;
            features.localLighting.pointLightAdmitted =
                frame.pointLightAdmittedCount;
            features.localLighting.pointLightCapacity =
                frame.pointLightCapacity;
            features.localLighting.pointLightOverflow =
                frame.pointLightOverflowCount;
            features.localLighting.spotLightRequested =
                frame.spotLightRequestedCount;
            features.localLighting.spotLightAdmitted =
                frame.spotLightAdmittedCount;
            features.localLighting.spotLightCapacity =
                frame.spotLightCapacity;
            features.localLighting.spotLightOverflow =
                frame.spotLightOverflowCount;
            features.localLighting.pointShadowRequested =
                frame.pointShadowRequestCount;
            features.localLighting.pointShadowSupported =
                frame.pointShadowSupported;
            features.localLighting.pointShadowReason =
                frame.pointShadowUnsupportedReason;
            features.localLighting.spotShadowRequested =
                frame.spotShadowRequestCount;
            features.localLighting.spotShadowSupported =
                frame.spotShadowSupported;
            features.localLighting.spotShadowReason =
                frame.spotShadowUnsupportedReason;
            features.localLighting.localShadowRequestCount =
                frame.localShadowRequestCount;
            features.localLighting.localShadowCasterDrawCount =
                frame.localShadowCasterDrawCount;
            features.localLighting.localShadowAtlasReady =
                frame.localShadowAtlasReady;
            features.localLighting.localShadowReason =
                frame.localShadowFallbackReason;

            features.reflection = frame.reflection;
            features.hiZReflectionQualificationReceipt =
                frame.hiZReflectionQualificationReceipt;
            features.hiZReflectionQualification =
                frame.hiZReflectionQualification;

            features.hzb.requested = frame.hzbRequested;
            features.hzb.supported = frame.hzbSupported;
            features.hzb.enabled = frame.hzbEnabled;
            features.hzb.reason = frame.hzbReason;

            const SceneGPUDrivenCullingStats& gpuCulling =
                frame.gpuDrivenCullingStats;
#define RVX_COPY_GPU_CULLING_FIELD(name) \
            features.gpuDrivenCulling.name = gpuCulling.name
            RVX_COPY_GPU_CULLING_FIELD(policyDecisionAvailable);
            RVX_COPY_GPU_CULLING_FIELD(policyDecision);
            RVX_COPY_GPU_CULLING_FIELD(enabled);
            RVX_COPY_GPU_CULLING_FIELD(graphPassAdded);
            RVX_COPY_GPU_CULLING_FIELD(graphPassRecorded);
            RVX_COPY_GPU_CULLING_FIELD(gpuCullingGraphPassCount);
            RVX_COPY_GPU_CULLING_FIELD(gpuExecutionRecorded);
            RVX_COPY_GPU_CULLING_FIELD(graphInputDrawItemCount);
            RVX_COPY_GPU_CULLING_FIELD(visibilityCandidateCount);
            RVX_COPY_GPU_CULLING_FIELD(cpuVisibleCandidateCount);
            RVX_COPY_GPU_CULLING_FIELD(passVisibilityCandidateCount);
            RVX_COPY_GPU_CULLING_FIELD(gpuPlannedVisibilityCandidateCount);
            RVX_COPY_GPU_CULLING_FIELD(invalidVisibilityBoundsCount);
            RVX_COPY_GPU_CULLING_FIELD(gpuDeferredVisibilityCandidateCount);
            RVX_COPY_GPU_CULLING_FIELD(gpuVisibilityReadbackPerformed);
            RVX_COPY_GPU_CULLING_FIELD(occlusionRequestedButUnavailable);
            RVX_COPY_GPU_CULLING_FIELD(instanceUploadBytes);
            RVX_COPY_GPU_CULLING_FIELD(gpuSceneCandidateUploadBytes);
            RVX_COPY_GPU_CULLING_FIELD(activeRowUploadBytes);
            RVX_COPY_GPU_CULLING_FIELD(canonicalInstanceUploadWork);
            RVX_COPY_GPU_CULLING_FIELD(canonicalCandidateUploadWork);
            RVX_COPY_GPU_CULLING_FIELD(canonicalActiveRowUploadWork);
            RVX_COPY_GPU_CULLING_FIELD(activeRowCount);
            RVX_COPY_GPU_CULLING_FIELD(activeRowHighWatermark);
            RVX_COPY_GPU_CULLING_FIELD(instancePatchedRowCount);
            RVX_COPY_GPU_CULLING_FIELD(gpuSceneCandidatePatchedRowCount);
            RVX_COPY_GPU_CULLING_FIELD(activeRowPatchedRowCount);
            RVX_COPY_GPU_CULLING_FIELD(instanceFullMaterializationCount);
            RVX_COPY_GPU_CULLING_FIELD(gpuSceneCandidateFullMaterializationCount);
            RVX_COPY_GPU_CULLING_FIELD(activeRowFullMaterializationCount);
            RVX_COPY_GPU_CULLING_FIELD(continuityFullMaterializationCount);
            RVX_COPY_GPU_CULLING_FIELD(capacityFullMaterializationCount);
            RVX_COPY_GPU_CULLING_FIELD(directRasterInstanceUploadBytes);
            RVX_COPY_GPU_CULLING_FIELD(
                directRasterInstanceIndexUploadBytes);
            RVX_COPY_GPU_CULLING_FIELD(directRasterInstanceUploadWork);
            RVX_COPY_GPU_CULLING_FIELD(directRasterIndexUploadWork);
            RVX_COPY_GPU_CULLING_FIELD(
                directRasterInstancePatchedRowCount);
            RVX_COPY_GPU_CULLING_FIELD(directRasterIndexPatchedRowCount);
            RVX_COPY_GPU_CULLING_FIELD(directRasterActiveInstanceCount);
            RVX_COPY_GPU_CULLING_FIELD(directRasterActiveInstanceCapacity);
            RVX_COPY_GPU_CULLING_FIELD(
                directRasterInstanceFullMaterializationCount);
            RVX_COPY_GPU_CULLING_FIELD(
                directRasterIndexFullMaterializationCount);
            RVX_COPY_GPU_CULLING_FIELD(gpuVisibilityCountsAvailable);
            RVX_COPY_GPU_CULLING_FIELD(visibleCullableDrawItemCount);
            RVX_COPY_GPU_CULLING_FIELD(frustumCulledDrawItemCount);
            RVX_COPY_GPU_CULLING_FIELD(distanceCulledDrawItemCount);
            RVX_COPY_GPU_CULLING_FIELD(cpuReferenceVisibleCullableDrawItemCount);
            RVX_COPY_GPU_CULLING_FIELD(cpuReferenceCulledDrawItemCount);
            RVX_COPY_GPU_CULLING_FIELD(skippedMissingGpuDataCount);
            RVX_COPY_GPU_CULLING_FIELD(opaqueIndirectRequested);
            RVX_COPY_GPU_CULLING_FIELD(opaqueCullingReady);
            RVX_COPY_GPU_CULLING_FIELD(opaquePipelineReady);
            RVX_COPY_GPU_CULLING_FIELD(opaqueIndirectEligible);
            RVX_COPY_GPU_CULLING_FIELD(opaqueIndirectSubmitted);
            RVX_COPY_GPU_CULLING_FIELD(opaqueDirectDrawCount);
            RVX_COPY_GPU_CULLING_FIELD(opaqueGpuDrivenIndirectBatchCount);
            RVX_COPY_GPU_CULLING_FIELD(
                opaqueGpuDrivenSubmittedSourcePacketCount);
            RVX_COPY_GPU_CULLING_FIELD(opaqueGpuDrivenIndirectSubmittedDrawUpperBound);
            RVX_COPY_GPU_CULLING_FIELD(opaqueGpuDrivenExecutedDrawCountAvailable);
            RVX_COPY_GPU_CULLING_FIELD(opaqueGpuDrivenIndirectDrawCount);
            RVX_COPY_GPU_CULLING_FIELD(opaqueFallbackReason);
            RVX_COPY_GPU_CULLING_FIELD(directOpaqueRasterTranscript);
            RVX_COPY_GPU_CULLING_FIELD(gpuSceneDepthQualification);
            RVX_COPY_GPU_CULLING_FIELD(gpuSceneOpaqueQualification);
#undef RVX_COPY_GPU_CULLING_FIELD
            features.policy = frame.policy;
            features.instancing = frame.instancing;
            const RenderSceneRetainedStats retainedScene =
                m_sceneRenderer->GetRenderSceneRetainedStats();
            const RenderDrawPacketCacheStats drawPackets =
                m_sceneRenderer->GetRenderDrawPacketCacheStats();
            features.sceneWork.available = true;
            features.sceneWork.fullRebuildCount =
                retainedScene.fullRebuildCount;
            features.sceneWork.incrementalUpdateCount =
                retainedScene.incrementalUpdateCount;
            features.sceneWork.staticReuseCount =
                retainedScene.staticReuseCount;
            features.sceneWork.appliedSceneRevision =
                retainedScene.appliedSceneRevision;
            features.sceneWork.lastRebuiltObjectCount =
                retainedScene.lastRebuiltObjectCount;
            features.sceneWork.lastRemovedObjectCount =
                retainedScene.lastRemovedObjectCount;
            features.sceneWork.drawPacketResolveCount =
                drawPackets.resolveCount;
            features.sceneWork.drawPacketHitCount = drawPackets.hitCount;
            features.sceneWork.drawPacketMissCount = drawPackets.missCount;
            features.sceneWork.drawPacketDynamicBypassCount =
                drawPackets.dynamicBypassCount;
            features.sceneWork.drawPacketBuildCount =
                drawPackets.packetBuildCount;
            features.sceneWork.drawPacketEntryCreationCount =
                drawPackets.entryCreationCount;
            uint64 drawPacketInvalidationCount = 0;
            for (const uint64 count : drawPackets.invalidationCounts)
                drawPacketInvalidationCount += count;
            features.sceneWork.drawPacketInvalidationCount =
                drawPacketInvalidationCount;
            features.sceneWork.drawPacketObjectRevisionInvalidationCount =
                drawPackets.GetInvalidationCount(
                    RenderDrawPacketCacheInvalidationReason::
                        ObjectRevisionChanged);
            features.sceneWork.drawPacketClearCount = drawPackets.clearCount;
            features.sceneWork.drawPacketEntryCount = static_cast<uint64>(
                drawPackets.entryCount);
            features.gpuScene = m_sceneRenderer->GetGPUSceneDiagnostics();
            outDiagnostics.mutationEvidence = features.mutationEvidence;

            const ParticleFeaturePassStats& particles =
                m_sceneRenderer->GetParticleFeaturePassStats();
            features.particles.requested = particles.requested;
            features.particles.supported = particles.supported;
            features.particles.enabled = particles.enabled;
            features.particles.graphPassScheduled =
                particles.graphPassScheduled;
            features.particles.drawSubmitted = particles.drawSubmitted;
            features.particles.uploadPublished = particles.uploadPublished;
            features.particles.itemCount = particles.itemCount;
            features.particles.cpuPacketReadyItemCount =
                particles.cpuPacketReadyItemCount;
            features.particles.totalAliveParticles =
                particles.totalAliveParticles;
            features.particles.drawCallCount = particles.drawCallCount;
            features.particles.instanceCount = particles.instanceCount;
            features.particles.fallbackCount = particles.fallbackCount;
            features.particles.waitIdleCallCount = particles.waitIdleCallCount;
            features.particles.frameSlot = particles.frameSlot;
            features.particles.uploadBytes = particles.uploadBytes;
            features.particles.resourceCreationCount =
                particles.resourceCreationCount;
            features.particles.pipelineCreationCount =
                particles.pipelineCreationCount;
            features.particles.softDepthRequested = particles.softDepthRequested;
            features.particles.softDepthRequired = particles.softDepthRequired;
            features.particles.softDepthSnapshotReady =
                particles.softDepthSnapshotReady;
            features.particles.softDepthLinearizationReady =
                particles.softDepthLinearizationReady;
            features.particles.softDepthEnabled = particles.softDepthEnabled;
            features.particles.softDepthOptionalFallback =
                particles.softDepthOptionalFallback;
            features.particles.flipbookRequested = particles.flipbookRequested;
            features.particles.flipbookValidated = particles.flipbookValidated;
            features.particles.reactiveMaskRequested =
                particles.reactiveMaskRequested;
            features.particles.reactiveMaskWriteEnabled =
                particles.reactiveMaskWriteEnabled;
            features.particles.reactiveMaskWriteDrawCount =
                particles.reactiveMaskWriteDrawCount;
            features.particles.distortionRequested = particles.distortionRequested;
            features.particles.distortionPassScheduled =
                particles.distortionPassScheduled;
            features.particles.distortionPassExecuted =
                particles.distortionPassExecuted;
            features.particles.distortionCompositeExecuted =
                particles.distortionCompositeExecuted;
            features.particles.lightHintRequestedCount =
                particles.lightHintRequestedCount;
            features.particles.lightHintAdmittedCount =
                particles.lightHintAdmittedCount;
            features.particles.lightHintDroppedCount =
                particles.lightHintDroppedCount;
            features.particles.recordFrameIdentity =
                particles.recordFrameIdentity;
            features.particles.recordGraphIdentity = particles.recordGraphIdentity;
            features.particles.recordGraphGeneration =
                particles.recordGraphGeneration;
            features.particles.recordEpoch = particles.recordEpoch;
            features.particles.executionReceiptFrameSequence =
                features.executionReceipt.frameIdentity.frameSequence;
            features.particles.presentedFrameSequence = features.frameSequence;
            features.particles.recordIdentityMatchesExecutionReceipt =
                particles.recordFrameIdentity.IsValid() &&
                particles.recordFrameIdentity == features.executionReceipt.frameIdentity;
            features.particles.batchReceipts.reserve(
                particles.batchReceipts.size());
            for (const ParticleFeatureBatchReceipt& batch :
                 particles.batchReceipts)
            {
                features.particles.batchReceipts.push_back(
                    RenderParticleBatchReceipt{
                        .blendMode = batch.blendMode,
                        .effectDescriptorHash = batch.effectDescriptorHash,
                        .textureAssetId = batch.textureAssetId,
                        .texture = batch.texture,
                        .textureResourceGeneration = batch.textureResourceGeneration,
                        .textureContentRevision = batch.textureContentRevision,
                        .instanceCount = batch.instanceCount,
                        .textureResolved = batch.textureResolved,
                    });
            }
            features.particles.batchReceiptsOverflow =
                particles.batchReceiptsOverflow;
            features.particles.reason = particles.unsupportedReason;

            const WaterFeaturePassStats& water =
                m_sceneRenderer->GetWaterFeaturePassStats();
            features.water.requested = water.requested;
            features.water.supported = water.supported;
            features.water.enabled = water.enabled;
            features.water.graphPassScheduled = water.graphPassScheduled;
            features.water.drawSubmitted = water.drawSubmitted;
            features.water.uploadPublished = water.uploadPublished;
            features.water.opaqueSceneColorPyramidReady =
                water.opaqueSceneColorPyramidReady;
            features.water.depthSnapshotReady = water.depthSnapshotReady;
            features.water.depthLinearizationReady = water.depthLinearizationReady;
            features.water.layeredNormalsEvaluated = water.layeredNormalsEvaluated;
            features.water.fresnelEvaluated = water.fresnelEvaluated;
            features.water.thicknessEvaluated = water.thicknessEvaluated;
            features.water.beerLambertEvaluated = water.beerLambertEvaluated;
            features.water.foamEvaluated = water.foamEvaluated;
            features.water.reactiveMaskWriteEnabled = water.reactiveMaskWriteEnabled;
            features.water.itemCount = water.itemCount;
            features.water.drawCallCount = water.drawCallCount;
            features.water.waveCount = water.waveCount;
            features.water.fallbackCount = water.fallbackCount;
            features.water.waitIdleCallCount = water.waitIdleCallCount;
            features.water.frameSlot = water.frameSlot;
            features.water.reactiveMaskWriteDrawCount =
                water.reactiveMaskWriteDrawCount;
            features.water.uploadBytes = water.uploadBytes;
            features.water.resourceCreationCount = water.resourceCreationCount;
            features.water.pipelineCreationCount = water.pipelineCreationCount;
            features.water.gridVertexCount = water.gridVertexCount;
            features.water.gridIndexCount = water.gridIndexCount;
            features.water.recordFrameIdentity = water.recordFrameIdentity;
            features.water.recordGraphIdentity = water.recordGraphIdentity;
            features.water.recordGraphGeneration = water.recordGraphGeneration;
            features.water.recordEpoch = water.recordEpoch;
            features.water.executionReceiptFrameSequence =
                features.executionReceipt.frameIdentity.frameSequence;
            features.water.presentedFrameSequence = features.frameSequence;
            features.water.recordIdentityMatchesExecutionReceipt =
                water.recordFrameIdentity.IsValid() &&
                water.recordFrameIdentity == features.executionReceipt.frameIdentity;
            features.water.surfaceReceipts.reserve(water.surfaceReceipts.size());
            for (const WaterFeatureSurfaceReceipt& receipt : water.surfaceReceipts)
            {
                features.water.surfaceReceipts.push_back(RenderWaterSurfaceReceipt{
                    .componentId = receipt.componentId,
                    .contentHash = receipt.contentHash,
                    .waveContentHash = receipt.waveContentHash,
                    .waveCount = receipt.waveCount,
                });
            }
            features.water.surfaceReceiptsOverflow = water.surfaceReceiptsOverflow;
            features.water.reason = water.unsupportedReason;

            if (MaterialSystem* materials =
                    m_sceneRenderer->GetMaterialSystem())
            {
                const MaterialBindingResult& binding =
                    materials->GetLastBindingResult();
                features.material.ready =
                    binding.status == MaterialBindingStatus::Ready;
                features.material.usedFallback = binding.usedFallback;
                features.material.constantsUpdated =
                    binding.constantsUpdated;
                features.material.descriptorSetAvailable =
                    binding.descriptorSet != nullptr;
                features.material.textureFlags = binding.textureFlags;
                features.material.requiredTextureFlags =
                    static_cast<uint32>(MaterialTextureFlags::HasBaseColor) |
                    static_cast<uint32>(MaterialTextureFlags::HasNormal) |
                    static_cast<uint32>(
                        MaterialTextureFlags::HasMetallicRoughness) |
                    static_cast<uint32>(MaterialTextureFlags::HasOcclusion) |
                    static_cast<uint32>(MaterialTextureFlags::HasEmissive);
                features.material.materialName = binding.materialName;
                features.material.message = binding.message;
            }

#define RVX_COPY_RAY_TRACING_FIELD(name) \
            features.rayTracing.name = rayTracing.name
            RVX_COPY_RAY_TRACING_FIELD(scenePrepared);
            RVX_COPY_RAY_TRACING_FIELD(tlasAvailable);
            RVX_COPY_RAY_TRACING_FIELD(shadowRequested);
            RVX_COPY_RAY_TRACING_FIELD(shadowSupported);
            RVX_COPY_RAY_TRACING_FIELD(shadowRecorded);
            RVX_COPY_RAY_TRACING_FIELD(reflectionRequested);
            RVX_COPY_RAY_TRACING_FIELD(reflectionSupported);
            RVX_COPY_RAY_TRACING_FIELD(reflectionRecorded);
            RVX_COPY_RAY_TRACING_FIELD(reflectionDenoiseRequested);
            RVX_COPY_RAY_TRACING_FIELD(reflectionDenoiseSupported);
            RVX_COPY_RAY_TRACING_FIELD(reflectionDenoiseRecorded);
            RVX_COPY_RAY_TRACING_FIELD(reflectionCompositeRequested);
            RVX_COPY_RAY_TRACING_FIELD(reflectionCompositeSupported);
            RVX_COPY_RAY_TRACING_FIELD(reflectionCompositeRecorded);
            RVX_COPY_RAY_TRACING_FIELD(reflectionMaterialTextureTableAvailable);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGeometryMetadataAvailable);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGeometryTableAvailable);
            RVX_COPY_RAY_TRACING_FIELD(reflectionExposureStateAvailable);
            RVX_COPY_RAY_TRACING_FIELD(reflectionExposureStateReadDeclared);
            RVX_COPY_RAY_TRACING_FIELD(reflectionExposureStateDescriptorBound);
            RVX_COPY_RAY_TRACING_FIELD(shadowHistoryAvailable);
            RVX_COPY_RAY_TRACING_FIELD(shadowDepthHistoryAvailable);
            RVX_COPY_RAY_TRACING_FIELD(shadowNormalHistoryAvailable);
            RVX_COPY_RAY_TRACING_FIELD(shadowHistoryReset);
            RVX_COPY_RAY_TRACING_FIELD(shadowHistoryRecreated);
            RVX_COPY_RAY_TRACING_FIELD(shadowHistoryResolutionChanged);
            RVX_COPY_RAY_TRACING_FIELD(shadowHistoryConfigChanged);
            RVX_COPY_RAY_TRACING_FIELD(shadowTemporalAccumulated);
            RVX_COPY_RAY_TRACING_FIELD(shadowMaterialTextureTableAvailable);
            RVX_COPY_RAY_TRACING_FIELD(shadowAlphaMetadataAvailable);
            RVX_COPY_RAY_TRACING_FIELD(shadowAlphaTextureTableAvailable);
            RVX_COPY_RAY_TRACING_FIELD(shadowAlphaGeometryTableAvailable);
            RVX_COPY_RAY_TRACING_FIELD(reflectionHistoryAvailable);
            RVX_COPY_RAY_TRACING_FIELD(reflectionDepthHistoryAvailable);
            RVX_COPY_RAY_TRACING_FIELD(reflectionNormalHistoryAvailable);
            RVX_COPY_RAY_TRACING_FIELD(reflectionHistoryReset);
            RVX_COPY_RAY_TRACING_FIELD(reflectionHistoryRecreated);
            RVX_COPY_RAY_TRACING_FIELD(reflectionHistoryResolutionChanged);
            RVX_COPY_RAY_TRACING_FIELD(reflectionHistoryConfigChanged);
            RVX_COPY_RAY_TRACING_FIELD(reflectionTemporalAccumulated);
            RVX_COPY_RAY_TRACING_FIELD(denoiseFallbackToRaw);
            RVX_COPY_RAY_TRACING_FIELD(shadowGpuTimingSupported);
            RVX_COPY_RAY_TRACING_FIELD(shadowGpuTimingQueriesRecorded);
            RVX_COPY_RAY_TRACING_FIELD(shadowGpuTimingResolveRecorded);
            RVX_COPY_RAY_TRACING_FIELD(shadowGpuTimingReadbackBufferAvailable);
            RVX_COPY_RAY_TRACING_FIELD(shadowGpuTimingResultAvailable);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGpuTimingSupported);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGpuTimingQueriesRecorded);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGpuTimingResolveRecorded);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGpuTimingReadbackBufferAvailable);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGpuTimingResultAvailable);
            RVX_COPY_RAY_TRACING_FIELD(budgetEnabled);
            RVX_COPY_RAY_TRACING_FIELD(budgetApplied);
            RVX_COPY_RAY_TRACING_FIELD(rayBudgetExceeded);
            RVX_COPY_RAY_TRACING_FIELD(denoiseTapBudgetExceeded);
            RVX_COPY_RAY_TRACING_FIELD(resourceBudgetExceeded);
            RVX_COPY_RAY_TRACING_FIELD(resourceBudgetEvictionAttempted);
            RVX_COPY_RAY_TRACING_FIELD(resourceByteAccountingOverflowed);
            RVX_COPY_RAY_TRACING_FIELD(gpuTimeBudgetExceeded);
            RVX_COPY_RAY_TRACING_FIELD(gpuTimeBudgetApplied);
            RVX_COPY_RAY_TRACING_FIELD(shadowGpuTimeBudgetExceeded);
            RVX_COPY_RAY_TRACING_FIELD(shadowGpuTimeBudgetApplied);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGpuTimeBudgetExceeded);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGpuTimeBudgetApplied);
            RVX_COPY_RAY_TRACING_FIELD(measuredGpuTimeAvailable);
            RVX_COPY_RAY_TRACING_FIELD(rayBudget);
            RVX_COPY_RAY_TRACING_FIELD(denoiseTapBudget);
            RVX_COPY_RAY_TRACING_FIELD(trackedResourceBudget);
            RVX_COPY_RAY_TRACING_FIELD(estimatedShadowRayCount);
            RVX_COPY_RAY_TRACING_FIELD(estimatedReflectionRayCount);
            RVX_COPY_RAY_TRACING_FIELD(estimatedTotalRayCount);
            RVX_COPY_RAY_TRACING_FIELD(estimatedReflectionDenoiseTapCount);
            RVX_COPY_RAY_TRACING_FIELD(shadowGpuTimestampFrequency);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGpuTimestampFrequency);
            RVX_COPY_RAY_TRACING_FIELD(reflectionExposureStateContentHash);
            RVX_COPY_RAY_TRACING_FIELD(shadowGpuTimingElapsedMs);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGpuTimingElapsedMs);
            RVX_COPY_RAY_TRACING_FIELD(gpuTimeBudget);
            RVX_COPY_RAY_TRACING_FIELD(shadowGpuTimeBudget);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGpuTimeBudget);
            RVX_COPY_RAY_TRACING_FIELD(measuredGpuTimeForBudgetMs);
            RVX_COPY_RAY_TRACING_FIELD(measuredShadowGpuTimeForBudgetMs);
            RVX_COPY_RAY_TRACING_FIELD(measuredReflectionGpuTimeForBudgetMs);
            RVX_COPY_RAY_TRACING_FIELD(gpuTimeBudgetQualityScale);
            RVX_COPY_RAY_TRACING_FIELD(shadowGpuTimeBudgetQualityScale);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGpuTimeBudgetQualityScale);
            RVX_COPY_RAY_TRACING_FIELD(gpuTimeBudgetOverBudgetFrameCount);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGpuTimeBudgetOverBudgetFrameCount);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGpuTimeBudgetUnderBudgetFrameCount);
            RVX_COPY_RAY_TRACING_FIELD(blasCacheEvictionFrameThreshold);
            features.rayTracing.cachedBLASCount =
                static_cast<uint32>(rayTracing.cachedBLASCount);
            features.rayTracing.evictedBLASCount =
                static_cast<uint32>(rayTracing.evictedBLASCount);
            features.rayTracing.resourceBudgetEvictedBLASCount =
                static_cast<uint32>(rayTracing.resourceBudgetEvictedBLASCount);
            features.rayTracing.releasedBLASScratchCount =
                static_cast<uint32>(rayTracing.releasedBLASScratchCount);
            features.rayTracing.pendingBLASScratchReleaseCount =
                static_cast<uint32>(rayTracing.pendingBLASScratchReleaseCount);
            RVX_COPY_RAY_TRACING_FIELD(cachedBLASAccelerationStructureBytes);
            RVX_COPY_RAY_TRACING_FIELD(cachedBLASScratchBytes);
            RVX_COPY_RAY_TRACING_FIELD(releasedBLASScratchBytes);
            RVX_COPY_RAY_TRACING_FIELD(topLevelAccelerationStructureBytes);
            RVX_COPY_RAY_TRACING_FIELD(topLevelScratchBytes);
            RVX_COPY_RAY_TRACING_FIELD(instanceBufferBytes);
            RVX_COPY_RAY_TRACING_FIELD(materialMetadataBufferBytes);
            RVX_COPY_RAY_TRACING_FIELD(alphaMetadataBufferBytes);
            RVX_COPY_RAY_TRACING_FIELD(totalTrackedResourceBytes);
            RVX_COPY_RAY_TRACING_FIELD(shadowMaterialTextureCount);
            RVX_COPY_RAY_TRACING_FIELD(shadowMaterialTexturesBound);
            RVX_COPY_RAY_TRACING_FIELD(shadowAlphaTextureCount);
            RVX_COPY_RAY_TRACING_FIELD(shadowAlphaTexturesBound);
            RVX_COPY_RAY_TRACING_FIELD(shadowAlphaIndexBufferCount);
            RVX_COPY_RAY_TRACING_FIELD(shadowAlphaUVBufferCount);
            RVX_COPY_RAY_TRACING_FIELD(reflectionMaterialTextureCount);
            RVX_COPY_RAY_TRACING_FIELD(reflectionMaterialTexturesBound);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGeometryIndexBufferCount);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGeometryUVBufferCount);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGeometryNormalBufferCount);
            RVX_COPY_RAY_TRACING_FIELD(reflectionGeometryTangentBufferCount);
            RVX_COPY_RAY_TRACING_FIELD(requestedReflectionResolutionScale);
            RVX_COPY_RAY_TRACING_FIELD(reflectionResolutionScale);
            RVX_COPY_RAY_TRACING_FIELD(requestedShadowSamplesPerPixel);
            RVX_COPY_RAY_TRACING_FIELD(requestedReflectionSamplesPerPixel);
            RVX_COPY_RAY_TRACING_FIELD(requestedReflectionDenoiseRadius);
            RVX_COPY_RAY_TRACING_FIELD(shadowSamplesPerPixel);
            RVX_COPY_RAY_TRACING_FIELD(reflectionSamplesPerPixel);
            RVX_COPY_RAY_TRACING_FIELD(reflectionDenoiseRadius);
            RVX_COPY_RAY_TRACING_FIELD(shadowWidth);
            RVX_COPY_RAY_TRACING_FIELD(shadowHeight);
            RVX_COPY_RAY_TRACING_FIELD(reflectionWidth);
            RVX_COPY_RAY_TRACING_FIELD(reflectionHeight);
#undef RVX_COPY_RAY_TRACING_FIELD
            features.gpuMemoryBudget = 0;
            features.gpuUsedMemory = frame.gpuResourceStats.usedMemory;
            features.residentMeshCount = static_cast<uint32>(
                frame.gpuResourceStats.residentMeshCount);
            features.residentTextureCount = static_cast<uint32>(
                frame.gpuResourceStats.residentTextureCount);
            features.pendingUploadCount = static_cast<uint32>(
                frame.gpuResourceStats.pendingUploadCount);
            features.queuedUploadCount = 0;
            features.failedUploadCount = 0;

            const auto appendReason = [&features](const std::string& reason)
            {
                if (!reason.empty())
                {
                    features.fallbackReasons.push_back(reason);
                }
            };
            appendReason(frame.skippedReason);
            appendReason(frame.hdrFallbackReason);
            appendReason(frame.localShadowFallbackReason);
            appendReason(frame.clusteredLightingFallbackReason);
            appendReason(frame.externalTargetFallbackReason);
            appendReason(frame.postProcessToneMappingBoundaryWarning);
            // Aggregate only a failed requested binding. An ambient-floor frame
            // without any environment handles is an explicit policy, not a
            // fallback; a requested but unresolved binding is always surfaced.
            if (HasEnvironmentIBLFallback(features.environmentIBL))
            {
                appendReason(features.environmentIBL.reason);
            }
            if (features.directionalShadow.requested)
            {
                appendReason(features.directionalShadow.reason);
            }
            if (features.localLighting.pointShadowRequested > 0)
            {
                appendReason(features.localLighting.pointShadowReason);
            }
            if (features.localLighting.spotShadowRequested > 0)
            {
                appendReason(features.localLighting.spotShadowReason);
            }
            if (features.reflection.requested)
            {
                appendReason(features.reflection.fallbackReason);
            }
            if (features.hzb.requested)
            {
                appendReason(features.hzb.reason);
            }
            for (const RenderPassStatus& status : frame.passStatuses)
            {
                if (status.requestedEnabled && !status.supported &&
                    !status.unsupportedReason.empty())
                {
                    features.unsupportedFeatures.push_back(
                        status.name + ": " + status.unsupportedReason);
                }
            }
            outDiagnostics.frameFeatures = std::move(features);
        }

        void PopulateCompletionDiagnostics(
            RenderDiagnosticsSnapshot& outDiagnostics) const override
        {
            PopulateWorkBudget(outDiagnostics.workBudget);
            if (m_workBudget && m_sceneRenderer)
                outDiagnostics.frameFeatures.gpuScene.budget = m_sceneRenderer->GetGPUSceneBudgetDiagnostics();
            PopulateGpuTimingDiagnostics(outDiagnostics);
            if (m_lastCaptureResult.code ==
                    RenderFrameCaptureResultCode::NotPresented &&
                (m_lastCaptureResult.requestId != outDiagnostics.lastCapture.requestId ||
                 m_lastCaptureResult.code != outDiagnostics.lastCapture.code))
            {
                outDiagnostics.lastCapture = m_lastCaptureResult;
            }
            // Completion polling owns only post-fence qualification results.
            // Do not call the broad frame projection here: it would stamp
            // current-frame values onto this delayed source-frame evidence.
            if (m_sceneRenderer != nullptr)
            {
                // These objects own their own request/frame/completion
                // provenance. Refresh them on completion-only pumps instead
                // of leaving the update thread with a permanently stale
                // Armed/Pending snapshot.
                PopulateRenderQualityDiagnostics(outDiagnostics);
                m_sceneRenderer->PollDiffuseGICompletion();
                const SceneRendererFrameDiagnostics& frame =
                    m_sceneRenderer->GetFrameDiagnostics();
                const RenderExecutionReceipt& completedReceipt =
                    frame.presentedExecutionReceipt;
                const RenderExecutionReceipt& publishedReceipt =
                    outDiagnostics.frameFeatures.executionReceipt;
                // A completion-only pump may run after another frame has
                // already updated the public value snapshot.  It may project
                // a post-fence receipt only when both snapshots name the
                // exact same presented source; otherwise retain the public
                // frame rather than relabel delayed evidence.
                uint64 matchedSequence = 0;
                if (completedReceipt.IsStructurallyValid() &&
                    completedReceipt.presented &&
                    publishedReceipt.IsStructurallyValid() &&
                    publishedReceipt.presented &&
                    completedReceipt.frameIdentity ==
                        publishedReceipt.frameIdentity &&
                    completedReceipt.viewIdentity ==
                        publishedReceipt.viewIdentity &&
                    completedReceipt.frameIdentity.frameSequence ==
                        outDiagnostics.frameFeatures.frameSequence)
                {
                    outDiagnostics.frameFeatures.executionReceipt =
                        completedReceipt;
                    matchedSequence = completedReceipt.frameIdentity.frameSequence;
                }
                DiffuseGICompletion::Project(outDiagnostics.frameFeatures.diffuseGI,
                                             outDiagnostics.frameFeatures.diffuseGIRequested,
                                             frame.diffuseGI, matchedSequence);
                // The SSR route mask resolves asynchronously.  Its source
                // frame may be older than the ordinary latest-presented
                // diagnostics, so project the frozen qualification pair into
                // its own fields atomically rather than relabelling the
                // normal frame/reflection snapshot.
                const RenderExecutionReceipt& hiZQualificationReceipt =
                    frame.hiZReflectionQualificationReceipt;
                const RenderReflectionDiagnostics& hiZQualification =
                    frame.hiZReflectionQualification;
                if (hiZQualificationReceipt.IsStructurallyValid() &&
                    hiZQualificationReceipt.available &&
                    hiZQualificationReceipt.presented &&
                    hiZQualification.frameSequence ==
                        hiZQualificationReceipt.frameIdentity.frameSequence &&
                    hiZQualification.reflectionPlanIdentity != 0 &&
                    hiZQualification.lightingPlanIdentity != 0 &&
                    hiZQualification.configurationIdentity != 0 &&
                    hiZQualification.pipelineIdentity != 0 &&
                    hiZQualification.depthPyramidIdentity != 0 &&
                    hiZQualification.reflectionSurfaceIdentity != 0 &&
                    hiZQualification.exposureStateContentHash != 0)
                {
                    outDiagnostics.frameFeatures.hiZReflectionQualificationReceipt =
                        hiZQualificationReceipt;
                    outDiagnostics.frameFeatures.hiZReflectionQualification =
                        hiZQualification;
                }
                else
                {
                    // A newly armed probe explicitly invalidates the previous
                    // completion-owned pair. Completion-only pumping must
                    // carry that clear through instead of retaining stale
                    // source-frame evidence from an earlier arm.
                    outDiagnostics.frameFeatures
                        .hiZReflectionQualificationReceipt = {};
                    outDiagnostics.frameFeatures.hiZReflectionQualification =
                        {};
                }
                outDiagnostics.frameFeatures.gpuDrivenCulling
                    .gpuSceneDepthQualification =
                    frame.gpuDrivenCullingStats.gpuSceneDepthQualification;
                outDiagnostics.frameFeatures.gpuDrivenCulling
                    .gpuSceneOpaqueQualification =
                    frame.gpuDrivenCullingStats.gpuSceneOpaqueQualification;
                outDiagnostics.frameFeatures.gpuDrivenCulling
                    .directOpaqueRasterReadbackQualification =
                    frame.gpuDrivenCullingStats
                        .directOpaqueRasterReadbackQualification;
            }
            // PollCompletion/RetireCompleted has just run on the owning
            // thread. Refresh the queue so an idle completion pump can expose
            // terminal retirement without another frame submission.
            outDiagnostics.retirement = m_retirementQueue.GetDiagnostics();
        }

        bool HasRetirementFailure() const noexcept override
        {
            return m_uploadProcessor.HasRetirementFailure();
        }

        RenderRuntimeResult QueryRuntimeStatus() const override
        {
            auto result = MakeDeviceRuntimeResult();
            if (result.code == RenderRuntimeCode::Running && HasRetirementFailure())
            {
                result.code = RenderRuntimeCode::OwnershipViolation;
                result.message = "Render resource retirement failed, ownership retained for shutdown";
            }
            return result;
        }

        RenderShutdownResult Shutdown(
            RenderTeardownMode mode) noexcept override
        {
            RenderShutdownResult result;
            switch (mode)
            {
            case RenderTeardownMode::NormalDrain:
                result.code = RenderShutdownCode::Completed;
                break;
            case RenderTeardownMode::FatalTimeout:
                result.code = RenderShutdownCode::TimedOut;
                break;
            case RenderTeardownMode::DeviceLostTeardown:
            case RenderTeardownMode::None:
                result.code = RenderShutdownCode::ExecutorJoinFailed;
                break;
            }
            const auto recordIncompleteTeardown = [&](const char* diagnostic) noexcept
            {
                if (result.code != RenderShutdownCode::TimedOut)
                {
                    result.code = RenderShutdownCode::ExecutorJoinFailed;
                }
                try
                {
                    if (!result.message.empty())
                        result.message += " | ";
                    result.message += diagnostic;
                }
                catch (...)
                {
                    // Diagnostic storage may fail during exceptional cleanup.
                }
            };
            try
            {
                if (m_context != nullptr)
                {
                    IRHIDevice* const device = m_context->GetDevice();
                    if (device != nullptr)
                    {
                        result.backend = device->GetBackendType();
                    }
                    result.surfaceGeneration =
                        m_context->GetSurface().generation;
                    const auto reportDrainFailure =
                        [&](const char* diagnostic)
                    {
                        const RHIDeviceFault fault = device
                            ? device->GetLastDeviceFault() : RHIDeviceFault{};
                        result.code = RenderRuntimeDetail::ClassifyFailedNativeDrain(fault.status);
                        result.nativeError = fault.nativeError;
                        result.message = fault.message.empty() ? diagnostic : fault.message;
                    };
                    bool bypassCompletion =
                        mode != RenderTeardownMode::NormalDrain;
                    RenderSubmissionTracker* submissionTracker =
                        RenderContextInternalAccess::GetSubmissionTracker(
                            *m_context);
                    if (mode == RenderTeardownMode::DeviceLostTeardown)
                    {
                        reportDrainFailure(
                            "Device-lost teardown completed without waiting for GPU progress");
                    }
                    if (!bypassCompletion && !m_context->DrainForShutdown())
                    {
                        reportDrainFailure("Render shutdown could not verify GPU frame completion");
                        bypassCompletion = true;
                    }
                    if (!bypassCompletion)
                    {
                        const GPUCompletionStatus uploads = m_uploadProcessor.PollCompletion();
                        if (uploads == GPUCompletionStatus::Lost ||
                            m_uploadProcessor.HasPendingCompletionWork())
                        {
                            reportDrainFailure("Render shutdown could not retire all resource uploads");
                            bypassCompletion = true;
                        }
                    }
                    if (bypassCompletion && submissionTracker != nullptr)
                    {
                        submissionTracker->MarkDeviceLost();
                    }
                    if (!bypassCompletion)
                    {
                        // Transfer the terminal Graphics sample before the
                        // drained context is released.
                        RenderGpuFrameTimingSampleBatch graphicsTerminalSpans;
                        static_cast<void>(
                            m_context->ConsumeGpuFrameTimingSamples(
                                graphicsTerminalSpans));
                        if (m_sceneRenderer != nullptr &&
                            submissionTracker != nullptr)
                        {
                            m_sceneRenderer
                                ->PollRenderQualityPerformanceCompletion(
                                    *submissionTracker,
                                    graphicsTerminalSpans);
                        }
                        m_shutdownGpuFrameTiming =
                            GetGpuTimingDiagnostics();
                    }
                    if (m_sceneRenderer != nullptr)
                    {
                        PopulateWorkBudget(m_shutdownWorkBudget);
                        m_sceneRenderer->Shutdown(bypassCompletion);
                        m_sceneRenderer.reset();
                    }
                    if (bypassCompletion)
                    {
                        m_uploadProcessor.ShutdownDeviceLost();
                    }
                    else
                    {
                        m_uploadProcessor.Shutdown();
                    }
                    if (HasRetirementFailure())
                        recordIncompleteTeardown("Render shutdown could not transfer all resource ownership");
                    m_resourceRegistry.Shutdown();
                    if (!bypassCompletion)
                    {
                        const GPUCompletionStatus retirement = m_retirementQueue.Poll();
                        if (retirement == GPUCompletionStatus::Lost ||
                            m_retirementQueue.GetDiagnostics().entryCount != 0)
                        {
                            reportDrainFailure("Render shutdown retained resources without GPU completion");
                            bypassCompletion = true;
                            if (submissionTracker != nullptr)
                            {
                                submissionTracker->MarkDeviceLost();
                            }
                        }
                    }
                    if (bypassCompletion)
                    {
                        static_cast<void>(
                            m_retirementQueue.ForceDeviceLostTeardown());
                    }
                    // The normal path already waited above; the failure path
                    // must never issue a device-wide wait.
                    m_context->Shutdown(false);
                    const RHINativeValidationDiagnostics& finalNative =
                        m_context->GetShutdownNativeValidationDiagnostics();
                    m_shutdownNativeValidation.available =
                        finalNative.available;
                    m_shutdownNativeValidation.enabled =
                        finalNative.enabled;
                    m_shutdownNativeValidation.readComplete =
                        finalNative.readComplete;
                    m_shutdownNativeValidation.messageCount =
                        finalNative.messageCount;
                    m_shutdownNativeValidation.warningCount =
                        finalNative.warningCount;
                    m_shutdownNativeValidation.errorCount =
                        finalNative.errorCount;
                    m_shutdownNativeValidation.corruptionCount =
                        finalNative.corruptionCount;
                    m_context.reset();
                }
            }
            catch (const std::exception& exception)
            {
                recordIncompleteTeardown("Render consumer cleanup threw");
                recordIncompleteTeardown(exception.what());
            }
            catch (...)
            {
                recordIncompleteTeardown("Render consumer cleanup threw");
            }
            return result;
        }

        void PopulateTeardownDiagnostics(
            RenderDiagnosticsSnapshot& outDiagnostics) const noexcept override
        {
            if (m_workBudget)
            {
                outDiagnostics.workBudget = m_shutdownWorkBudget;
                outDiagnostics.workBudget.accounting = m_workBudget->GetSnapshot();
                outDiagnostics.workBudget.poolRequirementBytes = 0;
                outDiagnostics.workBudget.poolEstimatedBytes = 0;
            }
            if (m_shutdownNativeValidation.available)
            {
                // Native validation counters are a value snapshot captured
                // after Render children are destroyed. They are safe to
                // publish on every teardown path and never map GPU memory.
                outDiagnostics.nativeValidation =
                    m_shutdownNativeValidation;
            }
        }

    private:
        void PopulateWorkBudget(RenderWorkBudgetDiagnostics& out) const noexcept
        {
            if (!m_workBudget)
                return;
            const auto& uploads = m_uploadProcessor.GetStats();
            out = {
                .enabled = true,
                .accounting = m_workBudget->GetSnapshot(),
                .estimatedDeviceUploads = uploads.estimatedDeviceUploads,
                .queriedDeviceUploads = uploads.queriedDeviceUploads,
                .deniedUploads = m_deniedUploads,
                .deferredUploads = m_deferredUploads};
            if (const auto* pool = m_sceneRenderer ? m_sceneRenderer->GetTransientResourcePool() : nullptr)
            {
                const auto& stats = pool->GetStats();
                out.poolRequirementBytes = stats.budgetRequirementBytes;
                out.poolEstimatedBytes = stats.budgetEstimatedBytes;
                out.poolRejections = stats.budgetRejections;
                out.poolReserveSkips = stats.budgetReserveSkips;
            }
        }

        struct CaptureReadback
        {
            RHIBufferRef buffer{};
            uint64 byteSize = 0;
            uint64 requestId = 0;
            uint64 frameSequence = 0;
            bool pixelProbeRequested = false;
            bool recorded = false;
        };

        [[nodiscard]] static uint64 ElapsedNanoseconds(
            std::chrono::steady_clock::time_point start) noexcept
        {
            return static_cast<uint64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count());
        }

        void RetainGpuFrameTimingSamples(
            const RenderGpuFrameTimingSampleBatch& completed)
        {
            if (!m_retainGpuFrameTimingSamples ||
                (completed.count == 0 && completed.failureCount == 0))
            {
                return;
            }

            m_recentGpuFrameTimingSamples =
                std::make_shared<RenderGpuFrameTimingSampleBatch>(
                    MergeRecentFrameTimings(m_recentGpuFrameTimingSamples.get(), completed));
        }

        void PopulateGpuTimingDiagnostics(
            RenderDiagnosticsSnapshot& outDiagnostics) const
        {
            outDiagnostics.gpuFrameTiming = GetGpuTimingDiagnostics();
            outDiagnostics.recentGpuFrameTimingSamples =
                m_recentGpuFrameTimingSamples;
        }

        void PopulateRenderQualityDiagnostics(
            RenderDiagnosticsSnapshot& outDiagnostics) const
        {
            if (m_sceneRenderer == nullptr)
            {
                outDiagnostics.qualificationCapture = {};
                outDiagnostics.qualityPerformance = {};
                return;
            }
            outDiagnostics.qualificationCapture.requestPending =
                m_sceneRenderer->IsQualificationCaptureAwaitingGraphRecord();
            outDiagnostics.qualificationCapture.capture =
                m_sceneRenderer->GetQualificationCaptureDiagnostics();
            outDiagnostics.qualificationCapture.completedBundle =
                m_sceneRenderer->GetQualificationCaptureBundle();
            outDiagnostics.qualificationCapture.passTiming =
                m_sceneRenderer->GetQualificationPassTimingDiagnostics();
            const std::span<const RenderGraphPassTimingSample> completedTiming =
                m_sceneRenderer->GetQualificationPassTimingSamples();
            outDiagnostics.qualificationCapture.completedPassTimings.assign(
                completedTiming.begin(), completedTiming.end());
            outDiagnostics.qualityPerformance.requestPending =
                m_sceneRenderer->IsRenderQualityPerformanceAwaitingFrame();
            outDiagnostics.qualityPerformance.session =
                m_sceneRenderer->GetRenderQualityPerformanceDiagnostics();
            outDiagnostics.qualityPerformance.completedEvidence =
                m_sceneRenderer->GetRenderQualityPerformanceEvidence();
        }

        [[nodiscard]] RenderGpuFrameTimingDiagnostics
            GetGpuTimingDiagnostics() const
        {
            if (m_context == nullptr)
            {
                return m_shutdownGpuFrameTiming;
            }

            RenderGpuFrameTimingDiagnostics timing =
                m_context->GetGpuFrameTimingDiagnostics();
            if (timing.timestampFrequency == 0 &&
                m_context->GetDevice() != nullptr)
            {
                const RHICapabilities& capabilities =
                    m_context->GetDevice()->GetCapabilities();
                if (capabilities.supportsTimestampQueries &&
                    capabilities.timestampFrequency != 0)
                {
                    // Preserve explicit startup capability evidence even
                    // before the first delayed completion sample arrives.
                    timing.timestampFrequency = capabilities.timestampFrequency;
                }
            }
            return timing;
        }

        RenderRuntimeResult PresentAcceptedFrame(
            uint64 frameSequence,
            uint64 surfaceGeneration,
            const RenderFrameCaptureRequest& captureRequest,
            RenderCpuFramePhaseDurations& phases,
            std::chrono::steady_clock::time_point& presentReturned,
            bool& lowerClassAtBothEnds)
        {
            RenderRuntimeResult result;
            result.code = RenderRuntimeCode::Running;
            result.backend = m_context != nullptr &&
                                     m_context->GetDevice() != nullptr
                                 ? m_context->GetDevice()->GetBackendType()
                                 : RHIBackendType::None;
            result.frameSequence = frameSequence;
            result.surfaceGeneration = surfaceGeneration;
            if (m_context == nullptr || m_sceneRenderer == nullptr)
            {
                result.code = RenderRuntimeCode::OwnershipViolation;
                result.message = "Accepted frame has no render context or scene renderer";
                return result;
            }
            const auto frameBeginAcquireStart = std::chrono::steady_clock::now();
            const bool frameBegan = m_context->BeginFrame();
            const bool backBufferAcquired =
                frameBegan && m_context->GetCurrentBackBuffer() != nullptr;
            phases.frameBeginAcquire =
                ElapsedNanoseconds(frameBeginAcquireStart);
            if (!frameBegan)
            {
                m_sceneRenderer->ReleaseUnsubmittedFrame();
                RenderRuntimeResult health = MakeDeviceRuntimeResult();
                health.frameSequence = frameSequence;
                health.surfaceGeneration = surfaceGeneration;
                if (health.code != RenderRuntimeCode::Running)
                {
                    return health;
                }
                result.code = RenderRuntimeCode::RenderGraphValidationFailed;
                result.message =
                    "Accepted frame could not acquire a renderable frame slot";
                return result;
            }

            if (!backBufferAcquired)
            {
                const bool aborted = m_context->AbortFrame();
                m_sceneRenderer->ReleaseUnsubmittedFrame();
                RenderRuntimeResult health = MakeDeviceRuntimeResult();
                health.frameSequence = frameSequence;
                health.surfaceGeneration = surfaceGeneration;
                if (health.code != RenderRuntimeCode::Running)
                {
                    return health;
                }
                if (!aborted)
                {
                    result.code = RenderRuntimeCode::OwnershipViolation;
                    result.message =
                        "Accepted frame could not retire its presentation image after acquisition failed";
                    return result;
                }
                result.code = RenderRuntimeCode::SurfaceNotReady;
                result.message = "The native presentation image could not be acquired";
                return result;
            }

            RenderFrameExecutionResult executionResult = [&]
            {
                const ScopedRenderSetupMeasurement measure("RenderAcceptedFrame");
                return m_sceneRenderer->RenderAcceptedFrame();
            }();
            // Sample before capture, submission and Present can move the thread.
            lowerClassAtBothEnds = lowerClassAtBothEnds && IsRenderWorkerOnLowerClass();
            if (executionResult.code != RenderFrameExecutionCode::Rendered)
            {
                // End the active recording before releasing descriptor sets and
                // other objects referenced by that command buffer. Releasing
                // first invalidates Vulkan command-buffer state while AbortFrame
                // is still required to finish the recording.
                if (!m_context->AbortFrame())
                {
                    result.code = RenderRuntimeCode::OwnershipViolation;
                    result.message =
                        "Accepted frame failed to retire its acquired presentation image";
                    m_sceneRenderer->ReleaseUnsubmittedFrame();
                    return result;
                }
                m_sceneRenderer->ReleaseUnsubmittedFrame();
                result.code = RenderRuntimeCode::RenderGraphValidationFailed;
                result.message =
                    "Accepted frame failed RenderGraph validation or recording";
                return result;
            }

            const SceneRendererCpuFrameTiming& rendererTiming =
                m_sceneRenderer->GetCurrentCpuFrameTiming();
            phases.visibilityAndDrawPlanning =
                rendererTiming.visibilityAndDrawPlanning;
            phases.renderPrepare = rendererTiming.renderPrepare;
            phases.policy = rendererTiming.policy;
            phases.graphBuild = rendererTiming.graphBuild;
            phases.graphCompile = rendererTiming.graphCompile;
            phases.graphRealizeRecord = rendererTiming.graphRealizeRecord;

            CaptureReadback capture = PrepareCapture(
                captureRequest,
                frameSequence);
            const auto frameEndSubmitStart = std::chrono::steady_clock::now();
            const GPUCompletionPoint submittedPoint = m_context->EndFrame();
            const bool presentationImageStillAcquired =
                m_context->HasAcquiredPresentationImage();
            phases.frameEndSubmit =
                ElapsedNanoseconds(frameEndSubmitStart);
            if (submittedPoint.value == 0)
            {
                m_sceneRenderer->ReleaseUnsubmittedFrame();
                RenderRuntimeResult health = MakeDeviceRuntimeResult();
                health.frameSequence = frameSequence;
                health.surfaceGeneration = surfaceGeneration;
                if (health.code != RenderRuntimeCode::Running)
                {
                    return health;
                }
                if (presentationImageStillAcquired)
                {
                    result.code = RenderRuntimeCode::OwnershipViolation;
                    result.message =
                        "Graphics submission failed after acquiring a presentation image";
                    return result;
                }
                result.code = RenderRuntimeCode::RenderGraphValidationFailed;
                result.message =
                    "Graphics submission did not produce a completion point";
                return result;
            }
            RecordFirstSubmitted(frameSequence, submittedPoint.value);

            GPUCompletionToken completion;
            const bool completionTokenRepresented =
                InsertGPUCompletionPoint(completion, submittedPoint);
            if (!completionTokenRepresented)
            {
                result.code = RenderRuntimeCode::OwnershipViolation;
                result.message =
                    "Graphics submission point could not be represented by an exact token";
            }

            // Submission ownership must be transferred as soon as exact completion
            // evidence exists. Once EndFrame succeeds, the acquired image must
            // still be presented even when later qualification fails.
            const bool submissionOwnershipTransferred =
                completionTokenRepresented &&
                m_sceneRenderer->NotifySubmission(completion);
            const bool submissionSemanticallyQualified =
                submissionOwnershipTransferred &&
                m_sceneRenderer
                    ->IsPendingSubmissionSemanticallyQualified();
            const bool referencedResourcesStamped =
                submissionOwnershipTransferred &&
                StampReferencedResources(
                    executionResult.referencedResources, completion);
            const bool frameQualificationAccepted =
                submissionOwnershipTransferred && referencedResourcesStamped &&
                submissionSemanticallyQualified;
            if (completionTokenRepresented &&
                !submissionOwnershipTransferred)
            {
                result.code = RenderRuntimeCode::OwnershipViolation;
                result.message =
                    "Submitted frame completion did not match its recorded ownership boundary";
            }
            else if (completionTokenRepresented &&
                     !referencedResourcesStamped)
            {
                result.code = RenderRuntimeCode::OwnershipViolation;
                result.message =
                    "Submitted frame resources could not be stamped by exact generation";
            }
            else if (completionTokenRepresented &&
                     !submissionSemanticallyQualified)
            {
                result.code = RenderRuntimeCode::RenderGraphValidationFailed;
                result.message =
                    "Submitted frame failed exact semantic qualification";
            }
            const auto presentStart = std::chrono::steady_clock::now();
            const RHIPresentResult presentResult = m_context->PresentForFrame(frameSequence);
            presentReturned = std::chrono::steady_clock::now();
            phases.present = static_cast<uint64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    presentReturned - presentStart).count());
            RenderRuntimeResult health = MakeDeviceRuntimeResult();
            health.frameSequence = frameSequence;
            health.surfaceGeneration = surfaceGeneration;
            const bool presentAccepted = IsRHIPresentAccepted(presentResult);
            health.submissionNotPresented = !presentAccepted;
            result.submissionNotPresented = !presentAccepted;
            if (!presentAccepted || health.code != RenderRuntimeCode::Running)
            {
                if (capture.recorded &&
                    (!completionTokenRepresented ||
                     !m_retirementQueue.Enqueue(
                         {completion, Ref<RefCounted>(capture.buffer), capture.byteSize})))
                {
                    m_context->WaitIdle();
                }
                if (!presentAccepted)
                {
                    RejectUnpresentedCapture(capture);
                    m_sceneRenderer->DiscardUnpresentedFrame();
                }
                if (health.code != RenderRuntimeCode::Running)
                {
                    return health;
                }
                if (presentResult == RHIPresentResult::Failed)
                {
                    result.code = RenderRuntimeCode::OwnershipViolation;
                    result.message = "The backend failed to present the submitted frame";
                }
                return result;
            }
            // Binding must precede an optional capture's WaitIdle: otherwise
            // the submitted slot may be drained before timing ownership is
            // attached to the exact submitted completion point.
            const bool terminalTimingBound =
                m_context->BindSubmittedFrameTiming(submittedPoint, frameSequence);
            if (!terminalTimingBound && m_retainGpuFrameTimingSamples)
            {
                // The frame was presented but no timestamp pair will ever be
                // delivered. Report only the identity, never a zero duration.
                RenderGpuFrameTimingSampleBatch unavailable;
                unavailable.failureCount = 1;
                unavailable.failures[0] = {frameSequence, submittedPoint.value};
                RetainGpuFrameTimingSamples(unavailable);
            }
            CompleteCapture(capture);
            m_sceneRenderer->MarkAcceptedFramePresented(
                frameQualificationAccepted, terminalTimingBound);
            RecordFirstPresent(frameSequence);
            return result;
        }

        RHISwapChainResizeResult RecreateSwapChain()
        {
            if (!m_context->WaitForSurfaceGeneration())
            {
                return RHISwapChainResizeResult::Failed;
            }

            m_sceneRenderer->PrepareForSwapChainResize();
            static_cast<void>(m_retirementQueue.Poll());
            const HAL::NativeSurfaceDesc& surface = m_context->GetSurface();
            return m_context->TryResizeSwapChain(surface.width, surface.height);
        }

        RenderRuntimeResult PresentDeterministicClear(
            uint64 surfaceGeneration)
        {
            RenderRuntimeResult result;
            result.code = RenderRuntimeCode::Running;
            result.backend = m_context != nullptr &&
                                     m_context->GetDevice() != nullptr
                                 ? m_context->GetDevice()->GetBackendType()
                                 : RHIBackendType::None;
            result.surfaceGeneration = surfaceGeneration;
            if (m_context == nullptr)
            {
                result.code = RenderRuntimeCode::OwnershipViolation;
                result.message = "Resize redraw has no render context";
                return result;
            }
            if (!m_context->BeginFrame())
            {
                RenderRuntimeResult health = MakeDeviceRuntimeResult();
                health.surfaceGeneration = surfaceGeneration;
                if (health.code != RenderRuntimeCode::Running)
                {
                    return health;
                }
                result.code = RenderRuntimeCode::RenderGraphValidationFailed;
                result.message = "Resize redraw could not acquire a renderable frame slot";
                return result;
            }
            RHICommandContext* commandContext =
                m_context->GetGraphicsContext();
            RHITexture* backBuffer = m_context->GetCurrentBackBuffer();
            RHITextureView* backBufferView =
                m_context->GetCurrentBackBufferView();
            if (commandContext == nullptr || backBuffer == nullptr ||
                backBufferView == nullptr)
            {
                if (!m_context->AbortFrame())
                {
                    result.code = RenderRuntimeCode::OwnershipViolation;
                    result.message =
                        "Resize redraw failed to retire its acquired presentation image";
                    return result;
                }
                RenderRuntimeResult health = MakeDeviceRuntimeResult();
                if (health.code != RenderRuntimeCode::Running)
                {
                    return health;
                }
                result.code = commandContext && !backBuffer
                    ? RenderRuntimeCode::SurfaceNotReady
                    : RenderRuntimeCode::SurfaceCreationFailed;
                result.message = "Resize redraw has no renderable back buffer";
                return result;
            }
            commandContext->TextureBarrier(backBuffer,
                                           RHIResourceState::Undefined,
                                           RHIResourceState::RenderTarget);
            RHIRenderPassDesc clearPass;
            clearPass.AddColorAttachment(
                backBufferView,
                RHILoadOp::Clear,
                RHIStoreOp::Store,
                RHIClearColor{0.015625f, 0.0234375f, 0.03125f, 1.0f});
            commandContext->BeginRenderPass(clearPass);
            commandContext->EndRenderPass();
            commandContext->TextureBarrier(backBuffer,
                                           RHIResourceState::RenderTarget,
                                           RHIResourceState::Present);
            const GPUCompletionPoint submittedPoint = m_context->EndFrame();
            const bool presentationImageStillAcquired =
                m_context->HasAcquiredPresentationImage();
            if (submittedPoint.value == 0)
            {
                RenderRuntimeResult health = MakeDeviceRuntimeResult();
                health.surfaceGeneration = surfaceGeneration;
                if (health.code != RenderRuntimeCode::Running)
                {
                    return health;
                }
                if (presentationImageStillAcquired)
                {
                    result.code = RenderRuntimeCode::OwnershipViolation;
                    result.message =
                        "Resize redraw submission failed after acquiring a presentation image";
                    return result;
                }
                result.code = RenderRuntimeCode::RenderGraphValidationFailed;
                result.message = "Resize redraw submission failed";
                return result;
            }
            const RHIPresentResult presentResult = m_context->Present();
            RenderRuntimeResult health = MakeDeviceRuntimeResult();
            health.surfaceGeneration = surfaceGeneration;
            if (health.code == RenderRuntimeCode::Running)
            {
                // A resize clear only establishes the new swap-chain surface.
                // It is not an accepted RenderFramePacket and must never
                // consume the startup milestones used to measure the first
                // application frame.
                if (IsRHIPresentAccepted(presentResult))
                {
                    RecordFirstSurfaceClear(surfaceGeneration, submittedPoint.value);
                }
                else if (presentResult == RHIPresentResult::Failed)
                {
                    health.code = RenderRuntimeCode::OwnershipViolation;
                    health.message = "The backend failed to present the resize clear";
                }
                else
                {
                    health.code = RenderRuntimeCode::SurfaceNotReady;
                    health.message = "The resize clear has not been presented";
                }
            }
            return health;
        }

        void RecordFirstSubmitted(uint64 frameSequence,
                                  uint64 completionValue)
        {
            if (m_firstSubmittedTraceRecorded)
                return;
            Diagnostics::RecordTraceInstant(
                m_startupTraceContext,
                "FirstFrameSubmitted",
                {{"sequence", frameSequence},
                 {"completionValue", completionValue}});
            m_firstSubmittedTraceRecorded = true;
        }

        void RecordFirstPresent(uint64 frameSequence)
        {
            if (m_firstPresentTraceRecorded)
                return;
            Diagnostics::RecordTraceInstant(
                m_startupTraceContext,
                "FirstSwapchainPresentAccepted",
                {{"sequence", frameSequence}});
            m_firstPresentTraceRecorded = true;
        }

        void RecordFirstSurfaceClear(uint64 surfaceGeneration,
                                     uint64 completionValue)
        {
            if (m_firstSurfaceClearTraceRecorded)
                return;
            Diagnostics::RecordTraceInstant(
                m_startupTraceContext,
                "FirstSurfaceClearPresentAccepted",
                {{"surfaceGeneration", surfaceGeneration},
                 {"completionValue", completionValue}});
            m_firstSurfaceClearTraceRecorded = true;
        }

        RenderRuntimeResult MakeDeviceRuntimeResult() const
        {
            RenderRuntimeResult result;
            result.code = RenderRuntimeCode::Running;
            result.lifecycle = RenderLifecycleState::Running;
            if (m_context == nullptr || m_context->GetDevice() == nullptr)
            {
                return result;
            }

            IRHIDevice* device = m_context->GetDevice();
            result.backend = device->GetBackendType();
            result.surfaceGeneration = m_context->GetSurface().generation;
            const RHIDeviceRuntimeStatus status =
                device->QueryRuntimeStatus();
            if (status == RHIDeviceRuntimeStatus::Ready)
            {
                return result;
            }

            const RHIDeviceFault fault = device->GetLastDeviceFault();
            result.code = RenderRuntimeDetail::ClassifyNativeRuntimeStatus(fault.status);
            result.nativeError = fault.nativeError;
            result.message = fault.message;
            if (result.message.empty())
            {
                result.message =
                    fault.IsDeviceLost()
                        ? "RHI backend reported device loss"
                        : "RHI backend reported a terminal runtime error";
            }
            return result;
        }

        bool StampReferencedResources(
            const std::vector<RenderResourceHandle>& resources,
            const GPUCompletionToken& completion)
        {
            return m_resourceRegistry.MergeLastUseClosure(resources,
                                                          completion);
        }

        CaptureReadback PrepareCapture(
            const RenderFrameCaptureRequest& request,
            uint64 frameSequence)
        {
            CaptureReadback readback;
            readback.requestId = request.requestId;
            readback.frameSequence = frameSequence;
            readback.pixelProbeRequested = request.pixelProbeEnabled;
            if (request.kind == RenderFrameCaptureKind::None)
            {
                return readback;
            }
            if (request.requestId == m_lastCaptureResult.requestId &&
                m_lastCaptureResult.code !=
                    RenderFrameCaptureResultCode::None)
            {
                return readback;
            }

            RenderFrameCaptureResult capture;
            capture.requestId = request.requestId;
            capture.frameSequence = frameSequence;
            capture.kind = request.kind;
            capture.width = request.width;
            capture.height = request.height;
            if (request.kind != RenderFrameCaptureKind::Color)
            {
                capture.code =
                    RenderFrameCaptureResultCode::UnsupportedKind;
                capture.message =
                    "Only color capture is implemented by the M1 runtime";
                m_lastCaptureResult = std::move(capture);
                return readback;
            }

            RHITexture* backBuffer = m_context->GetCurrentBackBuffer();
            RHICommandContext* commandContext =
                m_context->GetGraphicsContext();
            if (backBuffer == nullptr || commandContext == nullptr ||
                request.width != backBuffer->GetWidth() ||
                request.height != backBuffer->GetHeight())
            {
                capture.code =
                    RenderFrameCaptureResultCode::UnsupportedExtent;
                capture.message =
                    "Capture extent must match the current render surface";
                m_lastCaptureResult = std::move(capture);
                return readback;
            }

            capture.format = backBuffer->GetFormat();
            capture.bytesPerPixel =
                GetFormatBytesPerPixel(capture.format);
            const bool rgba8 = capture.format == RHIFormat::RGBA8_UNORM ||
                               capture.format == RHIFormat::RGBA8_UNORM_SRGB ||
                               capture.format == RHIFormat::BGRA8_UNORM ||
                               capture.format == RHIFormat::BGRA8_UNORM_SRGB;
            if (!rgba8 || capture.bytesPerPixel != 4)
            {
                capture.code =
                    RenderFrameCaptureResultCode::UnsupportedFormat;
                capture.message =
                    "Color capture requires an RGBA8 or BGRA8 surface";
                m_lastCaptureResult = std::move(capture);
                return readback;
            }

            const RHIBackendType backend =
                m_context->GetDevice()->GetBackendType();
            const uint64 tightPitch =
                static_cast<uint64>(request.width) *
                capture.bytesPerPixel;
            const uint64 alignment =
                backend == RHIBackendType::DX12 ||
                        backend == RHIBackendType::Metal
                    ? 256U
                    : 1U;
            const uint64 rowPitch =
                (tightPitch + alignment - 1U) & ~(alignment - 1U);
            if (rowPitch > std::numeric_limits<uint32>::max() ||
                request.height >
                    std::numeric_limits<uint64>::max() / rowPitch)
            {
                capture.code =
                    RenderFrameCaptureResultCode::UnsupportedExtent;
                capture.message = "Capture byte size overflow";
                m_lastCaptureResult = std::move(capture);
                return readback;
            }

            capture.rowPitch = static_cast<uint32>(rowPitch);
            capture.originBottomLeft =
                backend == RHIBackendType::OpenGL;
            readback.byteSize = rowPitch * request.height;

            RHIBufferDesc bufferDesc;
            bufferDesc.size = readback.byteSize;
            bufferDesc.usage = RHIBufferUsage::CopyDst;
            bufferDesc.memoryType = RHIMemoryType::Readback;
            bufferDesc.debugName = "RenderFrameCaptureReadback";
            readback.buffer =
                m_context->GetDevice()->CreateBuffer(bufferDesc);
            if (!readback.buffer)
            {
                capture.code =
                    RenderFrameCaptureResultCode::ResourceCreationFailed;
                capture.message = "Capture readback allocation failed";
                m_lastCaptureResult = std::move(capture);
                return readback;
            }

            RHIBufferTextureCopyDesc copyDesc;
            copyDesc.bufferRowPitch = capture.rowPitch;
            copyDesc.textureRegion =
                {0, 0, request.width, request.height};
            commandContext->TextureBarrier(
                backBuffer,
                RHIResourceState::Present,
                RHIResourceState::CopySource);
            commandContext->CopyTextureToBuffer(
                backBuffer,
                readback.buffer.Get(),
                copyDesc);
            commandContext->TextureBarrier(
                backBuffer,
                RHIResourceState::CopySource,
                RHIResourceState::Present);
            readback.recorded = true;
            m_lastCaptureResult = std::move(capture);
            return readback;
        }

        void RejectUnpresentedCapture(const CaptureReadback& readback)
        {
            if (readback.requestId == 0 ||
                m_lastCaptureResult.requestId != readback.requestId ||
                m_lastCaptureResult.frameSequence != readback.frameSequence)
            {
                return;
            }

            m_lastCaptureResult.code = RenderFrameCaptureResultCode::NotPresented;
            m_lastCaptureResult.message = "The swap chain did not accept the captured frame";
            if (readback.pixelProbeRequested)
            {
                RenderFramePixelProbeResult& probe = m_lastCaptureResult.pixelProbe;
                probe.code = RenderFramePixelProbeResultCode::FinalCaptureUnavailable;
                probe.requestId = readback.requestId;
                probe.frameSequence = readback.frameSequence;
                probe.message = m_lastCaptureResult.message;
            }
        }

        void CompleteCapture(CaptureReadback& readback)
        {
            if (!readback.recorded || !readback.buffer)
            {
                return;
            }

            const bool readbackReady = m_context->WaitIdle();
            const void* mapped = readbackReady ? readback.buffer->Map() : nullptr;
            if (mapped == nullptr)
            {
                m_lastCaptureResult.code =
                    RenderFrameCaptureResultCode::MapFailed;
                m_lastCaptureResult.message = readbackReady
                    ? "Capture readback mapping failed"
                    : "Capture readback did not reach verified GPU completion";
                if (readback.pixelProbeRequested)
                {
                    RenderFramePixelProbeResult& probe =
                        m_lastCaptureResult.pixelProbe;
                    probe.code =
                        RenderFramePixelProbeResultCode::FinalCaptureUnavailable;
                    probe.requestId = readback.requestId;
                    probe.frameSequence = readback.frameSequence;
                    probe.message =
                        "Final BGRA8 capture could not be mapped for the pixel probe";
                }
                return;
            }
            const auto* first = static_cast<const uint8*>(mapped);
            m_lastCaptureResult.bytes.assign(
                first,
                first + readback.byteSize);
            readback.buffer->Unmap();
            m_lastCaptureResult.code =
                RenderFrameCaptureResultCode::Completed;
            m_lastCaptureResult.message.clear();
            // The same successful Present and WaitIdle cover the optional graph copy.
            if (m_sceneRenderer && !m_sceneRenderer->CompleteVirtualGeometryCapture(m_lastCaptureResult))
            {
                m_lastCaptureResult.code = RenderFrameCaptureResultCode::MapFailed;
                m_lastCaptureResult.message = "Generated geometry evidence did not match the captured draw";
                return;
            }

            if (m_sceneRenderer && !m_sceneRenderer->CompleteDisplayCapture(m_lastCaptureResult))
            {
                m_lastCaptureResult.code = RenderFrameCaptureResultCode::MapFailed;
                m_lastCaptureResult.message = "Unverified display input, tone output or exposure buffer";
                return;
            }

            if (!readback.pixelProbeRequested)
            {
                return;
            }

            RenderFramePixelProbeResult probe;
            if (m_sceneRenderer == nullptr ||
                !m_sceneRenderer->CompleteToneMappingPixelProbe(
                    readback.requestId,
                    readback.frameSequence,
                    probe))
            {
                probe.code = RenderFramePixelProbeResultCode::NotRecorded;
                probe.requestId = readback.requestId;
                probe.frameSequence = readback.frameSequence;
                probe.message =
                    "ToneMapping did not retain a pixel probe for the completed frame";
            }

            const auto clearProbeBits = [&probe]()
            {
                probe.preToneRGBA16FloatBits.fill(0);
                probe.finalBGRA8Bits.fill(0);
            };
            if (!probe.IsComplete() ||
                probe.requestId != m_lastCaptureResult.requestId ||
                probe.frameSequence != m_lastCaptureResult.frameSequence)
            {
                if (probe.code == RenderFramePixelProbeResultCode::Completed)
                {
                    probe.code = RenderFramePixelProbeResultCode::ForeignFrame;
                    probe.message =
                        "ToneMapping pixel probe did not match the final capture frame";
                }
                clearProbeBits();
                m_lastCaptureResult.pixelProbe = std::move(probe);
                return;
            }

            const bool bgra8 =
                m_lastCaptureResult.format == RHIFormat::BGRA8_UNORM ||
                m_lastCaptureResult.format == RHIFormat::BGRA8_UNORM_SRGB;
            if (!bgra8 || m_lastCaptureResult.bytesPerPixel != 4 ||
                probe.x >= m_lastCaptureResult.width ||
                probe.y >= m_lastCaptureResult.height)
            {
                probe.code = RenderFramePixelProbeResultCode::UnsupportedFormat;
                probe.message =
                    "Pixel probe requires the completed final capture to be BGRA8";
                clearProbeBits();
                m_lastCaptureResult.pixelProbe = std::move(probe);
                return;
            }

            const uint32 sourceY = m_lastCaptureResult.originBottomLeft
                                       ? m_lastCaptureResult.height - 1U - probe.y
                                       : probe.y;
            const uint64 byteOffset =
                static_cast<uint64>(sourceY) * m_lastCaptureResult.rowPitch +
                static_cast<uint64>(probe.x) * m_lastCaptureResult.bytesPerPixel;
            if (byteOffset > m_lastCaptureResult.bytes.size() ||
                m_lastCaptureResult.bytes.size() - byteOffset < 4U)
            {
                probe.code = RenderFramePixelProbeResultCode::FinalCaptureUnavailable;
                probe.message =
                    "Completed final capture does not contain the requested pixel";
                clearProbeBits();
                m_lastCaptureResult.pixelProbe = std::move(probe);
                return;
            }

            const uint8* const finalPixel =
                m_lastCaptureResult.bytes.data() + byteOffset;
            probe.finalBGRA8Bits = {
                finalPixel[0], finalPixel[1], finalPixel[2], finalPixel[3]};
            m_lastCaptureResult.pixelProbe = std::move(probe);
        }

        std::unique_ptr<RenderContext> m_context;
        uint64 m_preparedResizeGeneration = 0;
        uint64 m_pendingClearGeneration = 0;
        ShaderProgramProviderFactory m_shaderProgramProviderFactory;
        std::shared_ptr<RenderWorkBudget> m_workBudget;
        RenderWorkBudgetDiagnostics m_shutdownWorkBudget{};
        uint64 m_deniedUploads = 0;
        uint64 m_deferredUploads = 0;
        std::unique_ptr<SceneRenderer> m_sceneRenderer;
        RenderRetirementQueue m_retirementQueue;
        RenderResourceRegistry m_resourceRegistry;
        RenderUploadProcessor m_uploadProcessor;
        RenderFrameCaptureResult m_lastCaptureResult{};
        RenderCpuFrameTimingDiagnostics m_lastCpuFrameTiming{};
        std::chrono::steady_clock::time_point m_previousPresentReturned{};
        uint64 m_previousPresentSurfaceGeneration = 0;
        RenderGpuFrameTimingDiagnostics m_shutdownGpuFrameTiming{};
        std::shared_ptr<const RenderGpuFrameTimingSampleBatch>
            m_recentGpuFrameTimingSamples{};
        bool m_retainGpuFrameTimingSamples = false;
        bool m_captureGraphSetupTiming = false;
        RenderWorkerObservation m_workerObservation = RenderWorkerObservation::Disabled;
        RenderWorkerBudget m_workerBudget;
        bool m_sampleFrameMemory = false;
        RenderNativeValidationDiagnostics m_shutdownNativeValidation{};
        Diagnostics::TraceContext m_startupTraceContext{};
        bool m_firstSubmittedTraceRecorded = false;
        bool m_firstPresentTraceRecorded = false;
        bool m_firstSurfaceClearTraceRecorded = false;
    };

    class ClearPresentRuntimeFactory final : public IRenderRuntimeFactory,
                                             public NonMovable
    {
    public:
        explicit ClearPresentRuntimeFactory(
            ShaderProgramProviderFactory shaderProgramProviderFactory,
            std::shared_ptr<RenderWorkBudget> workBudget)
            : m_shaderProgramProviderFactory(
                  std::move(shaderProgramProviderFactory))
            , m_workBudget(std::move(workBudget))
        {
        }

        [[nodiscard]] std::unique_ptr<IRenderFrameConsumer>
            CreateFrameConsumer() override
        {
            return std::make_unique<ClearPresentFrameConsumer>(
                m_shaderProgramProviderFactory, m_workBudget);
        }

    private:
        ShaderProgramProviderFactory m_shaderProgramProviderFactory;
        std::shared_ptr<RenderWorkBudget> m_workBudget;
    };
} // namespace

RenderSubsystem::RenderSubsystem() = default;
RenderSubsystem::~RenderSubsystem() = default;

void RenderSubsystem::Initialize()
{
    if (m_initializeAttempted)
    {
        if (m_runtimeConfigured)
        {
            const RenderRuntimeResult result = GetLastRuntimeResult();
            if (result.code != RenderRuntimeCode::Running)
            {
                throw RenderSubsystemInitializationError(result);
            }
        }
        return;
    }
    m_initializeAttempted = true;

    if (!m_runtimeConfigured || m_runtime == nullptr)
    {
        throw std::logic_error(
            "RenderSubsystem requires Configure before Initialize");
    }
    const RenderRuntimeResult result = m_runtime->Start();
    m_preRuntimeResult = result;
    if (result.code != RenderRuntimeCode::Running)
    {
        throw RenderSubsystemInitializationError(result);
    }
}

void RenderSubsystem::Configure(const RenderRuntimeConfig& config,
                                const HAL::NativeSurfaceDesc& surface,
                                ShaderProgramProviderFactory
                                    shaderProgramProviderFactory)
{
    Configure(config, surface, std::move(shaderProgramProviderFactory),
              config.workBudget ? std::make_shared<RenderWorkBudget>(*config.workBudget) : nullptr);
}

void RenderSubsystem::Configure(const RenderRuntimeConfig& config,
                                const HAL::NativeSurfaceDesc& surface,
                                ShaderProgramProviderFactory shaderProgramProviderFactory,
                                std::shared_ptr<RenderWorkBudget> workBudget)
{
    if (m_initializeAttempted)
    {
        throw std::logic_error(
            "RenderSubsystem::Configure is only valid before Initialize");
    }
    if (!shaderProgramProviderFactory)
    {
        throw std::invalid_argument(
            "RenderSubsystem requires a shader program provider factory");
    }

    if (config.workBudget.has_value() != static_cast<bool>(workBudget) ||
        (workBudget && workBudget->GetSnapshot().limits != *config.workBudget))
    {
        throw std::invalid_argument("Render work budget does not match the requested configuration");
    }
    auto runtime = std::make_unique<RenderThreadRuntime>(
        config,
        surface,
        RenderExecutorKind::Dedicated,
        CreateDedicatedRenderExecutor(),
        std::make_unique<ClearPresentRuntimeFactory>(
            std::move(shaderProgramProviderFactory), std::move(workBudget)));
    m_runtime = std::move(runtime);
    m_runtimeConfig = config;
    m_runtimeSurface = surface;
    m_runtimeConfigured = true;
    m_preRuntimeResult = {};
    m_preShutdownResult = {};
}

RenderFramePublishResult RenderSubsystem::TryPublishFrameSet(
    std::unique_ptr<const RenderSceneUpdateBatch> sceneUpdate,
    std::unique_ptr<const RenderFramePacketV5> frameV5)
{
    if (m_runtime == nullptr)
    {
        RenderFramePublishResult result;
        result.code = RenderFramePublishCode::NotRunning;
        result.resultClass = ClassifyRenderFramePublishCode(result.code);
        return result;
    }
    return m_runtime->TryPublishFrameSet(std::move(sceneUpdate),
                                         std::move(frameV5));
}

RenderResizeResult RenderSubsystem::RequestResize(
    const HAL::NativeSurfaceDesc& surface)
{
    if (m_runtime == nullptr)
    {
        RenderResizeResult result;
        result.code = RenderResizeCode::NotRunning;
        result.resultClass = ClassifyRenderResizeCode(result.code);
        result.generation = surface.generation;
        return result;
    }
    RenderResizeResult result = m_runtime->RequestResize(surface);
    if (result.code == RenderResizeCode::Accepted ||
        result.code == RenderResizeCode::CoalescedOlder)
    {
        m_runtimeSurface = surface;
    }
    return result;
}

RenderDiagnosticsSnapshot RenderSubsystem::GetDiagnosticsSnapshot() const
{
    return m_runtime != nullptr ? m_runtime->GetDiagnosticsSnapshot()
                                : RenderDiagnosticsSnapshot{};
}

std::shared_ptr<const RenderDiagnosticsSnapshot>
    RenderSubsystem::AcquireDiagnosticsSnapshot() const noexcept
{
    return m_runtime ? m_runtime->AcquireDiagnosticsSnapshot() : nullptr;
}

std::shared_ptr<const RenderDiagnosticsSnapshot>
    RenderSubsystem::WaitForDiagnosticsChange(
        uint64 observedPublicationSequence,
        std::chrono::steady_clock::time_point deadline) const
{
    return m_runtime != nullptr
        ? m_runtime->WaitForDiagnosticsChange(observedPublicationSequence, deadline)
        : nullptr;
}

RenderRuntimeResult RenderSubsystem::GetLastRuntimeResult() const
{
    return m_runtime != nullptr ? m_runtime->GetLastRuntimeResult()
                                : m_preRuntimeResult;
}

RenderShutdownResult RenderSubsystem::GetLastShutdownResult() const
{
    return m_runtime != nullptr ? m_runtime->GetLastShutdownResult()
                                : m_preShutdownResult;
}

bool RenderSubsystem::RequestCompletionPump() noexcept
{
    return m_runtime != nullptr && m_runtime->RequestCompletionPump();
}

    bool RenderSubsystem::RequestCompletionPoll() noexcept
    {
        return m_runtime != nullptr && m_runtime->RequestCompletionPoll();
    }

    bool RenderSubsystem::RequestGPUSceneCullingQualificationCapture() noexcept
    {
        return m_runtime != nullptr &&
               m_runtime->RequestGPUSceneCullingQualificationCapture();
    }

    bool RenderSubsystem::RequestDirectOpaqueRasterReadbackQualificationCapture()
        noexcept
    {
        return m_runtime != nullptr &&
               m_runtime
                   ->RequestDirectOpaqueRasterReadbackQualificationCapture();
    }

    bool RenderSubsystem::RequestQualificationCaptureBundle() noexcept
    {
        return m_runtime != nullptr &&
               m_runtime->RequestQualificationCaptureBundle();
    }

    bool RenderSubsystem::RequestRenderQualityPerformanceSession() noexcept
    {
        return m_runtime != nullptr &&
               m_runtime->RequestRenderQualityPerformanceSession();
    }

    bool RenderSubsystem::RequestExposureQualificationProbe() noexcept
    {
        return m_runtime != nullptr &&
               m_runtime->RequestExposureQualificationProbe();
    }

    bool RenderSubsystem::RequestAmbientOcclusionQualificationProbe() noexcept
    {
        return m_runtime != nullptr &&
               m_runtime->RequestAmbientOcclusionQualificationProbe();
    }

    bool RenderSubsystem::RequestToonOutlineQualificationProbe() noexcept
    {
        return m_runtime != nullptr &&
               m_runtime->RequestToonOutlineQualificationProbe();
    }

    bool RenderSubsystem::RequestHiZReflectionQualificationProbe() noexcept
    {
        return m_runtime != nullptr &&
               m_runtime->RequestHiZReflectionQualificationProbe();
    }

    RenderToonOutlineQualificationRequestResult
    RenderSubsystem::GetToonOutlineQualificationProbeRequestResult() const noexcept
    {
        if (m_runtime != nullptr)
        {
            return m_runtime->GetToonOutlineQualificationProbeRequestResult();
        }

        return {
            .state = RenderToonOutlineQualificationRequestState::RejectedByRuntimeShutdown,
            .diagnostic = "render runtime is not initialized"
        };
    }

    RenderHiZReflectionQualificationRequestResult
    RenderSubsystem::GetHiZReflectionQualificationProbeRequestResult() const noexcept
    {
        if (m_runtime != nullptr)
        {
            return m_runtime
                ->GetHiZReflectionQualificationProbeRequestResult();
        }

        return {
            .state = RenderHiZReflectionQualificationRequestState::
                RejectedByRuntimeShutdown,
            .targetFrameSequence = 0,
            .diagnostic = "render runtime is not initialized"
        };
    }

    void RenderSubsystem::Deinitialize()
{
    RVX_CORE_DEBUG("RenderSubsystem deinitializing...");

    if (m_runtime != nullptr)
    {
        m_preShutdownResult = m_runtime->Stop();
    }
    RVX_CORE_INFO("RenderSubsystem dedicated runtime deinitialized");
}

RenderResourceReserveResult RenderSubsystem::ReserveResource(
    AssetId assetId,
    RenderResourceKind kind) noexcept
{
    return m_runtime != nullptr ? m_runtime->ReserveResource(assetId, kind)
                                : RenderResourceReserveResult{};
}

RenderUploadEnqueueResult RenderSubsystem::TryEnqueueUpload(
    const ResourceUploadRequestRef& request) noexcept
{
    return m_runtime != nullptr ? m_runtime->TryEnqueueUpload(request)
                                : RenderUploadEnqueueResult{};
}

RenderReleaseResult RenderSubsystem::RequestRelease(
    RenderResourceHandle handle) noexcept
{
    return m_runtime != nullptr ? m_runtime->RequestRelease(handle)
                                : RenderReleaseResult{};
}

RenderResourceStatus RenderSubsystem::QueryResourceStatus(
    RenderResourceHandle handle) const noexcept
{
    return m_runtime != nullptr ? m_runtime->QueryResourceStatus(handle)
                                : RenderResourceStatus{};
}

bool RenderSubsystem::IsAvailableForRendering(
    RenderResourceHandle handle) const noexcept
{
    return m_runtime != nullptr && m_runtime->IsAvailableForRendering(handle);
}

bool RenderSubsystem::IsReady() const
{
    return m_runtime != nullptr && m_runtime->IsReady();
}

} // namespace RVX
