/**
 * @file EcsRenderRuntimeComposition.cpp
 * @brief Engine-global pure ECS frozen-scene render composition.
 */

#include "EcsRenderRuntimeComposition.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Render/RenderDiagnostics.h"
#include "Render/RenderSubsystem.h"
#include "RenderContracts/RenderFrameValidation.h"
#include "RenderContracts/RenderWorkBudget.h"
#include "Resource/ResourceSubsystem.h"
#include "Runtime/Window/WindowSubsystem.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <limits>
#include <stdexcept>
#include <utility>

namespace RVX
{
namespace
{
    std::atomic<uint64> g_nextRenderViewFamilyId{1};

    [[nodiscard]] uint64 AllocateRenderViewFamilyId() noexcept
    {
        uint64 candidate = g_nextRenderViewFamilyId.load(
            std::memory_order_relaxed);
        while (candidate != 0 &&
               candidate != std::numeric_limits<uint64>::max())
        {
            if (g_nextRenderViewFamilyId.compare_exchange_weak(
                    candidate,
                    candidate + 1,
                    std::memory_order_relaxed,
                    std::memory_order_relaxed))
            {
                return candidate;
            }
        }
        return 0;
    }

    class EngineEcsRenderRuntimeCompositionServices final
        : public IEcsRenderRuntimeCompositionServices,
          public NonMovable
    {
    public:
        EngineEcsRenderRuntimeCompositionServices(
            Resource::ResourceSubsystem& resources,
            RenderSubsystem& render,
            WindowSubsystem& window,
            ShaderProgramProviderFactory shaderProgramProviderFactory,
            std::function<bool()> stopRender)
            : m_resources(resources),
              m_render(render),
              m_window(window),
              m_shaderProgramProviderFactory(
                  std::move(shaderProgramProviderFactory)),
              m_stopRender(std::move(stopRender)),
              m_transport(render)
        {
        }

        bool InjectRenderWorkBudget(std::shared_ptr<RenderWorkBudget> budget) override
        {
            if (!m_resources.SetRenderWorkBudget(budget))
                return false;
            m_workBudget = std::move(budget);
            return true;
        }

        void InjectRenderResourceGateway() override
        {
            m_resources.SetRenderResourceGateway(&m_render);
        }

        bool IsWindowInitialized() const noexcept override
        {
            return m_window.IsInitialized() && m_window.GetWindow() != nullptr;
        }

        HAL::NativeSurfaceDesc CaptureRenderSurface() override
        {
            return m_window.CaptureRenderSurface();
        }

        void ReleaseGraphicsContextFromUpdateThread() override
        {
            m_window.ReleaseGraphicsContextFromCurrentThread();
        }

        void ConfigureRender(const RenderRuntimeConfig& config,
                             const HAL::NativeSurfaceDesc& surface) override
        {
            m_render.Configure(
                config, surface, m_shaderProgramProviderFactory, m_workBudget);
        }

        bool IsRenderReady() const noexcept override
        {
            return m_render.IsReady();
        }

        IEcsRenderFrameTransport& GetFrameTransport() noexcept override
        {
            return m_transport;
        }

        EcsSceneRenderPublicationProgress
        ReadCompletedProgress() const noexcept override
        {
            return m_transport.ReadCompletedProgress();
        }

        EcsRenderCaptureProgress ReadCaptureProgress() const noexcept override
        {
            const auto publication = m_render.AcquireDiagnosticsSnapshot();
            if (!publication)
                return {};
            const auto& capture = publication->lastCapture;
            return {capture.code, capture.requestId, capture.frameSequence};
        }

        RenderResourceHandle ResolveRenderAsset(
            AssetId assetId,
            RenderResourceKind kind) const noexcept override
        {
            return m_resources.ResolveAvailableRenderHandle(assetId, kind);
        }

        RenderResizeResult RequestResize(const HAL::NativeSurfaceDesc& surface) override
        {
            return m_render.RequestResize(surface);
        }

        bool RequestWindowResize(uint32 width, uint32 height) override
        {
            return m_window.RequestResize(width, height);
        }

        void BeginResourceShutdown() override
        {
            m_resources.BeginRenderShutdown();
        }

        RenderShutdownResult StopRender() override
        {
            if (m_renderStopFailed || !m_stopRender || !m_stopRender())
            {
                // SubsystemCollection does not repeat a partially executed callback.
                m_renderStopFailed = true;
                auto result = m_render.GetLastShutdownResult();
                result.code = RenderShutdownCode::ExecutorJoinFailed;
                result.resultClass = RenderResultClass::RuntimeFatal;
                result.lifecycle = RenderLifecycleState::Failed;
                result.terminalCause = RenderTerminalCause::ExecutorFailure;
                result.teardownMode = RenderTeardownMode::None;
                if (result.message.empty())
                {
                    result.message = "Render subsystem deinitialization failed";
                }
                return result;
            }
            return m_render.GetLastShutdownResult();
        }

        void DrainTerminalRenderRequests(bool deviceLost) override
        {
            if (deviceLost)
            {
                m_resources.NotifyRenderDeviceLost();
            }
            m_resources.DrainTerminalRenderRequests();
        }

        bool ConfirmResourceBackendDrained() noexcept override
        {
            return m_resources.ConfirmRenderBackendDrained();
        }

    private:
        Resource::ResourceSubsystem& m_resources;
        RenderSubsystem& m_render;
        WindowSubsystem& m_window;
        ShaderProgramProviderFactory m_shaderProgramProviderFactory;
        std::function<bool()> m_stopRender;
        bool m_renderStopFailed = false;
        EcsRenderSubsystemFrameTransport m_transport;
        std::shared_ptr<RenderWorkBudget> m_workBudget;
    };
} // namespace

EcsRenderRuntimeComposition::EcsRenderRuntimeComposition(
    RenderRuntimeConfig config,
    RenderFrameSettings initialSettings,
    std::unique_ptr<IEcsRenderRuntimeCompositionServices> services)
    : m_config(std::move(config)),
      m_settings(std::move(initialSettings)),
      m_services(std::move(services)),
      m_viewFamilyId(AllocateRenderViewFamilyId())
{
    if (m_services == nullptr || !IsValidRenderFrameSettings(m_settings) ||
        m_viewFamilyId == 0)
    {
        throw std::invalid_argument(
            "EcsRenderRuntimeComposition requires services and valid frame settings");
    }
    m_pipeline = std::make_unique<EcsRenderFramePipeline>(
        m_services->GetFrameTransport());
    if (m_settings.temporal.resetHistory)
    {
        m_settings.temporal.resetHistory = false;
        static_cast<void>(RequestTemporalReset());
    }
    m_stats.temporalEpoch = m_temporalEpoch;
}

EcsRenderRuntimeComposition::~EcsRenderRuntimeComposition()
{
    // Proof ownership is value-owned by the pipeline.  Releasing this Engine
    // owner while a coordinator can still hold an exact proof token would
    // silently discard the only evidence that its Render removal presented.
    RVX_ASSERT_MSG(!HasOutstandingProofs(),
                   "ECS render owner destroyed with outstanding presentation proofs");
    RVX_ASSERT_MSG(!m_shutdownRequested || m_shutdownComplete,
                   "ECS render owner destroyed after an incomplete shutdown, last code={}",
                   static_cast<uint32>(m_stats.lastShutdownResult.code));
    RVX_ASSERT_MSG(!m_renderConfigured || m_shutdownComplete,
                   "Configured ECS render owner destroyed before terminal shutdown");
}

bool EcsRenderRuntimeComposition::PrepareBeforeSubsystemInitialization()
{
    if (m_prepared || m_services == nullptr || m_shutdownRequested)
    {
        return false;
    }
    if (m_config.workBudget &&
        !m_services->InjectRenderWorkBudget(std::make_shared<RenderWorkBudget>(*m_config.workBudget)))
    {
        return false;
    }
    m_services->InjectRenderResourceGateway();
    m_prepared = true;
    m_stats.prepared = true;
    return true;
}

void EcsRenderRuntimeComposition::BeforeRenderSubsystemInitialize()
{
    if (!m_prepared || m_services == nullptr)
    {
        throw std::logic_error(
            "ECS render runtime composition was not prepared before initialization");
    }
    if (m_renderConfigured || m_shutdownRequested)
    {
        return;
    }
    if (!m_services->IsWindowInitialized())
    {
        throw std::runtime_error(
            "WindowSubsystem must be initialized before RenderSubsystem");
    }
    const HAL::NativeSurfaceDesc surface = m_services->CaptureRenderSurface();
    if (!IsNativeSurfaceValidFor(surface, ResolveBackend()))
    {
        throw std::runtime_error(
            "WindowSubsystem returned an invalid initial render surface");
    }
    if (ResolveBackend() == RHIBackendType::OpenGL)
    {
        m_services->ReleaseGraphicsContextFromUpdateThread();
    }
    m_services->ConfigureRender(m_config, surface);
    m_surface = surface;
    m_renderConfigured = true;
    m_stats.renderConfigured = true;
    m_stats.surfaceGeneration = m_surface.generation;
}

std::optional<EcsRenderFramePipelineResult> EcsRenderRuntimeComposition::Tick(
    const SceneECS::FrozenSceneSnapshot* activeSnapshot,
    float32 deltaTime,
    float64 absoluteTime,
    uint64 simulationTick,
    float64 simulationSeconds,
    uint32 deterministicSeed,
    IFramePublicationGate* gate)
{
    if (!m_renderConfigured || m_services == nullptr || m_pipeline == nullptr)
    {
        return std::nullopt;
    }
    if (!PollCompletedProgress())
    {
        return std::nullopt;
    }
    if (m_acceptingPublications && !ObserveWindowSurface())
    {
        return std::nullopt;
    }
    if (!m_acceptingPublications || activeSnapshot == nullptr ||
        !m_services->IsRenderReady())
    {
        if (Log::GetCoreLogger())
        {
            RVX_CORE_DEBUG("ECS source publication blocked: accepting={}, snapshot={}, renderReady={}",
                           m_acceptingPublications, activeSnapshot != nullptr, m_services->IsRenderReady());
        }
        return std::nullopt;
    }

    ObserveSnapshotIdentity(*activeSnapshot);
    EcsFrameExtractionInput input;
    input.sequence = m_nextFrameSequence++;
    input.worldRevision = m_stats.worldRevision;
    input.temporalEpoch = m_temporalEpoch;
    input.viewFamilyId = m_viewFamilyId;
    input.surfaceGeneration = m_surface.generation;
    input.configurationRevision = m_configurationRevision;
    input.formatRevision = m_formatRevision;
    input.simulationTick = simulationTick;
    input.effectFixedDeltaSeconds = deltaTime;
    input.effectSimulationSeconds = simulationSeconds;
    input.deterministicSeed = deterministicSeed;
    input.explicitDiscontinuity = m_temporalResetPending;
    input.outputWidth = m_surface.width;
    input.outputHeight = m_surface.height;
    input.absoluteTime = absoluteTime;
    input.deltaTime = deltaTime;
    input.settings = m_settings;
    input.settings.temporal.resetHistory =
        m_temporalResetPending || m_settings.temporal.resetHistory;
    input.captureRequest = m_pendingCapture;
    input.assetResolver = {.context = m_services.get(), .resolve = &ResolveAsset};

    ++m_stats.publicationAttempts;
    m_stats.lastAttemptedSequence = input.sequence;
    EcsRenderFramePipelineResult result = m_pipeline->Publish(*activeSnapshot, input, gate);
    m_stats.lastPipelineCode = result.code;
    m_stats.completedProgress = m_pipeline->GetCompletedProgress();
    if (result.code == EcsRenderFramePipelineCode::Published)
    {
        ++m_stats.publicationAccepted;
        RecordReliablePublicationEvidence(*activeSnapshot, result);
        RecordAcceptedOneShotValues(result, input.temporalEpoch, input.captureRequest.requestId);
        ObservePresentedOneShotValues();
    }
    else if (result.code ==
             EcsRenderFramePipelineCode::SceneUpdatePublishedWithoutFrame)
    {
        ++m_stats.publicationSceneOnly;
        if (result.publication.has_value() &&
            result.publication->IsValid() &&
            result.publication->disposition ==
                EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame)
        {
            m_stats.lastSceneUpdatePublication = result.publication;
        }
    }
    else
    {
        ++m_stats.publicationRejected;
        if (m_stats.publicationRejected == 1 || m_stats.publicationRejected % 100 == 0)
            if (Log::GetCoreLogger())
            {
                RVX_CORE_WARN("Frame {} was not rendered, {} in total: pipelineCode={}, extractionCode={}",
                              input.sequence, m_stats.publicationRejected, static_cast<uint32>(result.code),
                              static_cast<uint32>(result.extractionCode));
            }
    }
    return result;
}

bool EcsRenderRuntimeComposition::PollCompletedProgress()
{
    if (!m_renderConfigured || m_services == nullptr || m_pipeline == nullptr)
    {
        return false;
    }
    const EcsSceneRenderPublicationProgress completed =
        m_services->ReadCompletedProgress();
    if (!m_pipeline->ObserveCompletedProgress(completed))
    {
        ++m_stats.completedProgressRejected;
        if (m_stats.completedProgressRejected == 1 || m_stats.completedProgressRejected % 100 == 0)
            if (Log::GetCoreLogger())
            {
                RVX_CORE_DEBUG("ECS completed progress rejected: scene={}->{}, presented={}->{}, deviceLost={}",
                               m_stats.completedProgress.appliedRenderSceneRevision, completed.appliedRenderSceneRevision,
                               m_stats.completedProgress.presentedFrameSequence, completed.presentedFrameSequence,
                               completed.deviceLost);
            }
        return false;
    }
    m_stats.completedProgress = completed;
    ObservePresentedOneShotValues();
    return true;
}

uint64 EcsRenderRuntimeComposition::RequestTemporalReset() noexcept
{
    if (m_temporalEpoch != std::numeric_limits<uint64>::max())
    {
        ++m_temporalEpoch;
        ++m_stats.temporalResetCount;
    }
    m_stats.temporalEpoch = m_temporalEpoch;
    m_temporalResetPending = true;
    m_pendingTemporalEpoch = m_temporalEpoch;
    m_pendingTemporalFrameSequence = 0;
    m_stats.pendingTemporalFrameSequence = 0;
    return m_temporalEpoch;
}

bool EcsRenderRuntimeComposition::SetFrameSettings(
    const RenderFrameSettings& settings) noexcept
{
    if (!IsValidRenderFrameSettings(settings) || m_shutdownRequested ||
        m_configurationRevision == std::numeric_limits<uint64>::max())
    {
        return false;
    }
    m_settings = settings;
    ++m_configurationRevision;
    const bool requestTemporalReset = m_settings.temporal.resetHistory;
    m_settings.temporal.resetHistory = false;
    if (requestTemporalReset)
    {
        static_cast<void>(RequestTemporalReset());
    }
    return true;
}

bool EcsRenderRuntimeComposition::QueueCapture(
    const RenderFrameCaptureRequest& request) noexcept
{
    if (m_shutdownRequested || !IsCaptureRequestValid(request) ||
        request.requestId <= m_pendingCapture.requestId ||
        request.requestId <= m_stats.lastAcknowledgedCaptureRequestId)
    {
        return false;
    }
    // A synchronous host can observe Present after its last update tick and
    // immediately request the next image. Retire only a confirmed carrying
    // frame. Do not publish an extra simulation tick or replace a pending read.
    if (m_pendingCapture.requestId != 0 &&
        (!PollCompletedProgress() || m_pendingCapture.requestId != 0))
    {
        return false;
    }
    m_pendingCapture = request;
    return true;
}

bool EcsRenderRuntimeComposition::RequestSurfaceResize(uint32 width, uint32 height)
{
    if (!m_renderConfigured || m_shutdownRequested || m_services == nullptr ||
        width == 0 || height == 0)
    {
        return false;
    }
    ++m_stats.resizeRequests;
    return m_services->RequestWindowResize(width, height);
}

void EcsRenderRuntimeComposition::BeginShutdown() noexcept
{
    m_shutdownRequested = true;
    m_acceptingPublications = false;
    m_stats.acceptingPublications = false;
}

bool EcsRenderRuntimeComposition::CanStop() const noexcept
{
    return m_shutdownRequested && !HasOutstandingProofs();
}

bool EcsRenderRuntimeComposition::HasOutstandingProofs() const noexcept
{
    return m_pipeline != nullptr && m_pipeline->HasOutstandingProofs();
}

bool EcsRenderRuntimeComposition::IsPresentationSurfaceUnavailable() const
{
    return m_renderConfigured && m_services != nullptr &&
           (!m_services->IsWindowInitialized() ||
            !IsNativeSurfaceValidFor(m_services->CaptureRenderSurface(),
                                     ResolveBackend()));
}

bool EcsRenderRuntimeComposition::TryDrainUnavailablePresentation()
{
    if (m_shutdownComplete)
        return true;
    if (!m_services || !m_pipeline)
        return false;
    BeginShutdown();
    if (!m_resourceShutdownBegun)
    {
        m_services->BeginResourceShutdown();
        m_resourceShutdownBegun = true;
    }
    ++m_stats.shutdownStopAttempts;
    m_stats.lastShutdownResult = m_services->StopRender();
    m_services->DrainTerminalRenderRequests();
    ++m_stats.terminalDrainAttempts;
    const auto& result = m_stats.lastShutdownResult;
    if (result.code != RenderShutdownCode::Completed ||
        result.terminalCause != RenderTerminalCause::NormalStop ||
        result.teardownMode != RenderTeardownMode::NormalDrain ||
        !m_services->ConfirmResourceBackendDrained())
    {
        ++m_stats.shutdownStopFailures;
        return false;
    }
    m_pipeline->ConfirmBackendDrained();
    m_stats.shutdownBlockedByOutstandingProofs = false;
    m_shutdownComplete = true;
    m_stats.shutdownComplete = true;
    return true;
}

bool EcsRenderRuntimeComposition::IsRenderDeviceLost() const noexcept
{
    return m_renderConfigured && m_services != nullptr &&
           m_services->ReadCompletedProgress().deviceLost;
}

bool EcsRenderRuntimeComposition::TryDrainDeviceLostRender()
{
    if (m_shutdownComplete)
    {
        return m_pipeline != nullptr &&
               m_pipeline->GetAssetRetirementProofGateway().HasConfirmedDeviceLostTeardown();
    }
    if (m_pipeline == nullptr || !IsRenderDeviceLost())
    {
        return false;
    }

    BeginShutdown();
    if (!m_resourceShutdownBegun)
    {
        m_services->BeginResourceShutdown();
        m_resourceShutdownBegun = true;
    }
    ++m_stats.shutdownStopAttempts;
    m_stats.lastShutdownResult = m_services->StopRender();
    if (!EcsRenderSubsystemFrameTransport::IsDeviceLostTeardown(m_stats.lastShutdownResult) ||
        m_services->IsRenderReady() || !PollCompletedProgress() ||
        !m_stats.completedProgress.deviceLost)
    {
        ++m_stats.shutdownStopFailures;
        return false;
    }

    m_services->DrainTerminalRenderRequests(true);
    ++m_stats.terminalDrainAttempts;
    if (!m_services->ConfirmResourceBackendDrained())
    {
        ++m_stats.shutdownStopFailures;
        return false;
    }

    m_pipeline->ConfirmBackendDrained(true);
    if (!m_pipeline->GetAssetRetirementProofGateway().HasConfirmedDeviceLostTeardown())
    {
        ++m_stats.shutdownStopFailures;
        return false;
    }
    m_stats.shutdownBlockedByOutstandingProofs = false;
    m_shutdownComplete = true;
    m_stats.shutdownComplete = true;
    return true;
}

bool EcsRenderRuntimeComposition::TryShutdown()
{
    BeginShutdown();
    if (m_shutdownComplete)
    {
        return m_pipeline == nullptr ||
               !m_pipeline->GetAssetRetirementProofGateway().HasConfirmedDeviceLostTeardown() ||
               !HasOutstandingProofs();
    }
    static_cast<void>(PollCompletedProgress());
    if (!CanStop())
    {
        m_stats.shutdownBlockedByOutstandingProofs = true;
        return false;
    }
    if (m_services == nullptr)
    {
        return false;
    }
    if (!m_resourceShutdownBegun)
    {
        m_services->BeginResourceShutdown();
        m_resourceShutdownBegun = true;
    }
    ++m_stats.shutdownStopAttempts;
    m_stats.lastShutdownResult = m_services->StopRender();
    // Resource owns retained request payloads.  It must see the exact Render
    // terminal/failure result for every stop attempt before this owner either
    // retries or records a successful terminal stop.
    m_services->DrainTerminalRenderRequests();
    ++m_stats.terminalDrainAttempts;
    // InitializeAll can unwind a later failing subsystem after this owner has
    // configured Render but before a dedicated render runtime becomes ready.
    // In that narrow rollback state, None is an exact "never started" result,
    // not an incomplete terminal proof. Treat it as stopped only while the
    // service confirms Render is no longer ready.
    if (m_stats.lastShutdownResult.code == RenderShutdownCode::None &&
        !m_services->IsRenderReady())
    {
        m_stats.lastShutdownResult.code = RenderShutdownCode::AlreadyStopped;
    }
    if (!IsTerminalShutdown(m_stats.lastShutdownResult.code))
    {
        ++m_stats.shutdownStopFailures;
        return false;
    }
    m_stats.shutdownBlockedByOutstandingProofs = false;
    m_shutdownComplete = true;
    m_stats.shutdownComplete = true;
    return true;
}

bool EcsRenderRuntimeComposition::IsCaptureRequestValid(
    const RenderFrameCaptureRequest& request) noexcept
{
    return request.kind != RenderFrameCaptureKind::None &&
           IsValidRenderFrameCaptureRequest(request);
}

bool EcsRenderRuntimeComposition::IsTerminalCapture(
    RenderFrameCaptureResultCode code) noexcept
{
    return code >= RenderFrameCaptureResultCode::Completed &&
           code <= RenderFrameCaptureResultCode::NotPresented;
}

bool EcsRenderRuntimeComposition::IsTerminalShutdown(
    RenderShutdownCode code) noexcept
{
    return code == RenderShutdownCode::Completed ||
           code == RenderShutdownCode::AlreadyStopped ||
           code == RenderShutdownCode::DeviceLost;
}

RenderResourceHandle EcsRenderRuntimeComposition::ResolveAsset(
    void* context,
    AssetId assetId,
    RenderResourceKind kind) noexcept
{
    const auto* services =
        static_cast<const IEcsRenderRuntimeCompositionServices*>(context);
    return services != nullptr ? services->ResolveRenderAsset(assetId, kind) :
                               RenderResourceHandle{};
}

RHIBackendType EcsRenderRuntimeComposition::ResolveBackend() const noexcept
{
    return m_config.backendType == RHIBackendType::Auto ? SelectBestBackend() :
                                                          m_config.backendType;
}

std::optional<EcsRenderRuntimeComposition::CameraFingerprint>
EcsRenderRuntimeComposition::GetActiveCamera(
    const SceneECS::FrozenSceneSnapshot& snapshot) const noexcept
{
    if (!snapshot.sceneRuntimeId.IsValid() || !snapshot.selectedCamera.has_value() ||
        snapshot.selectedCamera->type != SceneECS::FrozenSceneObjectType::Camera ||
        snapshot.selectedCamera->sceneRuntimeId != snapshot.sceneRuntimeId ||
        !snapshot.selectedCamera->entity.IsValid())
    {
        return std::nullopt;
    }
    const auto selected = std::find_if(
        snapshot.cameras.begin(), snapshot.cameras.end(),
        [&snapshot](const SceneECS::FrozenSceneCamera& camera)
        {
            return camera.id == *snapshot.selectedCamera;
        });
    if (selected == snapshot.cameras.end())
    {
        return std::nullopt;
    }
    return CameraFingerprint{
        .sceneRuntimeId = snapshot.sceneRuntimeId,
        .entity = selected->id.entity,
        .cutRevision = selected->source.cutRevision,
    };
}

void EcsRenderRuntimeComposition::ObserveSnapshotIdentity(
    const SceneECS::FrozenSceneSnapshot& snapshot) noexcept
{
    const std::optional<CameraFingerprint> nextCamera = GetActiveCamera(snapshot);
    const bool worldChanged = snapshot.sceneRuntimeId.IsValid() &&
                              snapshot.sceneRuntimeId != m_activeSceneRuntimeId;
    if (worldChanged)
    {
        m_activeSceneRuntimeId = snapshot.sceneRuntimeId;
        if (m_stats.worldRevision != std::numeric_limits<uint64>::max())
        {
            ++m_stats.worldRevision;
        }
        m_activeCamera = nextCamera;
        static_cast<void>(RequestTemporalReset());
        return;
    }
    if (nextCamera != m_activeCamera)
    {
        m_activeCamera = nextCamera;
        static_cast<void>(RequestTemporalReset());
    }
}

bool EcsRenderRuntimeComposition::ObserveWindowSurface()
{
    if (m_services == nullptr || !m_services->IsWindowInitialized())
    {
        return false;
    }
    const HAL::NativeSurfaceDesc observed = m_services->CaptureRenderSurface();
    if (!IsNativeSurfaceValidFor(observed, ResolveBackend()) ||
        observed.generation < m_surface.generation)
    {
        if (Log::GetCoreLogger())
        {
            RVX_CORE_DEBUG("ECS source surface rejected: observed={}x{} generation={}, accepted={}x{} generation={}",
                           observed.width, observed.height, observed.generation,
                           m_surface.width, m_surface.height, m_surface.generation);
        }
        return false;
    }
    if (observed.generation == m_surface.generation)
    {
        const bool matches = HAL::HasSameNativeSurfaceProperties(observed, m_surface);
        if (!matches)
            if (Log::GetCoreLogger())
            {
                RVX_CORE_DEBUG("ECS surface changed without a generation: observed={}x{}, accepted={}x{}, generation={}",
                               observed.width, observed.height, m_surface.width, m_surface.height, observed.generation);
            }
        return matches;
    }
    const RenderResizeResult receipt = m_services->RequestResize(observed);
    m_stats.lastResizeResult = receipt;
    if ((receipt.code != RenderResizeCode::Accepted &&
         receipt.code != RenderResizeCode::CoalescedOlder) ||
        receipt.generation != observed.generation)
    {
        if (Log::GetCoreLogger())
        {
            RVX_CORE_DEBUG("ECS resize rejected: code={}, receiptGeneration={}, observedGeneration={}",
                           static_cast<uint32>(receipt.code), receipt.generation, observed.generation);
        }
        return false;
    }
    m_surface = observed;
    m_stats.surfaceGeneration = observed.generation;
    static_cast<void>(RequestTemporalReset());
    return true;
}

void EcsRenderRuntimeComposition::RecordAcceptedOneShotValues(
    const EcsRenderFramePipelineResult& result,
    uint64 inputTemporalEpoch,
    uint64 inputCaptureId)
{
    if (!result.publication.has_value() ||
        result.publication->disposition != EcsFramePublicationDisposition::Accepted)
    {
        return;
    }
    const uint64 sequence = result.publication->carryingFrameSequence;
    if (m_temporalResetPending && inputTemporalEpoch == m_temporalEpoch &&
        m_pendingTemporalFrameSequence == 0)
    {
        // Every later packet carries this epoch until one such frame presents.
        m_pendingTemporalEpoch = inputTemporalEpoch;
        m_pendingTemporalFrameSequence = sequence;
        m_stats.pendingTemporalFrameSequence = sequence;
    }
    // A request arriving after extraction belongs to a later packet.
    if (inputCaptureId != 0 && m_pendingCapture.requestId == inputCaptureId)
    {
        if (!m_pendingCaptureFrames.empty() &&
            m_pendingCaptureFrames.back().last == sequence - 1)
        {
            m_pendingCaptureFrames.back().last = sequence;
        }
        else
        {
            m_pendingCaptureFrames.push_back({sequence, sequence});
        }
        m_stats.pendingCaptureFrameSequence = sequence;
    }
}

void EcsRenderRuntimeComposition::RecordReliablePublicationEvidence(
    const SceneECS::FrozenSceneSnapshot& snapshot,
    const EcsRenderFramePipelineResult& result) noexcept
{
    if (!result.publication.has_value() ||
        !result.publication->IsValid() ||
        result.publication->disposition != EcsFramePublicationDisposition::Accepted ||
        !result.completedExtractionDiagnostics.has_value() ||
        result.bridge.code != EcsFrozenSceneBridgeCode::Complete ||
        !result.completedExtractionDiagnostics->complete ||
        result.publication->sourceSceneRuntimeId != snapshot.sceneRuntimeId ||
        result.publication->frozenSourceSnapshotRevision != snapshot.revision)
    {
        return;
    }
    const std::optional<CameraFingerprint> selectedCamera =
        GetActiveCamera(snapshot);
    if (!selectedCamera.has_value())
    {
        return;
    }
    EcsRenderAcceptedFrameEvidence evidence;
    evidence.sceneRuntimeId = result.publication->sourceSceneRuntimeId;
    evidence.frozenSnapshotRevision =
        result.publication->frozenSourceSnapshotRevision;
    evidence.targetRenderSceneRevision =
        result.publication->targetRenderSceneRevision;
    evidence.carryingFrameSequence =
        result.publication->carryingFrameSequence;
    evidence.selectedCamera = selectedCamera->entity;
    evidence.selectedCameraCutRevision = selectedCamera->cutRevision;
    evidence.bridge = result.bridge;
    evidence.extraction = *result.completedExtractionDiagnostics;
    if (!evidence.IsValid())
    {
        return;
    }
    m_stats.lastAcceptedFrame = std::move(evidence);
}

void EcsRenderRuntimeComposition::ObservePresentedOneShotValues() noexcept
{
    if (m_pipeline == nullptr || m_services == nullptr)
    {
        return;
    }
    const EcsSceneRenderPublicationProgress progress =
        m_pipeline->GetCompletedProgress();
    if (m_temporalResetPending && m_pendingTemporalFrameSequence != 0 &&
        m_pendingTemporalEpoch == m_temporalEpoch &&
        progress.presentedFrameSequence >= m_pendingTemporalFrameSequence)
    {
        m_temporalResetPending = false;
        m_pendingTemporalFrameSequence = 0;
        m_pendingTemporalEpoch = 0;
        m_stats.pendingTemporalFrameSequence = 0;
    }
    if (m_pendingCaptureFrames.empty())
    {
        return;
    }
    const EcsRenderCaptureProgress capture = m_services->ReadCaptureProgress();
    if (!IsTerminalCapture(capture.code) ||
        capture.requestId != m_pendingCapture.requestId ||
        (capture.code != RenderFrameCaptureResultCode::NotPresented &&
         progress.presentedFrameSequence < capture.frameSequence))
    {
        return;
    }
    // One request can be carried by several frames before a result arrives.
    // Rejected and scene-only publications can leave gaps in that sequence.
    const auto carryingRange = std::lower_bound(
        m_pendingCaptureFrames.begin(), m_pendingCaptureFrames.end(),
        capture.frameSequence, [](const CaptureFrameRange& range, uint64 sequence)
        {
            return range.last < sequence;
        });
    if (carryingRange == m_pendingCaptureFrames.end() ||
        capture.frameSequence < carryingRange->first)
    {
        return;
    }
    m_stats.lastAcknowledgedCaptureRequestId = m_pendingCapture.requestId;
    m_pendingCapture = {};
    m_pendingCaptureFrames.clear();
    m_stats.pendingCaptureFrameSequence = 0;
}

std::unique_ptr<IEcsRenderRuntimeCompositionServices>
CreateEngineEcsRenderRuntimeCompositionServices(
    Resource::ResourceSubsystem& resources,
    RenderSubsystem& render,
    WindowSubsystem& window,
    ShaderProgramProviderFactory shaderProgramProviderFactory,
    std::function<bool()> stopRender)
{
    return std::make_unique<EngineEcsRenderRuntimeCompositionServices>(
        resources,
        render,
        window,
        std::move(shaderProgramProviderFactory),
        std::move(stopRender));
}
} // namespace RVX
