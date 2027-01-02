#include "Resource/ResourceSubsystem.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "RenderContracts/RenderWorkBudget.h"
#include "Resource/RenderUploadRequestBuilder.h"
#include "Resource/Types/MaterialResource.h"
#include "Resource/Types/MeshResource.h"
#include "Resource/Types/ModelResource.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <unordered_set>
#include <utility>
#include <variant>

namespace RVX::Resource
{
namespace
{
    // The alias points at the unchanged immutable request. Destroy that
    // request before refunding its bytes on the last strong reference.
    struct QueuedUploadOwner
    {
        RenderWorkLease lease;
        ResourceUploadRequestRef request;
    };

    static_assert(
        std::is_nothrow_move_constructible_v<
            ResourceSceneClosureReleaseReceipt>);
    static_assert(
        std::is_nothrow_move_assignable_v<
            ResourceSceneClosureReleaseReceipt>);
    bool IsTerminalStatus(const RenderResourceStatus& status)
    {
        if (status.code == RenderResourceStatusCode::StaleGeneration ||
            status.code == RenderResourceStatusCode::InvalidHandle)
        {
            return true;
        }
        return (status.state == RenderResourcePublicState::GPUReady &&
                status.replacementState ==
                    RenderResourceReplacementState::None) ||
               status.state == RenderResourcePublicState::Failed ||
               status.state == RenderResourcePublicState::Released;
    }

    bool HigherPriority(RenderUploadPriority left,
                        RenderUploadPriority right)
    {
        return static_cast<uint8>(left) > static_cast<uint8>(right);
    }

    bool HasOutstandingShutdownWork(
        const ResourceDiagnosticsSnapshot& snapshot)
    {
        return snapshot.activeOperations != 0 ||
               snapshot.activeSubscribers != 0 ||
               snapshot.pendingAsyncJobs != 0 ||
               snapshot.pendingAsyncCompletions != 0 ||
               snapshot.cacheEntryCount != 0 ||
               snapshot.decodeQueuedCount != 0 ||
               snapshot.decodeActiveCount != 0 ||
               snapshot.decodeReservedBytes != 0 ||
               snapshot.pendingPublicationCount != 0 ||
               snapshot.pendingUploadCount != 0 ||
               snapshot.pendingReplacementCount != 0 ||
               snapshot.pendingRollbackCount != 0 ||
               snapshot.pendingRetirementCount != 0 ||
               snapshot.activeLeaseCount != 0 ||
               snapshot.protectedResourceCount != 0 ||
               snapshot.queuedLeaseUnloadCount != 0;
    }
} // namespace

    bool ResourceSubsystem::Configure(const ResourceManagerConfig& config)
    {
        if (m_initialized)
        {
            RVX_VERIFY(false,
                       "ResourceSubsystem configuration is immutable after initialization");
            return false;
        }
        m_config = config;
        return true;
    }

    bool ResourceSubsystem::SetRuntimeDependencies(
        ResourceManagerDependencies dependencies)
    {
        if (m_initialized || m_dependencies.has_value())
        {
            RVX_VERIFY(
                false,
                "ResourceSubsystem runtime dependencies are single-assignment before initialization");
            return false;
        }
        m_dependencies.emplace(std::move(dependencies));
        return true;
    }

    bool ResourceSubsystem::Configure(
        const ResourceManagerConfig& config,
        ResourceManagerDependencies dependencies)
    {
        if (m_initialized || m_dependencies.has_value())
        {
            RVX_VERIFY(
                false,
                "ResourceSubsystem runtime composition is single-assignment before initialization");
            return false;
        }
        m_config = config;
        m_dependencies.emplace(std::move(dependencies));
        return true;
    }

    void ResourceSubsystem::Initialize()
    {
        if (m_initialized)
            return;

        m_updateThreadId = std::this_thread::get_id();
        m_renderShuttingDown = false;
        m_renderBackendDrained = false;
        m_lastShutdownDiagnostics = {};
        ResourceManager& manager = m_manager;
        if (!m_dependencies.has_value())
        {
            throw std::logic_error(
                "ResourceSubsystem requires explicit runtime dependencies");
        }
        ResourceManagerDependencies dependencies = std::move(*m_dependencies);
        m_dependencies.reset();
        manager.Initialize(m_config, std::move(dependencies));
        manager.SetLifecycleEventCallback(
            [this](const ResourceLifecycleEvent& event)
            {
                HandleLifecycleEvent(event);
            });
        manager.SetClosureRetirementCallback(
            [this](const ResourceClosureRetirementOutcome& outcome)
            {
                return AdmitClosureRetirement(outcome);
            });
        m_initialized = true;
        {
            std::lock_guard lock(m_publicationViewMutex);
            m_publicationViewOwner = m_updateThreadId;
            m_publicationViewAvailable = true;
        }
    }

    void ResourceSubsystem::Initialize(const ResourceManagerConfig& config)
    {
        if (!Configure(config))
            return;
        Initialize();
    }

    void ResourceSubsystem::Initialize(
        const ResourceManagerConfig& config,
        ResourceManagerDependencies dependencies)
    {
        if (!Configure(config, std::move(dependencies)))
            return;
        Initialize();
    }

    void ResourceSubsystem::Deinitialize()
    {
        if (!m_initialized)
            return;
        RVX_ASSERT_MSG(
            IsOnUpdateThread(),
            "ResourceSubsystem::Deinitialize must run on the registered "
            "update thread; returning would leave ResourceManager with a "
            "callback to a subsystem the collection may destroy");
        {
            std::lock_guard lock(m_publicationViewMutex);
            m_publicationViewAvailable = false;
            m_publicationViewOwner = {};
        }

        BeginRenderShutdown();
        DrainTerminalRenderRequests();
        DrainTerminalSceneClosureReleasesForShutdown();
        ResourceShutdownDiagnostics shutdown;
        shutdown.available = true;
        shutdown.beforeManagerShutdown = GetDiagnosticsSnapshot();

        // Engine shutdown stops Render before reverse-deinitializing Resource.
        // A normal Render stop and a device-lost teardown both publish a
        // terminal status for every accepted request, which
        // DrainTerminalRenderRequests consumes above. IRenderResourceGateway
        // deliberately has no API that can prove a non-terminal request is no
        // longer in GPU use. Continuing in that state would detach the manager
        // callback and let the subsystem collection destroy this object while
        // ResourceManager still owns a callback to it. Fail closed instead of
        // creating a zombie ResourceSubsystem or releasing a
        // completion-owned lease.
        RVX_ASSERT_MSG(
            m_retainedRequests.empty() &&
                m_pendingModelTextureRetirements.empty() &&
                m_retainedModelTextureLeases.empty() &&
                m_sceneClosureReleases.empty() &&
                m_activeClosureRetirements.empty() &&
                m_retirementLedger.GetOutstandingGpuRetirementCount() == 0,
            "ResourceSubsystem cannot deinitialize before Render publishes "
            "terminal retirement for every accepted resource request");

        ResourceManager& manager = m_manager;
        // ResourceManager may deliver final cancellation/unload events while
        // it drains jobs and cache entries. Detach first so those callbacks
        // cannot observe partially cleared ResourceSubsystem state.
        manager.SetLifecycleEventCallback({});
        manager.SetClosureRetirementCallback({});
        shutdown.lifecycleCallbackDetached = true;
        manager.Shutdown();

        m_pendingResources.clear();
        m_pendingUploads.clear();
        m_localTerminalRequests.clear();
        m_retainedRequests.clear();
        m_gatewayGenerations.clear();
        m_pendingModelTextureRetirements.clear();
        m_retainedModelTextureLeases.clear();
        m_sceneClosureReleases.clear();
        m_activeClosureRetirements.clear();
        m_retirementLedger = {};
        m_trackedResources.clear();
        m_streamingModels.clear();
        m_gateway = nullptr;
        m_initialized = false;
        m_updateThreadId = {};
        shutdown.afterManagerShutdown = GetDiagnosticsSnapshot();
        shutdown.managerStopped = !manager.IsInitialized();
        shutdown.clean = shutdown.lifecycleCallbackDetached &&
                         shutdown.managerStopped &&
                         !HasOutstandingShutdownWork(
                             shutdown.afterManagerShutdown);
        m_lastShutdownDiagnostics = std::move(shutdown);
        m_renderWorkBudget.reset();
        m_renderPublicationStarted = false;
        {
            std::lock_guard lock(m_publicationViewMutex);
            m_publicationViewOwner = std::this_thread::get_id();
        }
    }

    void ResourceSubsystem::Tick(float deltaTime)
    {
        (void)deltaTime;
        if (!m_initialized || !RequireUpdateThread("Tick"))
            return;

        ResourceManager& manager = m_manager;
        manager.ProcessCompletedLoads();
        if (m_config.enableHotReload)
        {
            manager.CheckForChanges();
            manager.ProcessCompletedLoads();
        }

        DrainTerminalRenderRequests();
        PollClosureRetirements();
        if (!m_renderShuttingDown)
        {
            PumpVirtualGeometry();
            const auto dependencyFailures = m_renderStats.uploadDependencyFailures;
            ProcessPendingResources();
            ProcessPendingUploads();
            if (m_renderStats.uploadDependencyFailures != dependencyFailures)
            {
                std::erase_if(m_pendingResources, [](const PendingResource& pending)
                {
                    return !pending.resource;
                });
            }
            ProcessModelTextureStreaming();
        }
    }

    bool ResourceSubsystem::SetRenderWorkBudget(std::shared_ptr<RenderWorkBudget> budget)
    {
        std::lock_guard lock(m_publicationViewMutex);
        if (m_publicationViewOwner != std::this_thread::get_id() ||
            (m_initialized && m_renderShuttingDown) ||
            ((m_renderPublicationStarted || m_virtualGeometry) && budget != m_renderWorkBudget))
        {
            return false;
        }
        if (!m_manager.SetRenderWorkBudget(budget))
            return false;
        m_renderWorkBudget = std::move(budget);
        return true;
    }

    bool ResourceSubsystem::ConfigureVirtualGeometry(
        const VirtualGeometryStreamDesc& desc, std::string& error)
    {
        if (!m_initialized || !RequireUpdateThread("ConfigureVirtualGeometry") ||
            m_renderShuttingDown || m_renderPublicationStarted || !m_renderWorkBudget || m_virtualGeometry)
        {
            error = "Virtual geometry requires one budgeted configuration before render publication";
            return false;
        }
        constexpr uint32 RVX_MAX_VIRTUAL_GEOMETRY_ENQUEUE_RETRIES = 120;
        if (desc.maxEnqueueRetries > RVX_MAX_VIRTUAL_GEOMETRY_ENQUEUE_RETRIES)
        {
            error = "Virtual geometry enqueue retry limit exceeds 120 attempts";
            return false;
        }
        auto selection = std::make_unique<VirtualGeometrySelection>();
        selection->source = desc.source;
        selection->epoch = m_renderWorkBudget->GetSnapshot().epoch;
        selection->maxEnqueueRetries = desc.maxEnqueueRetries;
        const bool opened = selection->stream.Open(m_renderWorkBudget, desc, error);
        selection->state = selection->stream.GetState();
        selection->diagnostic = error;
        m_virtualGeometry = std::move(selection);
        return opened;
    }

    VirtualGeometryMeshState ResourceSubsystem::GetVirtualGeometryState() const
    {
        if (!IsOnUpdateThread() || !m_virtualGeometry)
            return VirtualGeometryMeshState::Closed;
        return m_virtualGeometry->epoch == m_renderWorkBudget->GetSnapshot().epoch
            ? m_virtualGeometry->state : VirtualGeometryMeshState::Fallback;
    }

    std::string ResourceSubsystem::GetVirtualGeometryDiagnostic() const
    {
        if (!IsOnUpdateThread() || !m_virtualGeometry)
            return {};
        if (m_virtualGeometry->epoch != m_renderWorkBudget->GetSnapshot().epoch)
            return "Virtual geometry budget epoch expired";
        return m_virtualGeometry->diagnostic;
    }

    std::optional<VirtualGeometryPageActivity> ResourceSubsystem::GetVirtualGeometryPageActivity() const
    {
        // Match the publication query admission barrier. Reject foreign threads
        // before touching update-owned fields during setup or teardown.
        {
            std::lock_guard lock(m_publicationViewMutex);
            if (!m_publicationViewAvailable || m_publicationViewOwner != std::this_thread::get_id())
                return std::nullopt;
        }
        if (m_renderShuttingDown || !m_renderWorkBudget || !m_gateway || !m_virtualGeometry ||
            m_virtualGeometry->state != VirtualGeometryMeshState::Ready || !m_virtualGeometry->copied ||
            !m_virtualGeometry->activity)
            return std::nullopt;
        const auto& selection = *m_virtualGeometry;
        const auto& activity = *selection.activity;
        const auto tracked = m_trackedResources.find(activity.assetId);
        if (!selection.activityHandle.IsValid() || tracked == m_trackedResources.end() ||
            tracked->second.kind != RenderResourceKind::Mesh || tracked->second.retirement.IsValid() ||
            tracked->second.handle != selection.activityHandle ||
            activity.epoch != m_renderWorkBudget->GetSnapshot().epoch)
            return std::nullopt;

        const auto status = m_gateway->QueryResourceStatus(selection.activityHandle);
        if (status.code != RenderResourceStatusCode::Current ||
            status.failure != RenderResourceFailureCode::None ||
            status.replacementState != RenderResourceReplacementState::None ||
            status.pendingSourceRevision != 0 ||
            (selection.committedRevision && (status.state != RenderResourcePublicState::GPUReady ||
             selection.committedRevision != status.committedContentRevision)))
            return std::nullopt;
        if (status.state == RenderResourcePublicState::Reserved)
        {
            // An earlier unrelated upload can hold off this gateway attempt.
            // Report a local copy only while its exact immutable request exists.
            const auto queued = std::find_if(m_pendingUploads.begin(), m_pendingUploads.end(),
                [&](const PendingUpload& item)
                {
                    const auto* source = dynamic_cast<const MeshResource*>(item.virtualSource.Get());
                    return item.handle == selection.activityHandle && item.assetId == activity.assetId &&
                           source && source->GetCookedSourceIdentity() == selection.source && item.request &&
                           item.request->GetSourceRevision() == activity.sourceRevision &&
                           item.request->GetSchemaVersion() == RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION_V6;
                });
            if (queued == m_pendingUploads.end())
                return std::nullopt;
        }
        else if (status.state != RenderResourcePublicState::UploadQueued &&
                 status.state != RenderResourcePublicState::Uploading &&
                 status.state != RenderResourcePublicState::GPUReady)
            return std::nullopt;
        // The gateway publishes pendingSourceRevision only for replacements.
        // Initial Create receives a registry content revision at GPUReady. Use
        // the same status snapshot as the state check, not a second lookup.
        auto result = activity;
        result.handle = selection.activityHandle;
        if (status.state == RenderResourcePublicState::GPUReady)
        {
            if (status.committedContentRevision == 0)
                return std::nullopt;
            result.committedContentRevision = status.committedContentRevision;
        }
        return result;
    }

    void ResourceSubsystem::FallBackVirtualGeometry(const char* reason)
    {
        auto& selection = *m_virtualGeometry;
        // Cancel the inner stream before exposing fallback. Otherwise a later
        // drain could submit more pages for a mesh we have already abandoned.
        selection.stream.Cancel();
        selection.activity.reset();
        selection.state = VirtualGeometryMeshState::Fallback;
        selection.diagnostic = reason;
        if (!selection.stream.GetPageStats().inFlight)
            selection.stream.Stop();
    }

    bool ResourceSubsystem::IsVirtualGeometryCandidate(const PendingResource& pending) const
    {
        return m_virtualGeometry && !m_virtualGeometry->copied &&
               m_virtualGeometry->sourceRevision && m_virtualGeometry->assetId == pending.assetId &&
               m_virtualGeometry->sourceRevision == pending.sourceRevision &&
               m_virtualGeometry->epoch == pending.budgetEpoch &&
               pending.operation == RenderResourceContentOperation::Create &&
               pending.deferredSource == DeferredCreateSource::None &&
               pending.kind == RenderResourceKind::Mesh;
    }

    void ResourceSubsystem::PumpVirtualGeometry()
    {
        using State = VirtualGeometryMeshState;
        if (!m_virtualGeometry)
            return;
        auto& selection = *m_virtualGeometry;
        if (selection.state == State::Fallback)
        {
            if (selection.stream.GetState() == State::Fallback)
            {
                // FallBackVirtualGeometry has already closed page admission.
                static_cast<void>(selection.stream.Pump());
                if (!selection.stream.GetPageStats().inFlight)
                    selection.stream.Stop();
            }
            return;
        }
        if (selection.epoch != m_renderWorkBudget->GetSnapshot().epoch)
        {
            FallBackVirtualGeometry("Virtual geometry budget epoch expired");
            return;
        }
        // Open authenticates only the directory. Do not charge assembly
        // against unrelated loads before the selected mesh is published.
        if (!selection.sourceRevision || selection.copied)
            return;
        const auto pending = std::find_if(m_pendingResources.begin(), m_pendingResources.end(),
            [this](const PendingResource& item) { return IsVirtualGeometryCandidate(item); });
        const auto* mesh = pending == m_pendingResources.end()
            ? nullptr : dynamic_cast<const MeshResource*>(pending->resource.Get());
        if (!mesh || mesh->GetCookedSourceIdentity() != selection.source)
        {
            FallBackVirtualGeometry("Selected mesh was cancelled or superseded");
            return;
        }
        // The normal sorted build traversal grants the fresh reservation before
        // this selection can start page jobs or consume its wait limit.
        if (!selection.reservedHandle.IsValid())
            return;
        const auto tracked = m_trackedResources.find(selection.assetId);
        if (!m_gateway || selection.reservationGateway != m_gateway ||
            tracked == m_trackedResources.end() ||
            tracked->second.handle != selection.reservedHandle ||
            tracked->second.retirement.IsValid() || tracked->second.publicationSource != mesh)
        {
            FallBackVirtualGeometry("Selected mesh lost its reservation before page assembly");
            return;
        }
        const auto status = m_gateway->QueryResourceStatus(selection.reservedHandle);
        if (status.code != RenderResourceStatusCode::Current ||
            status.state != RenderResourcePublicState::Reserved ||
            status.failure != RenderResourceFailureCode::None)
        {
            FallBackVirtualGeometry("Selected mesh reservation is no longer unused");
            return;
        }
        constexpr uint32 RVX_MAX_WAIT_TICKS = 120;
        if (++selection.waitTicks > RVX_MAX_WAIT_TICKS)
        {
            FallBackVirtualGeometry("Virtual geometry creation exceeded the update wait limit");
            return;
        }
        selection.state = selection.stream.Pump();
        if (selection.state == State::Fallback)
        {
            const auto reason = selection.stream.GetLastStatus();
            FallBackVirtualGeometry("Virtual geometry page assembly failed");
            selection.diagnostic += " (page status " + std::to_string(static_cast<uint32>(reason)) + ")";
        }
    }

    void ResourceSubsystem::SetRenderResourceGateway(
        IRenderResourceGateway* gateway)
    {
        static_cast<void>(TrySetRenderResourceGateway(gateway));
    }

    bool ResourceSubsystem::TrySetRenderResourceGateway(
        IRenderResourceGateway* gateway)
    {
        if (m_initialized && !RequireUpdateThread("SetRenderResourceGateway"))
            return false;
        if (m_renderShuttingDown && gateway != nullptr)
        {
            ++m_renderStats.gatewayRejections;
            RVX_VERIFY(false,
                       "ResourceSubsystem rejected a gateway mutation after render shutdown began");
            return false;
        }
        if (m_gateway == gateway)
            return true;
        if (m_gateway)
        {
            // The asset lookup can disappear when release is submitted, well
            // before the issuing gateway has actually retired that generation.
            const bool busy = !m_pendingUploads.empty() || !m_retainedRequests.empty() ||
                !m_pendingModelTextureRetirements.empty() || !m_retainedModelTextureLeases.empty() ||
                m_retirementLedger.GetOutstandingGpuRetirementCount() != 0 ||
                std::any_of(m_trackedResources.begin(), m_trackedResources.end(),
                    [](const auto& entry) { return entry.second.retirement.IsValid(); });
            if (busy || (!m_renderBackendDrained && !GatewayResourcesReleased()))
            {
                ++m_renderStats.gatewayRejections;
                return false;
            }
            m_gatewayGenerations.clear();
            m_trackedResources.clear();
            if (m_virtualGeometry && m_virtualGeometry->reservationGateway == m_gateway)
            {
                if (m_virtualGeometry->state != VirtualGeometryMeshState::Fallback)
                    FallBackVirtualGeometry("Virtual geometry render gateway changed");
                m_virtualGeometry->reservationGateway = nullptr;
            }
        }
        m_gateway = gateway;
        return true;
    }

    bool ResourceSubsystem::GatewayResourcesReleased() const
    {
        for (const auto& [slot, generation] : m_gatewayGenerations)
        {
            const auto status = m_gateway->QueryResourceStatus({slot, generation});
            if (status.code != RenderResourceStatusCode::StaleGeneration &&
                (status.code != RenderResourceStatusCode::Current ||
                 status.state != RenderResourcePublicState::Released))
                return false;
        }
        return true;
    }

    RenderResourceResolveResult ResourceSubsystem::ResolveRenderResource(
        AssetId assetId,
        RenderResourceKind kind) const
    {
        RenderResourceResolveResult result;
        const auto tracked = m_trackedResources.find(assetId);
        if (tracked == m_trackedResources.end())
            return result;
        if (tracked->second.kind != kind)
        {
            result.code = RenderResourceResolveCode::KindMismatch;
            return result;
        }

        if (tracked->second.retirement.IsValid() &&
            std::any_of(m_pendingResources.begin(), m_pendingResources.end(),
                        [assetId](const PendingResource& pending)
                        {
                            return pending.assetId == assetId;
                        }))
        {
            return result;
        }
        result.handle = tracked->second.handle;
        if (m_gateway == nullptr)
            return result;
        result.status = m_gateway->QueryResourceStatus(result.handle);
        if (result.status.code == RenderResourceStatusCode::StaleGeneration ||
            result.status.code == RenderResourceStatusCode::InvalidHandle)
        {
            result.code = RenderResourceResolveCode::StaleGeneration;
            return result;
        }
        result.code = RenderResourceResolveCode::Resolved;
        return result;
    }

    RenderResourceHandle ResourceSubsystem::ResolveAvailableRenderHandle(
        AssetId assetId, RenderResourceKind kind) const noexcept
    {
        if (!m_gateway || !assetId.IsValid())
            return {};
        const auto tracked = m_trackedResources.find(assetId);
        if (tracked == m_trackedResources.end() || tracked->second.kind != kind ||
            tracked->second.retirement.IsValid())
            return {};
        const RenderResourceHandle handle = tracked->second.handle;
        return handle.IsValid() && m_gateway->IsAvailableForRendering(handle)
            ? handle : RenderResourceHandle{};
    }

    ResourcePublicationQueryResult
    ResourceSubsystem::QueryResourcePublication(
        ResourceId resourceId,
        ResourceType expectedType) const noexcept
    {
        ResourcePublicationQueryResult result;
        result.resourceId = resourceId;
        if (resourceId == InvalidResourceId)
        {
            result.code = ResourcePublicationQueryCode::InvalidResourceId;
            return result;
        }

        result.kind = ToRenderResourceKind(expectedType);
        if (result.kind == RenderResourceKind::Invalid)
        {
            result.code = ResourcePublicationQueryCode::UnsupportedResourceType;
            return result;
        }
        {
            std::lock_guard lock(m_publicationViewMutex);
            if (!m_publicationViewAvailable)
            {
                result.code = ResourcePublicationQueryCode::NotInitialized;
                return result;
            }
            if (m_publicationViewOwner != std::this_thread::get_id())
            {
                result.code = ResourcePublicationQueryCode::WrongThread;
                return result;
            }
        }

        const RenderResourceResolveResult resolved = ResolveRenderResource(
            AssetId{resourceId}, result.kind);
        result.handle = resolved.handle;
        result.status = resolved.status;
        switch (resolved.code)
        {
            case RenderResourceResolveCode::Resolved:
                result.code = ResourcePublicationQueryCode::Resolved;
                break;
            case RenderResourceResolveCode::NotFound:
                result.code = resolved.handle.IsValid()
                                  ? ResourcePublicationQueryCode::GatewayUnavailable
                                  : ResourcePublicationQueryCode::NotFound;
                break;
            case RenderResourceResolveCode::KindMismatch:
                result.code = ResourcePublicationQueryCode::KindMismatch;
                break;
            case RenderResourceResolveCode::StaleGeneration:
                result.code = ResourcePublicationQueryCode::StaleGeneration;
                break;
            default:
                result.code = ResourcePublicationQueryCode::NotFound;
                break;
        }
        return result;
    }

    ResourceDiagnosticsQueryResult
    ResourceSubsystem::QueryResourceDiagnostics() const
    {
        ResourceDiagnosticsQueryResult result;
        {
            std::lock_guard lock(m_publicationViewMutex);
            if (!m_publicationViewAvailable)
            {
                result.code = ResourceDiagnosticsQueryCode::NotInitialized;
                result.snapshot =
                    DiagnosticValue<ResourceDiagnosticsSnapshot>::Unavailable(
                        "ResourceSubsystem diagnostics are unavailable outside its initialized lifetime.");
                return result;
            }
            if (m_publicationViewOwner != std::this_thread::get_id())
            {
                result.code = ResourceDiagnosticsQueryCode::WrongThread;
                result.snapshot =
                    DiagnosticValue<ResourceDiagnosticsSnapshot>::Unavailable(
                        "ResourceSubsystem diagnostics may only be queried from its update-owner thread.");
                return result;
            }
        }

        result.code = ResourceDiagnosticsQueryCode::Available;
        result.snapshot =
            DiagnosticValue<ResourceDiagnosticsSnapshot>::Available(
                GetDiagnosticsSnapshot());
        return result;
    }

    bool ResourceSubsystem::PublishRenderResource(
        ResourceHandle<IResource> resource,
        RenderResourceContentOperation operation)
    {
        if (!m_initialized || m_renderShuttingDown ||
            !RequireUpdateThread("PublishRenderResource") ||
            (operation != RenderResourceContentOperation::Create &&
             operation != RenderResourceContentOperation::Replace))
        {
            return false;
        }
        return QueueRenderResourceTree(std::move(resource), operation);
    }

    void ResourceSubsystem::BeginRenderShutdown()
    {
        if (!m_initialized || m_renderShuttingDown)
            return;
        if (!RequireUpdateThread("BeginRenderShutdown"))
            return;

        m_renderShuttingDown = true;
        if (m_virtualGeometry)
        {
            m_virtualGeometry->stream.Cancel();
            m_virtualGeometry->stream.Stop();
            m_virtualGeometry.reset();
        }
        for (const ResourceHandle<ModelResource>& model : m_streamingModels)
        {
            if (model)
                model->CancelTextureStreaming();
        }
        for (const ResourceHandle<ModelResource>& model : m_streamingModels)
        {
            if (model)
            {
                static_cast<void>(
                    m_manager.CancelModelTextureStreaming(
                        model.GetId()));
            }
        }
        m_streamingModels.clear();
        m_pendingResources.clear();
        for (PendingUpload& pending : m_pendingUploads)
        {
            if (pending.request)
                m_localTerminalRequests.push_back(std::move(pending.request));
        }
        m_pendingUploads.clear();
    }

    void ResourceSubsystem::DrainTerminalRenderRequests()
    {
        if (m_initialized && !RequireUpdateThread(
                                 "DrainTerminalRenderRequests"))
        {
            return;
        }

        PollClosureRetirements();

        const size_t localCount = m_localTerminalRequests.size();
        m_localTerminalRequests.clear();
        m_renderStats.terminalRequestsReclaimed += localCount;

        if (m_gateway == nullptr)
            return;

        auto request = m_retainedRequests.begin();
        while (request != m_retainedRequests.end())
        {
            const RenderResourceStatus status =
                m_gateway->QueryResourceStatus(request->second.handle);
            // An unavailable status is not an acknowledgement. The stopped
            // renderer can discard its status table during ordered teardown.
            if ((!m_renderShuttingDown && status.code == RenderResourceStatusCode::InvalidHandle) ||
                !IsTerminalStatus(status))
            {
                ++request;
                continue;
            }

            if (status.state == RenderResourcePublicState::Released ||
                status.code != RenderResourceStatusCode::Current)
            {
                const auto tracked =
                    m_trackedResources.find(request->second.assetId);
                if (tracked != m_trackedResources.end() &&
                    !tracked->second.retirement.IsValid() &&
                    tracked->second.handle == request->second.handle)
                {
                    m_trackedResources.erase(tracked);
                }
            }
            else if (request->second.replacementSource &&
                     status.state == RenderResourcePublicState::GPUReady &&
                     status.failure == RenderResourceFailureCode::None)
            {
                const auto tracked = m_trackedResources.find(request->second.assetId);
                if (tracked != m_trackedResources.end() && tracked->second.handle == request->second.handle &&
                    !tracked->second.retirement.IsValid())
                    tracked->second.publicationSource = request->second.replacementSource;
            }
            if (m_virtualGeometry && m_virtualGeometry->activity &&
                request->second.handle == m_virtualGeometry->activityHandle)
            {
                if (status.code == RenderResourceStatusCode::Current &&
                    status.state == RenderResourcePublicState::GPUReady &&
                    status.failure == RenderResourceFailureCode::None &&
                    status.replacementState == RenderResourceReplacementState::None &&
                    !status.pendingSourceRevision && status.committedContentRevision)
                    m_virtualGeometry->committedRevision = status.committedContentRevision;
                else
                    m_virtualGeometry->activity.reset();
            }
            RetireModelTextureStreamingRequest(request->second.handle);
            request = m_retainedRequests.erase(request);
            ++m_renderStats.terminalRequestsReclaimed;
        }

        // BeginRenderShutdown deliberately preserves current mappings while
        // the dedicated renderer drains accepted frames. Once Render has
        // stopped, its registry owns no live GPU resources and these lookup
        // mappings can be discarded without enqueueing releases ahead of the
        // frames that still reference them.
        if (m_renderShuttingDown)
        {
            m_trackedResources.clear();
        }
    }

    bool ResourceSubsystem::ConfirmRenderBackendDrained() noexcept
    {
        if (!m_initialized || !IsOnUpdateThread() || !m_renderShuttingDown ||
            !m_retainedRequests.empty() || !m_trackedResources.empty())
        {
            return false;
        }
        m_renderBackendDrained = true;
        return true;
    }

    ResourceClosureRetirementSubmitResult
    ResourceSubsystem::SubmitClosureRetirement(
        const ResourceClosureRetirementOutcome& outcome)
    {
        ResourceClosureRetirementSubmitResult result;
        if (!m_initialized)
        {
            result.code = ResourceClosureRetirementSubmitCode::NotInitialized;
            return result;
        }
        if (!RequireUpdateThread("SubmitClosureRetirement"))
        {
            result.code = ResourceClosureRetirementSubmitCode::WrongThread;
            return result;
        }
        if (m_renderShuttingDown && !m_renderBackendDrained)
        {
            result.code =
                ResourceClosureRetirementSubmitCode::RenderShuttingDown;
            return result;
        }
        std::vector<ResourceRetirementHandleCapture> captures;
        try
        {
            captures.reserve(outcome.removedResourceIds.size());
            // This reservation happens before ResourceRetirementLedger may
            // call RequestRelease. Once Begin returns a token, recording it
            // below is allocation-free and cannot lose its exact captures.
            m_activeClosureRetirements.reserve(
                m_activeClosureRetirements.size() + 1);
        }
        catch (...)
        {
            result.code = ResourceClosureRetirementSubmitCode::AllocationFailure;
            return result;
        }
        for (ResourceId resourceId : outcome.removedResourceIds)
        {
            const auto tracked = m_trackedResources.find(AssetId{resourceId});
            if (tracked != m_trackedResources.end() &&
                !tracked->second.retirement.IsValid())
            {
                // Copy the complete Render generation before RequestRelease;
                // the ledger never resolves from ResourceId after this point.
                captures.push_back(
                    ResourceRetirementHandleCapture{resourceId,
                                                    tracked->second.handle});
            }
        }

        // CPU-only closures have no exact Render generation to retire. They
        // still receive a terminal ledger receipt so closure generations and
        // shutdown accounting remain deterministic, but a Render gateway is
        // only a prerequisite when at least one capture exists.
        if (!captures.empty() && m_gateway == nullptr)
        {
            result.code =
                ResourceClosureRetirementSubmitCode::GatewayUnavailable;
            return result;
        }

        result = m_retirementLedger.Begin(outcome, captures, m_gateway);
        if (result.receipt.token.IsValid())
        {
            // A partially rejected batch still owns its admitted handles.
            // Rejection alone does not invalidate any other mapping.
            for (size_t index = 0; index < captures.size(); ++index)
            {
                const auto& capture = captures[index];
                const auto tracked = m_trackedResources.find(AssetId{capture.resourceId});
                if (tracked == m_trackedResources.end() ||
                    tracked->second.handle != capture.handle ||
                    tracked->second.retirement.IsValid())
                    continue;
                if (m_retirementLedger.WasReleaseAdmitted(result.receipt.token, index))
                {
                    tracked->second.retirement = result.receipt.token;
                }
                else if (ResourceRetirementLedger::HasStaleStatus(
                             m_gateway->QueryResourceStatus(capture.handle)))
                {
                    // This generation is already invalid. Forget only that
                    // mapping, without manufacturing a release or success.
                    m_trackedResources.erase(tracked);
                }
            }
            // These requests predate admission and were not accepted by
            // Render. They cannot represent demand for a new publication.
            if (result.receipt.releaseAcceptedCount != 0)
            {
                const auto retiring = [this, token = result.receipt.token](const auto& pending)
                {
                    const auto tracked = m_trackedResources.find(pending.assetId);
                    return tracked != m_trackedResources.end() &&
                           tracked->second.retirement == token;
                };
                std::erase_if(m_pendingResources, retiring);
                std::erase_if(m_pendingUploads, retiring);
            }
            const bool alreadyTracked = std::any_of(
                m_activeClosureRetirements.begin(),
                m_activeClosureRetirements.end(),
                [&result](const ResourceRetirementToken& existing)
                {
                    return existing == result.receipt.token;
                });
            if (!alreadyTracked)
            {
                // reserve above makes this move/copy allocation-free.
                m_activeClosureRetirements.push_back(result.receipt.token);
            }
        }
        return result;
    }

    ResourceClosureRetirementPollResult
    ResourceSubsystem::PollClosureRetirement(ResourceRetirementToken token)
    {
        if (!m_initialized || !RequireUpdateThread("PollClosureRetirement"))
        {
            return {};
        }
        const std::optional<ResourceClosureRetirementReceipt> current =
            m_retirementLedger.Query(token);
        if (!current)
        {
            return {};
        }
        if (current->IsTerminal())
        {
            CompleteRetirement(*current);
            return {ResourceClosureRetirementPollCode::Updated, *current};
        }
        if (m_gateway == nullptr)
        {
            return {};
        }
        const auto polled = m_retirementLedger.Poll(token, *m_gateway);
        if (polled.receipt.IsTerminal())
            CompleteRetirement(polled.receipt);
        return polled;
    }

    std::optional<ResourceClosureRetirementReceipt>
    ResourceSubsystem::QueryClosureRetirement(ResourceRetirementToken token) const
    {
        if (!m_initialized || !IsOnUpdateThread())
        {
            return std::nullopt;
        }
        return m_retirementLedger.Query(token);
    }

    ResourceClosureRetirementAcknowledgeResult
    ResourceSubsystem::AcknowledgeClosureRetirement(
        ResourceRetirementToken token)
    {
        if (!m_initialized || !RequireUpdateThread(
                "AcknowledgeClosureRetirement"))
        {
            return {};
        }
        // The public Poll/Acknowledge pair may run before the next Tick.
        // Consume exact captures while the ledger still owns them.
        const auto current = m_retirementLedger.Query(token);
        if (current && current->IsTerminal())
            CompleteRetirement(*current);
        ResourceClosureRetirementAcknowledgeResult result =
            m_retirementLedger.Acknowledge(token);
        if (result.code == ResourceClosureRetirementAcknowledgeCode::Acknowledged)
        {
            std::erase(m_activeClosureRetirements, token);
            for (auto& scene : m_sceneClosureReleases)
            {
                if (scene.receipt.renderRetirementToken == token)
                    scene.renderAcknowledged = true;
            }
        }
        return result;
    }

    void ResourceSubsystem::NotifyRenderDeviceLost()
    {
        if (!m_initialized || !RequireUpdateThread("NotifyRenderDeviceLost"))
        {
            return;
        }
        if (m_virtualGeometry)
            FallBackVirtualGeometry("Virtual geometry device lost");
        m_retirementLedger.NotifyDeviceLost();
        PollClosureRetirements();
    }

    ResourceSceneClosureReleaseBeginResult
    ResourceSubsystem::BeginSceneAssetClosureRelease(
        AssetResidencyLease&& lease) noexcept
    {
        ResourceSceneClosureReleaseBeginResult result;
        if (!m_initialized)
        {
            result.code = ResourceSceneClosureReleaseBeginCode::NotInitialized;
            return result;
        }
        if (!RequireUpdateThread("BeginSceneAssetClosureRelease"))
        {
            result.code = ResourceSceneClosureReleaseBeginCode::WrongThread;
            return result;
        }
        if (!lease.IsValid())
        {
            return result;
        }
        if (m_nextSceneClosureReleaseToken == 0)
        {
            result.code = ResourceSceneClosureReleaseBeginCode::AllocationFailure;
            return result;
        }

        // The entry and the response each retain an AssetKey value. Copy both
        // before moving the caller's lease: an allocation failure must leave
        // that lease wholly owned by the caller and publish no receipt.
        SceneClosureReleaseEntry entry;
        ResourceSceneClosureReleaseReceipt response;
        try
        {
            m_sceneClosureReleases.reserve(m_sceneClosureReleases.size() + 1);

            const uint64 tokenValue = m_nextSceneClosureReleaseToken;
            const uint64 leaseGeneration = lease.GetGeneration();
            const AssetKey assetKey = lease.GetAssetKey();

            entry.receipt.token = ResourceSceneClosureReleaseToken{
                tokenValue,
                leaseGeneration};
            entry.receipt.assetKey = assetKey;
            entry.receipt.leaseGeneration = leaseGeneration;
            entry.receipt.state = ResourceSceneClosureReleaseState::Queued;
            entry.reactivation = std::make_shared<std::atomic<uint64>>(0);

            // This intentionally copies the prepared receipt rather than
            // querying the persisted entry later. Query/result construction
            // must not allocate after ResourceManager consumes the lease.
            response = entry.receipt;
        }
        catch (...)
        {
            result.code = ResourceSceneClosureReleaseBeginCode::AllocationFailure;
            return result;
        }

        // AssetResidencyLease is move-only and its move is noexcept. From
        // here onward ResourceSubsystem, rather than the caller, owns the
        // valid lease until Manager consumes it. The reserved vector capacity
        // makes this append allocation-free; retain a defensive move-back
        // path for library/debug implementations that still report failure.
        static_assert(
            std::is_nothrow_move_constructible_v<SceneClosureReleaseEntry>);
        entry.retainedLease = std::move(lease);
        try
        {
            m_sceneClosureReleases.push_back(std::move(entry));
        }
        catch (...)
        {
            lease = std::move(entry.retainedLease);
            result.code = ResourceSceneClosureReleaseBeginCode::AllocationFailure;
            return result;
        }

        // Advance only after the receipt has acquired persistent ownership.
        // Value zero is reserved for invalid tokens.
        m_nextSceneClosureReleaseToken =
            m_nextSceneClosureReleaseToken ==
                    std::numeric_limits<uint64>::max()
                ? 1
                : m_nextSceneClosureReleaseToken + 1;
        SceneClosureReleaseEntry& persisted = m_sceneClosureReleases.back();

        AssetResidencyLeaseConsumeResult consumed;
        try
        {
            // Manager's transaction is designed to leave its root/control
            // state and this retained lease unchanged on failure. Keep this
            // catch nevertheless: this public service boundary is noexcept
            // and must expose unexpected Manager failure as retained evidence
            // rather than terminate an Engine shutdown path.
            consumed = m_manager.ConsumeTrackedSceneLease(
                persisted.retainedLease, persisted.reactivation);
        }
        catch (...)
        {
            persisted.receipt.state =
                ResourceSceneClosureReleaseState::FailedRetained;
            response.state = persisted.receipt.state;
            result.code = ResourceSceneClosureReleaseBeginCode::RetainedFailure;
            result.receipt = std::move(response);
            return result;
        }

        persisted.receipt.rootAssetId = consumed.rootAssetId;
        persisted.receipt.closureGeneration = consumed.closureGeneration;
        response.rootAssetId = consumed.rootAssetId;
        response.closureGeneration = consumed.closureGeneration;
        switch (consumed.code)
        {
            case AssetResidencyLeaseConsumeCode::QueuedForClosure:
                result.code = ResourceSceneClosureReleaseBeginCode::Accepted;
                break;
            case AssetResidencyLeaseConsumeCode::ReleasedShared:
                persisted.receipt.state =
                    ResourceSceneClosureReleaseState::CompletedShared;
                response.state = persisted.receipt.state;
                result.code = ResourceSceneClosureReleaseBeginCode::Accepted;
                break;
            case AssetResidencyLeaseConsumeCode::InvalidLease:
            case AssetResidencyLeaseConsumeCode::NotFound:
            case AssetResidencyLeaseConsumeCode::RetainedFailure:
                persisted.receipt.state =
                    ResourceSceneClosureReleaseState::FailedRetained;
                response.state = persisted.receipt.state;
                result.code = ResourceSceneClosureReleaseBeginCode::RetainedFailure;
                break;
        }
        result.receipt = std::move(response);
        return result;
    }

    std::optional<ResourceSceneClosureReleaseReceipt>
    ResourceSubsystem::QuerySceneAssetClosureRelease(
        ResourceSceneClosureReleaseToken token) const
    {
        if (!m_initialized || !IsOnUpdateThread() || !token.IsValid())
        {
            return std::nullopt;
        }
        const auto found = std::find_if(
            m_sceneClosureReleases.begin(),
            m_sceneClosureReleases.end(),
            [token](const SceneClosureReleaseEntry& entry)
            {
                return entry.receipt.token == token;
            });
        return found == m_sceneClosureReleases.end()
                   ? std::nullopt
                   : std::optional<ResourceSceneClosureReleaseReceipt>(
                         found->receipt);
    }

    ResourceSceneClosureReleaseAcknowledgeResult
    ResourceSubsystem::AcknowledgeSceneAssetClosureRelease(
        ResourceSceneClosureReleaseToken token)
    {
        ResourceSceneClosureReleaseAcknowledgeResult result;
        if (!m_initialized || !RequireUpdateThread(
                "AcknowledgeSceneAssetClosureRelease"))
        {
            return result;
        }
        const auto found = std::find_if(
            m_sceneClosureReleases.begin(),
            m_sceneClosureReleases.end(),
            [token](const SceneClosureReleaseEntry& entry)
            {
                return entry.receipt.token == token;
            });
        if (found == m_sceneClosureReleases.end())
        {
            return result;
        }

        result.receipt = found->receipt;
        if (!result.receipt.IsTerminal())
        {
            result.code = ResourceSceneClosureReleaseAcknowledgeCode::NotTerminal;
            return result;
        }
        if (result.receipt.renderRetirementToken.IsValid() && !found->renderAcknowledged)
        {
            const ResourceClosureRetirementAcknowledgeResult retired =
                AcknowledgeClosureRetirement(
                    result.receipt.renderRetirementToken);
            if (retired.code == ResourceClosureRetirementAcknowledgeCode::NotTerminal)
            {
                result.code = ResourceSceneClosureReleaseAcknowledgeCode::NotTerminal;
                return result;
            }
            if (retired.code != ResourceClosureRetirementAcknowledgeCode::Acknowledged)
            {
                return result;
            }
        }
        result.code = ResourceSceneClosureReleaseAcknowledgeCode::Acknowledged;
        m_sceneClosureReleases.erase(found);
        return result;
    }

    ResourceClosureRetirementAdmission
    ResourceSubsystem::AdmitClosureRetirement(
        const ResourceClosureRetirementOutcome& outcome)
    {
        ResourceClosureRetirementAdmission admission;
        const ResourceClosureRetirementSubmitResult submitted =
            SubmitClosureRetirement(outcome);
        admission.receipt = submitted.receipt;
        switch (submitted.code)
        {
            case ResourceClosureRetirementSubmitCode::Accepted:
                admission.code =
                    ResourceClosureRetirementAdmissionCode::CommitCpuClosure;
                break;
            case ResourceClosureRetirementSubmitCode::GatewayUnavailable:
            case ResourceClosureRetirementSubmitCode::AllocationFailure:
                admission.code =
                    ResourceClosureRetirementAdmissionCode::RetryLater;
                break;
            case ResourceClosureRetirementSubmitCode::GatewayRejected:
            case ResourceClosureRetirementSubmitCode::StaleBeforeAdmission:
            case ResourceClosureRetirementSubmitCode::DeviceLost:
            case ResourceClosureRetirementSubmitCode::DuplicateClosureGeneration:
            case ResourceClosureRetirementSubmitCode::InvalidOutcome:
            case ResourceClosureRetirementSubmitCode::TokenExhausted:
            case ResourceClosureRetirementSubmitCode::NotInitialized:
            case ResourceClosureRetirementSubmitCode::WrongThread:
            case ResourceClosureRetirementSubmitCode::RenderShuttingDown:
                admission.code =
                    ResourceClosureRetirementAdmissionCode::FailedRetained;
                break;
        }
        UpdateSceneClosureReleaseFromAdmission(outcome, admission);
        return admission;
    }

    bool ResourceSubsystem::CompleteRetirement(
        const ResourceClosureRetirementReceipt& receipt)
    {
        const auto token = receipt.token;
        const auto* captures = m_retirementLedger.GetCaptures(token);
        if (!captures)
            return false;
        for (const auto& capture : *captures)
        {
            const AssetId asset{capture.resourceId};
            const auto tracked = m_trackedResources.find(asset);
            if (tracked != m_trackedResources.end() &&
                tracked->second.retirement == token &&
                tracked->second.handle == capture.handle)
            {
                m_trackedResources.erase(tracked);
                RetireModelTextureStreamingRequest(capture.handle);
                if (receipt.state == ResourceClosureRetirementState::DeviceLost)
                    RemovePendingAsset(asset);
            }
        }

        bool hasSceneConsumer = false;
        for (SceneClosureReleaseEntry& scene : m_sceneClosureReleases)
        {
            if (scene.receipt.renderRetirementToken != token)
            {
                continue;
            }
            hasSceneConsumer = true;
            switch (receipt.state)
            {
                case ResourceClosureRetirementState::Completed:
                    scene.receipt.state =
                        ResourceSceneClosureReleaseState::Completed;
                    break;
                case ResourceClosureRetirementState::DeviceLost:
                    scene.receipt.state =
                        ResourceSceneClosureReleaseState::DeviceLost;
                    break;
                case ResourceClosureRetirementState::Failed:
                    scene.receipt.state =
                        ResourceSceneClosureReleaseState::FailedRetained;
                    break;
                default:
                    break;
            }
        }
        return hasSceneConsumer;
    }

    void ResourceSubsystem::PollClosureRetirements()
    {
        // Reactivation supersedes only the unadmitted Scene generation.
        // No Render release was requested and no GPU terminal is implied.
        for (SceneClosureReleaseEntry& scene : m_sceneClosureReleases)
        {
            auto& receipt = scene.receipt;
            if (receipt.state == ResourceSceneClosureReleaseState::Queued &&
                !receipt.renderRetirementToken.IsValid() &&
                receipt.closureGeneration != 0 &&
                scene.reactivation->load(std::memory_order_acquire) ==
                    receipt.closureGeneration)
            {
                receipt.state = ResourceSceneClosureReleaseState::CompletedShared;
            }
        }

        for (auto token = m_activeClosureRetirements.begin();
             token != m_activeClosureRetirements.end();)
        {
            ResourceClosureRetirementPollResult polled;
            const std::optional<ResourceClosureRetirementReceipt> current =
                m_retirementLedger.Query(*token);
            if (!current)
            {
                token = m_activeClosureRetirements.erase(token);
                continue;
            }
            if (current->IsTerminal())
            {
                polled.code = ResourceClosureRetirementPollCode::Updated;
                polled.receipt = *current;
            }
            else
            {
                if (m_gateway == nullptr)
                {
                    ++token;
                    continue;
                }
                polled = m_retirementLedger.Poll(*token, *m_gateway);
            }
            if (polled.code == ResourceClosureRetirementPollCode::StaleToken)
            {
                token = m_activeClosureRetirements.erase(token);
                continue;
            }
            if (!polled.receipt.IsTerminal())
            {
                ++token;
                continue;
            }

            const bool hasSceneConsumer = CompleteRetirement(polled.receipt);
            if (hasSceneConsumer)
            {
                ++token;
                continue;
            }

            // A legacy manager unload has no external receipt owner. Once
            // its exact captures have reached a terminal Render state, retire
            // the ledger entry immediately so shutdown cannot accumulate
            // completed tombstones.
            static_cast<void>(m_retirementLedger.Acknowledge(*token));
            token = m_activeClosureRetirements.erase(token);
        }
    }

    void ResourceSubsystem::DrainTerminalSceneClosureReleasesForShutdown()
    {
        // Runtime evidence remains queryable until the owning Scene service
        // explicitly acknowledges it. Deinitialization is different: Render
        // has already completed its terminal drain and ResourceManager is
        // about to destroy the residency control. Remove only receipts whose
        // Render retirement proof is terminal as well; a failed-retained
        // receipt with an in-flight partial release must still block shutdown.
        for (auto scene = m_sceneClosureReleases.begin();
             scene != m_sceneClosureReleases.end();)
        {
            if (!scene->receipt.IsTerminal())
            {
                ++scene;
                continue;
            }

            const ResourceRetirementToken renderToken =
                scene->receipt.renderRetirementToken;
            if (renderToken.IsValid() && !scene->renderAcknowledged)
            {
                const ResourceClosureRetirementAcknowledgeResult retired =
                    m_retirementLedger.Acknowledge(renderToken);
                if (retired.code ==
                    ResourceClosureRetirementAcknowledgeCode::NotTerminal)
                {
                    ++scene;
                    continue;
                }
                if (retired.code !=
                    ResourceClosureRetirementAcknowledgeCode::Acknowledged)
                {
                    // A stale ledger token is a lifecycle contract failure,
                    // not a reason to erase the Scene receipt silently.
                    ++scene;
                    continue;
                }
                std::erase(m_activeClosureRetirements, renderToken);
            }

            scene = m_sceneClosureReleases.erase(scene);
        }
    }

    void ResourceSubsystem::UpdateSceneClosureReleaseFromAdmission(
        const ResourceClosureRetirementOutcome& outcome,
        const ResourceClosureRetirementAdmission& admission)
    {
        auto scene = std::find_if(
            m_sceneClosureReleases.begin(),
            m_sceneClosureReleases.end(),
            [&outcome](const SceneClosureReleaseEntry& entry)
            {
                return entry.receipt.rootAssetId == outcome.rootAssetId &&
                       entry.receipt.closureGeneration ==
                           outcome.closureGeneration &&
                       entry.receipt.state ==
                           ResourceSceneClosureReleaseState::Queued;
            });
        if (scene == m_sceneClosureReleases.end())
        {
            return;
        }

        scene->receipt.sharedRetainedResourceCount =
            outcome.sharedRetainedResourceIds.size();
        scene->receipt.renderRetirementToken = admission.receipt.token;
        switch (admission.code)
        {
            case ResourceClosureRetirementAdmissionCode::CommitCpuClosure:
                scene->receipt.state = admission.receipt.IsTerminal()
                                           ? (admission.receipt.state ==
                                                      ResourceClosureRetirementState::Completed
                                                  ? ResourceSceneClosureReleaseState::Completed
                                                  : ResourceSceneClosureReleaseState::DeviceLost)
                                           : ResourceSceneClosureReleaseState::AwaitingGpuLastUse;
                break;
            case ResourceClosureRetirementAdmissionCode::RetryLater:
                break;
            case ResourceClosureRetirementAdmissionCode::FailedRetained:
                scene->receipt.state =
                    admission.receipt.state ==
                            ResourceClosureRetirementState::DeviceLost
                        ? ResourceSceneClosureReleaseState::DeviceLost
                        : ResourceSceneClosureReleaseState::FailedRetained;
                break;
        }
    }

    ResourceRenderStats ResourceSubsystem::GetRenderResourceStats() const
    {
        ResourceRenderStats stats = m_renderStats;
        stats.pendingResourceCount = m_pendingResources.size();
        stats.pendingUploadCount = m_pendingUploads.size();
        stats.retainedRequestCount = m_retainedRequests.size();
        return stats;
    }

    ResourceDiagnosticsSnapshot ResourceSubsystem::GetDiagnosticsSnapshot() const
    {
        ResourceDiagnosticsSnapshot snapshot =
            m_manager.GetDiagnosticsSnapshot();
        snapshot.pendingUploadCount = m_pendingUploads.size();
        snapshot.pendingRetirementCount = m_retainedRequests.size();
        snapshot.pendingRollbackCount = m_localTerminalRequests.size();

        for (const PendingResource& pending : m_pendingResources)
        {
            if (pending.operation == RenderResourceContentOperation::Replace)
            {
                ++snapshot.pendingReplacementCount;
            }
        }
        for (const PendingUpload& pending : m_pendingUploads)
        {
            if (pending.request && pending.request->GetOperation() ==
                                       RenderResourceContentOperation::Replace)
            {
                ++snapshot.pendingReplacementCount;
            }
        }
        for (const auto& [handle, retained] : m_retainedRequests)
        {
            (void)handle;
            if (retained.request && retained.request->GetOperation() ==
                                        RenderResourceContentOperation::Replace)
            {
                ++snapshot.pendingReplacementCount;
            }
        }
        return snapshot;
    }

    ModelTextureStreamingCancellationReport
    ResourceSubsystem::CancelModelTextureStreaming(
        ResourceHandle<ModelResource> model)
    {
        ModelTextureStreamingCancellationReport report;
        if (!m_initialized || !model || !RequireUpdateThread(
                "CancelModelTextureStreaming"))
        {
            return report;
        }

        const ResourceId modelId = model.GetId();
        const std::vector<ResourceHandle<TextureResource>> textures =
            model->GetStreamingTextures();
        std::unordered_set<ResourceId> textureIds;
        textureIds.reserve(textures.size());
        for (const ResourceHandle<TextureResource>& texture : textures)
        {
            if (texture)
            {
                textureIds.insert(texture.GetId());
            }
        }

        report.stream = m_manager.CancelModelTextureStreaming(
            modelId);
        model->CancelTextureStreaming();
        std::erase_if(
            m_streamingModels,
            [modelId](const ResourceHandle<ModelResource>& value)
            {
                return !value || value.GetId() == modelId;
            });

        const auto targetsTexture = [&textureIds](AssetId assetId)
        {
            return textureIds.contains(assetId.value);
        };
        auto pendingResource = m_pendingResources.begin();
        while (pendingResource != m_pendingResources.end())
        {
            if (!targetsTexture(pendingResource->assetId))
            {
                ++pendingResource;
                continue;
            }
            ++report.discardedPendingUploads;
            if (pendingResource->operation ==
                RenderResourceContentOperation::Replace)
            {
                ++report.discardedPendingReplacements;
            }
            pendingResource = m_pendingResources.erase(pendingResource);
        }

        auto pendingUpload = m_pendingUploads.begin();
        while (pendingUpload != m_pendingUploads.end())
        {
            if (!targetsTexture(pendingUpload->assetId))
            {
                ++pendingUpload;
                continue;
            }
            ++report.discardedPendingUploads;
            if (pendingUpload->request &&
                pendingUpload->request->GetOperation() ==
                    RenderResourceContentOperation::Replace)
            {
                ++report.discardedPendingReplacements;
            }
            if (pendingUpload->request)
            {
                m_localTerminalRequests.push_back(
                    std::move(pendingUpload->request));
            }
            pendingUpload = m_pendingUploads.erase(pendingUpload);
        }

        for (const auto& [handle, retained] : m_retainedRequests)
        {
            if (targetsTexture(retained.assetId) && retained.request &&
                retained.request->GetOperation() ==
                    RenderResourceContentOperation::Replace)
            {
                m_pendingModelTextureRetirements[modelId].insert(handle);
                ++report.acceptedRenderReplacements;
            }
        }
        if (report.acceptedRenderReplacements != 0)
        {
            report.renderState =
                ModelTextureStreamingRenderCancellationState::AwaitingRenderRetirement;
        }
        return report;
    }

    bool ResourceSubsystem::EnsureModelTextureStreaming(
        ResourceHandle<ModelResource> model)
    {
        if (!m_initialized || !model || !RequireUpdateThread(
                "EnsureModelTextureStreaming"))
        {
            return false;
        }

        const ModelTextureStreamingSnapshot before =
            model->GetTextureStreamingSnapshot();
        if (before.stage == ModelTextureStreamingStage::Cancelled)
        {
            static_cast<void>(model->RestartTextureStreamingAfterCancellation());
        }

        const ModelTextureStreamingSnapshot after =
            model->GetTextureStreamingSnapshot();
        if (after.stage == ModelTextureStreamingStage::Cancelled ||
            after.stage == ModelTextureStreamingStage::Failed)
        {
            return false;
        }
        TrackModelTextureStreaming(std::move(model));
        return true;
    }

    bool ResourceSubsystem::BeginModelTextureStreaming(
        ResourceHandle<ModelResource> model)
    {
        if (!m_initialized || m_renderShuttingDown || m_gateway == nullptr ||
            !model || !RequireUpdateThread("BeginModelTextureStreaming") ||
            !m_manager.IsCurrentStreamingModel(*model.Get()))
        {
            return false;
        }

        const ModelTextureStreamingSnapshot snapshot =
            model->GetTextureStreamingSnapshot();
        switch (snapshot.stage)
        {
            case ModelTextureStreamingStage::None:
            case ModelTextureStreamingStage::FullyResident:
            case ModelTextureStreamingStage::Decoding:
            case ModelTextureStreamingStage::Uploading:
                // The operation is idempotent for an already started stream
                // and for models which have no deferred texture sources.
                return true;
            case ModelTextureStreamingStage::Failed:
            case ModelTextureStreamingStage::Cancelled:
                return false;
            case ModelTextureStreamingStage::AwaitingMinimumResident:
                break;
        }

        // Keep the model observable for replacement completion/failure and
        // cancellation before handing decode work to ResourceManager. This is
        // intentionally an explicit consumer action; Tick never calls it.
        TrackModelTextureStreaming(model);
        return m_manager.BeginModelTextureStreaming(
            std::move(model));
    }

    bool ResourceSubsystem::IsModelTextureStreamingRetirementPending(
        ResourceId modelId) const
    {
        const auto found = m_pendingModelTextureRetirements.find(modelId);
        return found != m_pendingModelTextureRetirements.end() &&
               !found->second.empty();
    }

    void ResourceSubsystem::RetainAssetResidencyUntilModelTextureRetirement(
        ResourceId modelId,
        AssetResidencyLease lease)
    {
        if (!lease.IsValid())
        {
            return;
        }
        const auto pending = m_pendingModelTextureRetirements.find(modelId);
        if (pending == m_pendingModelTextureRetirements.end() ||
            pending->second.empty())
        {
            return;
        }
        m_retainedModelTextureLeases[modelId].push_back(std::move(lease));
    }

    bool ResourceSubsystem::CanTeardownSceneAssets() const noexcept
    {
        return m_initialized && IsOnUpdateThread() &&
               m_manager.IsInitialized();
    }

    bool ResourceSubsystem::IsLoaded(const std::string& path) const
    {
        return m_manager.IsLoaded(path);
    }

    bool ResourceSubsystem::IsLoaded(ResourceId id) const
    {
        return m_manager.IsLoaded(id);
    }

    void ResourceSubsystem::Unload(const std::string& path)
    {
        if (RequireUpdateThread("Unload"))
            static_cast<void>(m_manager.Unload(path));
    }

    void ResourceSubsystem::Unload(ResourceId id)
    {
        if (RequireUpdateThread("Unload"))
            static_cast<void>(m_manager.Unload(id));
    }

    void ResourceSubsystem::UnloadUnused()
    {
        if (RequireUpdateThread("UnloadUnused"))
            m_manager.UnloadUnused();
    }

    void ResourceSubsystem::EnableHotReload(bool enable)
    {
        if (!RequireUpdateThread("EnableHotReload"))
            return;
        m_config.enableHotReload = enable;
        m_manager.EnableHotReload(enable);
    }

    void ResourceSubsystem::OnResourceReloaded(
        std::function<void(ResourceId, IResource*)> callback)
    {
        if (RequireUpdateThread("OnResourceReloaded"))
        {
            m_manager.OnResourceReloaded(std::move(callback));
        }
    }

    void ResourceSubsystem::SetCacheLimit(size_t bytes)
    {
        if (RequireUpdateThread("SetCacheLimit"))
            m_manager.SetCacheLimit(bytes);
    }

    void ResourceSubsystem::ClearCache()
    {
        if (RequireUpdateThread("ClearCache"))
            m_manager.ClearCache();
    }

    ResourceManager::Stats ResourceSubsystem::GetStats() const
    {
        return m_manager.GetStats();
    }

    ResourceManager& ResourceSubsystem::GetManager()
    {
        return m_manager;
    }

    const ResourceManager& ResourceSubsystem::GetManager() const
    {
        return m_manager;
    }

    bool ResourceSubsystem::IsOnUpdateThread() const
    {
        return m_updateThreadId == std::thread::id{} ||
               m_updateThreadId == std::this_thread::get_id();
    }

    bool ResourceSubsystem::RequireUpdateThread(const char* operation)
    {
        if (IsOnUpdateThread())
            return true;
        ++m_renderStats.wrongThreadMutations;
        RVX_VERIFY(false,
                   "ResourceSubsystem operation '{}' must run on its registered update thread",
                   operation == nullptr ? "unknown" : operation);
        return false;
    }

    void ResourceSubsystem::HandleLifecycleEvent(
        const ResourceLifecycleEvent& event)
    {
        if (!RequireUpdateThread("HandleLifecycleEvent"))
            return;

        switch (event.type)
        {
            case ResourceLifecycleEventType::Ready:
                ++m_renderStats.readyEvents;
                QueueReadyResource(
                    event,
                    RenderResourceContentOperation::Create);
                break;
            case ResourceLifecycleEventType::Reloaded:
                ++m_renderStats.reloadEvents;
                if (event.resource && event.resource->GetType() == ResourceType::Model)
                {
                    // Source replacement retains the AssetId. Stop tracking
                    // the old object without cancelling the new ID's work.
                    std::erase_if(m_streamingModels, [&](const ResourceHandle<ModelResource>& model)
                    {
                        if (!model || model.GetId() != event.resourceId ||
                            model.Get() == event.resource.Get())
                        {
                            return false;
                        }
                        model->CancelTextureStreaming();
                        return true;
                    });
                }
                QueueReadyResource(
                    event,
                    RenderResourceContentOperation::Replace);
                break;
            case ResourceLifecycleEventType::BeforeUnload:
                ++m_renderStats.unloadEvents;
                if (event.sourceDependencyRemoved)
                {
                    // After a failed replacement the tracked GPU content may
                    // predate the last CPU object. A subsequent re-publication
                    // must reuse that handle and replace its contents instead.
                    const AssetId asset{event.resourceId};
                    if (auto current = m_manager.AcquireReloadSuccessor(event.resourceId))
                    {
                        if (!m_renderShuttingDown && m_trackedResources.contains(asset))
                        {
                            static_cast<void>(QueueRenderResourceTree(
                                std::move(current), RenderResourceContentOperation::Replace, true));
                        }
                    }
                    else
                    {
                        RemovePendingAsset(asset);
                        ReleaseAsset(asset);
                    }
                    break;
                }
                if (event.resource &&
                    event.resource->GetType() == ResourceType::Model)
                {
                    auto* model = static_cast<ModelResource*>(
                        event.resource.Get());
                    model->CancelTextureStreaming();
                    static_cast<void>(
                        m_manager.CancelModelTextureStreaming(
                            event.resourceId));
                    std::erase_if(
                        m_streamingModels,
                        [id = event.resourceId](
                            const ResourceHandle<ModelResource>& value)
                        {
                            return !value || value.GetId() == id;
                        });
                }
                if (event.resource && IsSupersededUnload(AssetId{event.resourceId}, event.resource.Get()))
                    break;
                // A delayed cache eviction and a closure event both name a
                // specific CPU object. Preserve a later same-ID publication.
                RemovePendingAsset(AssetId{event.resourceId}, event.resource.Get());
                if (event.closureRetirementToken.IsValid())
                {
                    // The pre-commit closure callback captured this exact
                    // render generation and admitted RequestRelease before
                    // ResourceCache erased the CPU resource. Preserve that
                    // single ownership path; a legacy ReleaseAsset here would
                    // either double-release or resolve a reused slot.
                    break;
                }
                ReleaseAsset(AssetId{event.resourceId});
                break;
        }
    }

    void ResourceSubsystem::QueueReadyResource(
        const ResourceLifecycleEvent& event,
        RenderResourceContentOperation operation)
    {
        if (m_renderShuttingDown || !event.resource ||
            event.resourceId == InvalidResourceId)
        {
            return;
        }

        static_cast<void>(QueueRenderResourceTree(event.resource, operation, true));
    }

    bool ResourceSubsystem::QueueRenderResourceTree(
        ResourceHandle<IResource> rootResource,
        RenderResourceContentOperation operation,
        bool publishedRoot)
    {
        if (!rootResource ||
            rootResource.GetId() == InvalidResourceId)
        {
            return false;
        }

        const ResourceId rootResourceId = rootResource.GetId();
        const uint64 budgetEpoch = m_renderWorkBudget ? m_renderWorkBudget->GetSnapshot().epoch : 0;
        ModelTexturePublication rootPublication{};
        if (publishedRoot && operation == RenderResourceContentOperation::Replace &&
            rootResource->GetType() == ResourceType::Texture)
        {
            // Bind the manager's exact publication while its Reloaded event is
            // dispatched. A later failure must never look up a ticket by ID.
            for (const auto& ticket : m_manager.GetPendingModelTexturePublicationTickets())
            {
                if (ticket.texture.Get() == rootResource.Get())
                {
                    rootPublication = ticket;
                    break;
                }
            }
        }

        const uint64 sourceRevision = m_nextSourceRevision++;
        std::vector<ResourceHandle<IResource>> resourcesToQueue{
            std::move(rootResource)};
        std::unordered_set<ResourceId> visited;
        size_t nextResource = 0;
        bool renderResourceFound = false;
        while (nextResource < resourcesToQueue.size())
        {
            ResourceHandle<IResource> resource =
                resourcesToQueue[nextResource++];
            if (!resource || resource.GetId() == InvalidResourceId ||
                !visited.insert(resource.GetId()).second)
            {
                continue;
            }

            for (ResourceId dependencyId : resource->GetAllDependencies())
            {
                if (dependencyId == InvalidResourceId ||
                    visited.contains(dependencyId))
                {
                    continue;
                }
                if (IResource* dependency =
                        m_manager.GetCache().Get(dependencyId))
                {
                    resourcesToQueue.emplace_back(dependency);
                }
            }

            const RenderResourceKind kind =
                ToRenderResourceKind(resource->GetType());
            if (kind == RenderResourceKind::Invalid)
                continue;
            renderResourceFound = true;
            m_renderPublicationStarted = true;

            // A Reloaded lifecycle event belongs only to its root resource.
            // Dependencies are ensured/create-if-missing; replacing them here
            // would reinterpret a material/model revision as texture/mesh
            // content changes and duplicate their own lifecycle events.
            const RenderResourceContentOperation resourceOperation =
                resource.GetId() == rootResourceId
                    ? operation
                    : RenderResourceContentOperation::Create;

            const AssetId assetId{resource.GetId()};
            const auto publication = resource.GetId() == rootResourceId
                ? rootPublication : ModelTexturePublication{};
            const auto tracked = m_trackedResources.find(assetId);
            const bool retiring = tracked != m_trackedResources.end() &&
                                  tracked->second.retirement.IsValid();
            const bool replacingVirtualSource =
                resourceOperation == RenderResourceContentOperation::Replace &&
                m_virtualGeometry && m_virtualGeometry->assetId == assetId;
            if (replacingVirtualSource)
            {
                if (!m_virtualGeometry->copied &&
                    m_virtualGeometry->state != VirtualGeometryMeshState::Fallback)
                    FallBackVirtualGeometry("Selected mesh source was replaced before virtual geometry enqueue");
                else
                    m_virtualGeometry->activity.reset();
            }
            if (m_virtualGeometry && m_virtualGeometry->state == VirtualGeometryMeshState::Streaming &&
                !m_virtualGeometry->sourceRevision && kind == RenderResourceKind::Mesh)
            {
                const auto* mesh = dynamic_cast<const MeshResource*>(resource.Get());
                if (mesh && mesh->GetCookedSourceIdentity() == m_virtualGeometry->source)
                {
                    // Claim the original intent, before Replace or a retiring
                    // generation can be normalized into a deferred Create.
                    if (operation != RenderResourceContentOperation::Create ||
                        tracked != m_trackedResources.end() ||
                        std::any_of(m_pendingResources.begin(), m_pendingResources.end(),
                            [assetId](const PendingResource& item) { return item.assetId == assetId; }))
                        FallBackVirtualGeometry("Selected mesh was not a fresh creation");
                    else
                    {
                        m_virtualGeometry->assetId = assetId;
                        m_virtualGeometry->sourceRevision = sourceRevision;
                    }
                }
            }
            if (tracked != m_trackedResources.end() && tracked->second.kind != kind)
            {
                ++m_renderStats.gatewayRejections;
                continue;
            }

            // A reservation can outlive its unsubmitted CPU work. Transfer
            // that reservation to the new publication before the tracked-ID
            // fast path, without touching a request already accepted by Render.
            bool resumeCreate = false;
            const auto superseded = [&](const auto& pending)
            {
                return pending.budgetEpoch != budgetEpoch ||
                       (publication.requestId != 0 && pending.publication.requestId != 0 &&
                        pending.publication.requestId != publication.requestId);
            };
            if (m_renderWorkBudget || publication.requestId != 0)
            {
                std::erase_if(m_pendingUploads, [&](const PendingUpload& upload)
                {
                    const bool replacesQueuedSuffix =
                        replacingVirtualSource && upload.virtualSource && upload.assetId == assetId;
                    if (upload.assetId != assetId || upload.kind != kind ||
                        (!superseded(upload) && !replacesQueuedSuffix))
                        return false;
                    resumeCreate = resumeCreate ||
                        upload.request->GetOperation() == RenderResourceContentOperation::Create;
                    if (superseded(upload))
                        ++m_renderStats.uploadBudgetStale;
                    else
                        ++m_renderStats.replacementsCoalesced;
                    if (replacesQueuedSuffix && m_virtualGeometry->state != VirtualGeometryMeshState::Fallback)
                        FallBackVirtualGeometry("Selected mesh source was replaced before virtual geometry enqueue");
                    m_localTerminalRequests.push_back(upload.request);
                    return true;
                });
            }
            auto pending = std::find_if(
                m_pendingResources.begin(),
                m_pendingResources.end(),
                [assetId](const PendingResource& value)
                {
                    return value.assetId == assetId;
                });
            if (pending != m_pendingResources.end() && pending->kind == kind &&
                superseded(*pending))
            {
                resumeCreate = resumeCreate || pending->operation == RenderResourceContentOperation::Create;
                ++m_renderStats.uploadBudgetStale;
                m_pendingResources.erase(pending);
                pending = m_pendingResources.end();
            }
            if (tracked != m_trackedResources.end() && !retiring && !resumeCreate &&
                resourceOperation != RenderResourceContentOperation::Replace)
                continue;
            // Draining an old terminal handle and consuming the waiting
            // create are separate operations. Coalesce across that gap too.
            const bool deferred = retiring ||
                (pending != m_pendingResources.end() &&
                 pending->deferredSource != DeferredCreateSource::None);
            const bool cached = publishedRoot || resource.GetId() != rootResourceId;
            const auto source = !deferred ? DeferredCreateSource::None
                : cached ? DeferredCreateSource::Cache : DeferredCreateSource::Explicit;
            if (source == DeferredCreateSource::Cache &&
                m_manager.GetCache().Get(resource.GetId()) != resource.Get())
                continue;
            if (pending != m_pendingResources.end())
            {
                if (pending->kind != kind)
                {
                    ++m_renderStats.gatewayRejections;
                    continue;
                }
                if (deferred)
                {
                    // A newer publication can supersede the waiting object
                    // before its predecessor's BeforeUnload is dispatched.
                    pending->resource = resource;
                    pending->sourceRevision = sourceRevision;
                    pending->operation = RenderResourceContentOperation::Create;
                    pending->deferredSource = source;
                    pending->budgetEpoch = budgetEpoch;
                    pending->publication = publication;
                }
                else if (resourceOperation ==
                    RenderResourceContentOperation::Replace)
                {
                    pending->resource = resource;
                    pending->sourceRevision = sourceRevision;
                    pending->budgetEpoch = budgetEpoch;
                    pending->publication = publication;
                    if (pending->operation !=
                        RenderResourceContentOperation::Create)
                    {
                        pending->operation =
                            RenderResourceContentOperation::Replace;
                    }
                    if (HigherPriority(GetUploadPriority(resource->GetType()),
                                       pending->priority))
                    {
                        pending->priority =
                            GetUploadPriority(resource->GetType());
                    }
                    ++m_renderStats.replacementsCoalesced;
                }
                continue;
            }

            const RenderResourceContentOperation effectiveOperation =
                retiring || resumeCreate || tracked == m_trackedResources.end()
                    ? RenderResourceContentOperation::Create
                    : resourceOperation;
            m_pendingResources.push_back(PendingResource{
                assetId,
                kind,
                resource,
                GetUploadPriority(resource->GetType()),
                m_nextFifoOrder++,
                sourceRevision,
                effectiveOperation,
                source,
                budgetEpoch,
                publication});
            if (effectiveOperation ==
                RenderResourceContentOperation::Replace)
            {
                ++m_renderStats.replacementsQueued;
            }
        }
        return renderResourceFound;
    }

    void ResourceSubsystem::TrackModelTextureStreaming(
        ResourceHandle<ModelResource> model)
    {
        if (!model ||
            !model->GetTextureStreamingSnapshot().HasStreamingTextures())
        {
            return;
        }
        const auto existing = std::find_if(
            m_streamingModels.begin(),
            m_streamingModels.end(),
            [id = model.GetId()](const ResourceHandle<ModelResource>& value)
            {
                return value && value.GetId() == id;
            });
        if (existing == m_streamingModels.end())
            m_streamingModels.push_back(std::move(model));
    }

    void ResourceSubsystem::FailModelTexturePublication(
        const ModelTexturePublication& publication,
        const std::string& reason)
    {
        if (publication.requestId != 0)
            static_cast<void>(m_manager.CompleteModelTexturePublication(publication, false, reason));
    }

    void ResourceSubsystem::RetireModelTextureStreamingRequest(
        const RenderResourceHandle& handle)
    {
        auto pending = m_pendingModelTextureRetirements.begin();
        while (pending != m_pendingModelTextureRetirements.end())
        {
            pending->second.erase(handle);
            if (!pending->second.empty())
            {
                ++pending;
                continue;
            }

            m_retainedModelTextureLeases.erase(pending->first);
            pending = m_pendingModelTextureRetirements.erase(pending);
        }
    }

    void ResourceSubsystem::ProcessModelTextureStreaming()
    {
        if (m_gateway == nullptr)
            return;

        auto isReady = [this](AssetId assetId,
                              RenderResourceKind kind,
                              bool requireNoReplacement,
                              bool& failed)
        {
            const RenderResourceResolveResult resolved =
                ResolveRenderResource(assetId, kind);
            if (resolved.code == RenderResourceResolveCode::NotFound)
                return false;
            if (resolved.code != RenderResourceResolveCode::Resolved ||
                resolved.status.code != RenderResourceStatusCode::Current ||
                resolved.status.state == RenderResourcePublicState::Failed ||
                resolved.status.state == RenderResourcePublicState::Released ||
                (resolved.status.failure != RenderResourceFailureCode::None &&
                 resolved.status.replacementState ==
                     RenderResourceReplacementState::None))
            {
                failed = true;
                return false;
            }
            return resolved.status.state == RenderResourcePublicState::GPUReady &&
                   (!requireNoReplacement ||
                    resolved.status.replacementState ==
                        RenderResourceReplacementState::None);
        };
        auto hasLocalPublication = [this](AssetId assetId)
        {
            const bool pendingResource = std::any_of(
                m_pendingResources.begin(),
                m_pendingResources.end(),
                [assetId](const PendingResource& value)
                {
                    return value.assetId == assetId;
                });
            const bool pendingUpload = std::any_of(
                m_pendingUploads.begin(),
                m_pendingUploads.end(),
                [assetId](const PendingUpload& value)
                {
                    return value.assetId == assetId;
                });
            const bool retained = std::any_of(
                m_retainedRequests.begin(),
                m_retainedRequests.end(),
                [assetId](const auto& value)
                {
                    return value.second.assetId == assetId;
                });
            return pendingResource || pendingUpload || retained;
        };

        ResourceManager& manager = m_manager;
        for (const auto& ticket : manager.GetPendingModelTexturePublicationTickets())
        {
            const auto& texture = ticket.texture;
            if (!texture)
                continue;
            const AssetId textureAsset{texture.GetId()};
            if (hasLocalPublication(textureAsset))
                continue;

            const RenderResourceResolveResult resolved =
                ResolveRenderResource(textureAsset,
                                      RenderResourceKind::Texture);
            const auto tracked = m_trackedResources.find(textureAsset);
            if (resolved.code == RenderResourceResolveCode::NotFound ||
                tracked == m_trackedResources.end() ||
                tracked->second.publicationEpoch != ticket.epoch ||
                tracked->second.publicationRequestId != ticket.requestId)
            {
                static_cast<void>(manager.CompleteModelTexturePublication(
                    ticket,
                    false,
                    "A streamed texture publication lost its matching render handoff"));
                continue;
            }

            bool failed = false;
            const bool ready = isReady(textureAsset,
                                       RenderResourceKind::Texture,
                                       true,
                                       failed);
            if (failed)
            {
                static_cast<void>(manager.CompleteModelTexturePublication(
                    ticket,
                    false,
                    "A streamed texture replacement failed on Render"));
            }
            else if (ready)
            {
                static_cast<void>(manager.CompleteModelTexturePublication(
                    ticket, true));
            }
        }

        // GPU readiness establishes only that fallback geometry/materials can
        // be drawn. It does not establish that a consumer has ever seen that
        // fallback. SceneAssetLoadCoordinator supplies the separate
        // applied-and-presented proof before it calls BeginModelTextureStreaming.
        std::erase_if(
            m_streamingModels,
            [](const ResourceHandle<ModelResource>& model)
            {
                if (!model)
                    return true;
                const ModelTextureStreamingStage stage =
                    model->GetTextureStreamingSnapshot().stage;
                return stage == ModelTextureStreamingStage::Failed ||
                       stage == ModelTextureStreamingStage::Cancelled ||
                       stage == ModelTextureStreamingStage::FullyResident ||
                       stage == ModelTextureStreamingStage::None;
            });
    }

    void ResourceSubsystem::FailPendingTextureDependents(AssetId texture, uint64 budgetEpoch)
    {
        // A permanently refused create cannot satisfy a waiting material.
        // Mark only this epoch's actual consumers. Defer vector compaction
        // because the failed texture can itself still be under construction.
        for (PendingResource& pending : m_pendingResources)
        {
            if (pending.kind != RenderResourceKind::Material || pending.budgetEpoch != budgetEpoch)
                continue;
            const auto* material = dynamic_cast<const MaterialResource*>(pending.resource.Get());
            if (!material)
                continue;
            const auto& bindings = material->GetTextures();
            if (std::none_of(bindings.begin(), bindings.end(), [texture](const auto& binding)
                { return binding.second.GetId() == texture.value; }))
                continue;
            if (pending.operation == RenderResourceContentOperation::Replace)
                ++m_renderStats.replacementFailures;
            else
            {
                const auto tracked = m_trackedResources.find(pending.assetId);
                if (tracked != m_trackedResources.end() && !tracked->second.retirement.IsValid() &&
                    m_gateway->QueryResourceStatus(tracked->second.handle).state == RenderResourcePublicState::Reserved)
                    ReleaseAsset(pending.assetId);
            }
            ++m_renderStats.uploadDependencyFailures;
            ++m_renderStats.buildFailures;
            pending.resource = nullptr;
        }
    }

    void ResourceSubsystem::ProcessPendingResources()
    {
        std::stable_sort(
            m_pendingResources.begin(),
            m_pendingResources.end(),
            [](const PendingResource& left, const PendingResource& right)
            {
                if (left.priority != right.priority)
                    return HigherPriority(left.priority, right.priority);
                return left.fifoOrder < right.fifoOrder;
            });

        size_t index = 0;
        while (index < m_pendingResources.size())
        {
            if (TryBuildPendingResource(m_pendingResources[index]))
            {
                m_pendingResources.erase(m_pendingResources.begin() + index);
            }
            else
            {
                ++index;
            }
        }
    }

    void ResourceSubsystem::ProcessPendingUploads()
    {
        if (m_gateway == nullptr)
            return;

        std::stable_sort(
            m_pendingUploads.begin(),
            m_pendingUploads.end(),
            [](const PendingUpload& left, const PendingUpload& right)
            {
                if (left.priority != right.priority)
                    return HigherPriority(left.priority, right.priority);
                return left.fifoOrder < right.fifoOrder;
            });

        size_t index = 0;
        while (index < m_pendingUploads.size())
        {
            PendingUpload& pending = m_pendingUploads[index];
            const bool stale = m_renderWorkBudget &&
                pending.budgetEpoch != m_renderWorkBudget->GetSnapshot().epoch;
            // A prior upload can defer this request across ticks. Do not hand
            // off the suffix after its tagged CPU source has been replaced.
            const auto* candidate = dynamic_cast<const MeshResource*>(pending.virtualSource.Get());
            const auto* selection = pending.virtualSource ? m_virtualGeometry.get() : nullptr;
            const auto virtualOwner = selection
                ? m_trackedResources.find(pending.assetId) : m_trackedResources.end();
            const bool ownsReservation = selection && selection->reservationGateway == m_gateway &&
                selection->reservedHandle == pending.handle &&
                virtualOwner != m_trackedResources.end() &&
                virtualOwner->second.handle == pending.handle &&
                !virtualOwner->second.retirement.IsValid() &&
                virtualOwner->second.publicationSource == pending.virtualSource.Get();
            const RenderResourceStatus reservation = ownsReservation
                ? m_gateway->QueryResourceStatus(pending.handle) : RenderResourceStatus{};
            if (!stale && ownsReservation && reservation.code == RenderResourceStatusCode::InvalidHandle)
            {
                // Preserve a release route and the exact deferred request.
                // An unavailable lookup is neither a retry nor a lost generation.
                ++index;
                continue;
            }
            const bool unusedReservation = ownsReservation &&
                reservation.code == RenderResourceStatusCode::Current &&
                reservation.state == RenderResourcePublicState::Reserved &&
                reservation.failure == RenderResourceFailureCode::None;
            const bool liveSource = unusedReservation && candidate && pending.request &&
                selection->activity && selection->state == VirtualGeometryMeshState::Ready &&
                selection->assetId == pending.assetId && selection->activityHandle == pending.handle &&
                selection->epoch == pending.budgetEpoch &&
                selection->sourceRevision == pending.request->GetSourceRevision();
            const bool changedCookedTag = liveSource && candidate->GetCookedSourceIdentity() != selection->source;
            const bool lostSource = pending.virtualSource && (!liveSource || changedCookedTag);
            if (pending.virtualSource && !stale && !lostSource && pending.virtualEnqueueDeferred)
                m_virtualGeometry->activity->enqueueRetries = ++pending.virtualEnqueueRetries;
            const RenderUploadEnqueueResult result = stale
                ? RenderUploadEnqueueResult{RenderUploadEnqueueCode::Cancelled}
                : lostSource ? RenderUploadEnqueueResult{RenderUploadEnqueueCode::InvalidRequest}
                             : m_gateway->TryEnqueueUpload(pending.request);
            const bool queueFull = result.code == RenderUploadEnqueueCode::QueueFullByBytes ||
                                   result.code == RenderUploadEnqueueCode::QueueFullByCount;
            if (pending.virtualSource && !stale && !lostSource && (queueFull || pending.virtualEnqueueDeferred))
                RVX_CORE_DEBUG("Virtual geometry enqueue asset={} handle={}:{} attempt={} retry={} code={}",
                               pending.assetId.value, pending.handle.slot, pending.handle.generation,
                               pending.virtualEnqueueRetries + 1u, pending.virtualEnqueueRetries,
                               static_cast<uint32>(result.code));
            if (pending.virtualSource && result.code != RenderUploadEnqueueCode::Accepted)
            {
                if (!stale && !lostSource && queueFull &&
                    pending.virtualEnqueueRetries < m_virtualGeometry->maxEnqueueRetries)
                {
                    // Keep the exact request, lease and FIFO position for the next update.
                    // A later, smaller upload may fit the currently free space.
                    pending.virtualEnqueueDeferred = true;
                    if (result.code == RenderUploadEnqueueCode::QueueFullByCount)
                        ++m_renderStats.queueFullByCount;
                    else
                        ++m_renderStats.queueFullByBytes;
                    ++m_renderStats.retryAttempts;
                    ++index;
                    continue;
                }
                if (m_virtualGeometry && m_virtualGeometry->state != VirtualGeometryMeshState::Fallback)
                {
                    const char* reason = "Render gateway refused the virtual geometry suffix";
                    if (stale)
                        reason = "Virtual geometry enqueue budget epoch expired";
                    else if (changedCookedTag)
                        reason = "Selected mesh lost its cooked identity before enqueue";
                    else if (lostSource)
                        reason = "Virtual geometry source or reservation expired before enqueue";
                    else if (queueFull && m_virtualGeometry->maxEnqueueRetries != 0)
                        reason = "Virtual geometry enqueue retry limit exhausted";
                    else if (result.code == RenderUploadEnqueueCode::PayloadTooLarge)
                        reason = "Virtual geometry upload exceeded the render gateway payload limit";
                    else if (result.code == RenderUploadEnqueueCode::InvalidRequest)
                        reason = "Render gateway rejected the virtual geometry upload as invalid";
                    FallBackVirtualGeometry(reason);
                }
                // Rebuild L0 from the current CPU mesh, including when its cooked
                // tag changed, while this exact Create reservation is still unused.
                if (!stale && liveSource &&
                    (changedCookedTag || queueFull || result.code == RenderUploadEnqueueCode::PayloadTooLarge ||
                     result.code == RenderUploadEnqueueCode::InvalidRequest) &&
                    std::none_of(m_pendingResources.begin(), m_pendingResources.end(),
                        [&pending](const PendingResource& item) { return item.assetId == pending.assetId; }))
                {
                    m_pendingResources.push_back(PendingResource{
                        pending.assetId, pending.kind, pending.virtualSource, pending.priority,
                        pending.fifoOrder, pending.request->GetSourceRevision(),
                        RenderResourceContentOperation::Create, DeferredCreateSource::None,
                        pending.budgetEpoch, pending.publication});
                    m_pendingUploads.erase(m_pendingUploads.begin() + index);
                    ++m_renderStats.retryAttempts;
                    continue;
                }
                if (!unusedReservation)
                {
                    // There is no exact unused Create reservation left to release.
                    if (ownsReservation && reservation.code == RenderResourceStatusCode::StaleGeneration)
                        m_trackedResources.erase(virtualOwner);
                    m_localTerminalRequests.push_back(std::move(pending.request));
                    m_pendingUploads.erase(m_pendingUploads.begin() + index);
                    continue;
                }
            }
            if (result.code == RenderUploadEnqueueCode::Accepted)
            {
                const auto tracked = m_trackedResources.find(pending.assetId);
                if (tracked != m_trackedResources.end() && tracked->second.handle == pending.handle)
                {
                    tracked->second.publicationEpoch = pending.publication.epoch;
                    tracked->second.publicationRequestId = pending.publication.requestId;
                }
                // This instant is emitted only after the narrow render gateway
                // has accepted ownership of the immutable request.  It is not
                // inferred from later status polling.
                const ResourceUploadRequestRef acceptedRequest = pending.request;
                Diagnostics::RecordTraceInstant(
                    m_config.startupTraceContext,
                    "UploadQueued",
                    {{"assetId", pending.assetId.value},
                     {"requestSequence", acceptedRequest->GetSequence()},
                     {"sourceRevision", acceptedRequest->GetSourceRevision()},
                     {"bytes", acceptedRequest->GetDeclaredPayloadBytes()},
                     {"kind", static_cast<uint64>(acceptedRequest->GetKind())}});
                m_retainedRequests.emplace(
                    pending.handle,
                    RetainedRequest{pending.assetId,
                                    pending.handle,
                                    std::move(pending.request),
                                    pending.replacementSource});
                m_pendingUploads.erase(m_pendingUploads.begin() + index);
                ++m_renderStats.enqueueAccepted;
                continue;
            }
            if (queueFull && !pending.virtualSource)
            {
                if (result.code == RenderUploadEnqueueCode::QueueFullByCount)
                    ++m_renderStats.queueFullByCount;
                else
                    ++m_renderStats.queueFullByBytes;
                ++m_renderStats.retryAttempts;
                break;
            }

            const bool tooLarge = result.code == RenderUploadEnqueueCode::PayloadTooLarge;
            if (tooLarge)
                ++m_renderStats.uploadQueueTooLarge;
            if (stale)
                ++m_renderStats.uploadBudgetStale;
            else
                ++m_renderStats.gatewayRejections;
            const RenderResourceStatus status =
                m_gateway->QueryResourceStatus(pending.handle);
            const bool replacement = pending.request != nullptr &&
                pending.request->GetOperation() ==
                    RenderResourceContentOperation::Replace;
            if (replacement)
            {
                ++m_renderStats.replacementFailures;
                FailModelTexturePublication(
                    pending.publication,
                    "A streamed texture replacement was rejected by the render gateway");
                if (status.code == RenderResourceStatusCode::StaleGeneration ||
                    (status.code == RenderResourceStatusCode::Current &&
                     status.state == RenderResourcePublicState::Released))
                {
                    const auto tracked =
                        m_trackedResources.find(pending.assetId);
                    if (tracked != m_trackedResources.end() &&
                        tracked->second.handle == pending.handle)
                    {
                        m_trackedResources.erase(tracked);
                    }
                }
                m_localTerminalRequests.push_back(
                    std::move(pending.request));
                m_pendingUploads.erase(m_pendingUploads.begin() + index);
                continue;
            }
            if (tooLarge && pending.kind == RenderResourceKind::Texture)
                FailPendingTextureDependents(pending.assetId, pending.budgetEpoch);
            // Keep the asset mapping when release was not admitted. This also
            // lets a later unload retire a temporarily unqueryable reservation.
            bool forgetMapping = status.code == RenderResourceStatusCode::StaleGeneration ||
                (status.code == RenderResourceStatusCode::Current &&
                 (status.state == RenderResourcePublicState::Released ||
                  status.state == RenderResourcePublicState::Evicting));
            bool waitForTerminal = forgetMapping;
            if (!waitForTerminal && !IsTerminalStatus(status))
            {
                const RenderReleaseResult release =
                    m_gateway->RequestRelease(pending.handle);
                waitForTerminal =
                    release.code == RenderReleaseCode::Accepted ||
                    release.code == RenderReleaseCode::AlreadyPending;
                forgetMapping = waitForTerminal || release.code == RenderReleaseCode::StaleGeneration;
                if (release.code == RenderReleaseCode::Accepted)
                    ++m_renderStats.releasesAccepted;
            }

            // Neither case submitted any work to Render. Retiring the
            // reservation must not pin a rejected payload behind a GPU fence.
            if (waitForTerminal && !tooLarge && !stale && !pending.virtualSource)
            {
                m_retainedRequests.emplace(
                    pending.handle,
                    RetainedRequest{pending.assetId,
                                    pending.handle,
                                    std::move(pending.request)});
            }
            else
            {
                m_localTerminalRequests.push_back(std::move(pending.request));
            }
            const auto tracked = m_trackedResources.find(pending.assetId);
            if (forgetMapping && tracked != m_trackedResources.end() &&
                tracked->second.handle == pending.handle)
            {
                m_trackedResources.erase(tracked);
            }
            m_pendingUploads.erase(m_pendingUploads.begin() + index);
        }
    }

    bool ResourceSubsystem::TryBuildPendingResource(PendingResource& pending)
    {
        if (m_gateway == nullptr || !pending.resource)
            return pending.resource == nullptr;

        RenderResourceReserveResult reserve;
        const auto tracked = m_trackedResources.find(pending.assetId);
        if (m_renderWorkBudget && pending.budgetEpoch != m_renderWorkBudget->GetSnapshot().epoch)
        {
            ++m_renderStats.uploadBudgetStale;
            if (pending.operation == RenderResourceContentOperation::Replace)
                ++m_renderStats.replacementFailures;
            else if (tracked != m_trackedResources.end() && !tracked->second.retirement.IsValid() &&
                     m_gateway->QueryResourceStatus(tracked->second.handle).state == RenderResourcePublicState::Reserved)
                ReleaseAsset(pending.assetId);
            FailModelTexturePublication(pending.publication, "Upload budget epoch expired");
            return true;
        }
        if (tracked != m_trackedResources.end() && tracked->second.retirement.IsValid())
            return false;
        if (pending.deferredSource == DeferredCreateSource::Cache &&
            m_manager.GetCache().Get(pending.assetId.value) != pending.resource.Get())
        {
            // Keep checking across gateway backpressure, until a handle is owned.
            return true;
        }
        if (tracked == m_trackedResources.end())
        {
            reserve = m_gateway->ReserveResource(pending.assetId,
                                                 pending.kind);
            if (reserve.code == RenderResourceReserveCode::CapacityExceeded)
            {
                ++m_renderStats.retryAttempts;
                return false;
            }
            if (reserve.code != RenderResourceReserveCode::Reserved &&
                reserve.code != RenderResourceReserveCode::Existing)
            {
                ++m_renderStats.gatewayRejections;
                return true;
            }
            if (reserve.code == RenderResourceReserveCode::Reserved)
                ++m_renderStats.reservations;
            else
                ++m_renderStats.existingReservations;
            // A newer reservation of this slot supersedes the old generation.
            // Record Existing as well: its handle belongs to the same issuer.
            m_gatewayGenerations[reserve.handle.slot] = reserve.handle.generation;
            m_trackedResources[pending.assetId] =
                TrackedResource{pending.kind, reserve.handle};
            pending.deferredSource = DeferredCreateSource::None;
            pending.operation = RenderResourceContentOperation::Create;
        }
        else
        {
            if (tracked->second.kind != pending.kind)
            {
                ++m_renderStats.gatewayRejections;
                return true;
            }
            reserve.handle = tracked->second.handle;
            reserve.status = m_gateway->QueryResourceStatus(reserve.handle);
            reserve.code = RenderResourceReserveCode::Existing;
        }

        const RenderResourceStatus status =
            m_gateway->QueryResourceStatus(reserve.handle);
        if (status.code == RenderResourceStatusCode::InvalidHandle)
        {
            ++m_renderStats.gatewayRejections;
            return false;
        }
        bool ownsVirtualReservation = false;
        if (IsVirtualGeometryCandidate(pending) &&
            (m_virtualGeometry->state == VirtualGeometryMeshState::Streaming ||
             m_virtualGeometry->state == VirtualGeometryMeshState::Ready))
        {
            auto& selection = *m_virtualGeometry;
            const auto owner = m_trackedResources.find(pending.assetId);
            ownsVirtualReservation =
                status.code == RenderResourceStatusCode::Current &&
                status.state == RenderResourcePublicState::Reserved &&
                status.failure == RenderResourceFailureCode::None &&
                owner != m_trackedResources.end() &&
                (selection.reservedHandle.IsValid()
                     ? selection.reservationGateway == m_gateway &&
                       selection.reservedHandle == reserve.handle &&
                       owner->second.publicationSource == pending.resource.Get()
                     : reserve.code == RenderResourceReserveCode::Reserved);
            if (!ownsVirtualReservation)
                FallBackVirtualGeometry("Selected mesh reservation is not a new current generation");
            else
            {
                // Claim its ordinary FIFO slot now. Only the upload waits for
                // asynchronous pages, so unrelated resources can still advance.
                selection.reservedHandle = reserve.handle;
                selection.reservationGateway = m_gateway;
                owner->second.publicationSource = pending.resource.Get();
                if (selection.state == VirtualGeometryMeshState::Streaming)
                    return false;
            }
        }
        if (status.code != RenderResourceStatusCode::Current)
        {
            m_trackedResources.erase(pending.assetId);
            pending.operation = RenderResourceContentOperation::Create;
            ++m_renderStats.gatewayRejections;
            return false;
        }
        if (pending.operation == RenderResourceContentOperation::Replace)
        {
            if (status.state == RenderResourcePublicState::Failed)
            {
                // Initial creation failed. This generation has no committed
                // content and can never accept Replace. Keep the new payload
                // through release backpressure, then reserve a fresh handle.
                ReleaseAsset(pending.assetId);
                if (!m_trackedResources.contains(pending.assetId))
                {
                    pending.operation = RenderResourceContentOperation::Create;
                    pending.deferredSource =
                        m_manager.GetCache().Get(pending.assetId.value) == pending.resource.Get()
                            ? DeferredCreateSource::Cache : DeferredCreateSource::Explicit;
                }
                ++m_renderStats.retryAttempts;
                return false;
            }
            if (status.state != RenderResourcePublicState::GPUReady ||
                status.replacementState !=
                    RenderResourceReplacementState::None)
            {
                return false;
            }
        }
        else if (status.state != RenderResourcePublicState::Reserved)
        {
            return status.state == RenderResourcePublicState::GPUReady;
        }

        const auto queued = std::find_if(
            m_pendingUploads.begin(),
            m_pendingUploads.end(),
            [handle = reserve.handle](const PendingUpload& upload)
            {
                return upload.handle == handle;
            });
        if (queued != m_pendingUploads.end() ||
            m_retainedRequests.find(reserve.handle) !=
                m_retainedRequests.end())
        {
            return true;
        }

        const uint64 sequence = m_nextRequestSequence++;
        const auto ordinary = [&]()
        {
            return RenderUploadRequestBuilder::Build(
                *pending.resource, reserve.handle, sequence,
                [this](AssetId assetId, RenderResourceKind kind)
                {
                    return ResolveDependency(assetId, kind);
                },
                pending.priority, pending.sourceRevision, pending.operation);
        };
        RenderUploadRequestBuildResult build;
        bool virtualUpload = false;
        std::optional<VirtualGeometryPageActivity> activity;
        if (IsVirtualGeometryCandidate(pending) &&
            m_virtualGeometry->state == VirtualGeometryMeshState::Ready)
        {
            auto& selection = *m_virtualGeometry;
            const auto* mesh = dynamic_cast<const MeshResource*>(pending.resource.Get());
            const auto* prepared = selection.stream.GetReady(selection.source);
            // The contract allocates one per-leaf counter to validate the
            // source mapping. Keep the stream's own arrays charged throughout.
            RenderWorkLease scratch;
            if (!mesh || !prepared || !ownsVirtualReservation)
                FallBackVirtualGeometry("Mesh creation lost its source or fresh reservation");
            else if (m_renderWorkBudget->TryAcquire(RenderWorkClass::Geometry,
                        {.decoded = prepared->leaves.size()}, scratch) != RenderBudgetResult::Accepted)
                FallBackVirtualGeometry("No decoded budget for virtual geometry validation");
            else
            {
                std::string diagnostic;
                build = RenderUploadRequestBuilder::BuildVirtualGeometry(
                    *mesh, reserve.handle, sequence, selection.stream, diagnostic,
                    pending.priority, pending.sourceRevision, pending.operation);
                if (!diagnostic.empty())
                    FallBackVirtualGeometry(diagnostic.c_str());
                else
                {
                    // BuildVirtualGeometry only succeeds after the V6 contract
                    // validates both owned suffix ranges and their LOD0 mapping.
                    const auto* payload = build.request
                        ? std::get_if<MeshUploadPayload>(&build.request->GetPayload()) : nullptr;
                    if (!payload || !payload->virtualGeometry ||
                        build.request->GetSchemaVersion() != RVX_RESOURCE_UPLOAD_REQUEST_SCHEMA_VERSION_V6 ||
                        build.request->GetOperation() != RenderResourceContentOperation::Create ||
                        build.request->GetSourceRevision() != selection.sourceRevision ||
                        build.request->GetAssetId() != selection.assetId ||
                        build.request->GetHandle() != reserve.handle ||
                        payload->virtualGeometry->streamGeneration != prepared->metadata.streamGeneration)
                    {
                        build.request.reset();
                        FallBackVirtualGeometry("Virtual geometry request did not own the selected suffix");
                    }
                    else
                    {
                        const auto& metadata = *payload->virtualGeometry;
                        activity = VirtualGeometryPageActivity{
                            selection.assetId, selection.sourceRevision, metadata.streamGeneration,
                            selection.epoch, metadata.meshIndex, metadata.firstPage, metadata.pageCount,
                            selection.waitTicks, true, selection.stream.GetPageStats()};
                        selection.copied = true;
                        virtualUpload = true;
                        selection.stream.Stop(); // Freeze stats before the stream and its leases are released.
                    }
                }
            }
        }
        if (!build.request)
            build = ordinary();
        if (build.code ==
            RenderUploadRequestBuildCode::DependencyUnavailable)
        {
            ++m_renderStats.retryAttempts;
            return false;
        }
        const auto failBuild = [&](const char* reason)
        {
            ++m_renderStats.buildFailures;
            // Whatever waits for this resource would otherwise wait without a hint.
            RVX_CORE_ERROR("Resource {} (kind {}) cannot be uploaded: build code {}, request code {}",
                           pending.assetId.value, static_cast<uint32>(pending.kind), static_cast<uint32>(build.code),
                           static_cast<uint32>(build.requestCode));
            if (pending.operation ==
                RenderResourceContentOperation::Replace)
            {
                ++m_renderStats.replacementFailures;
                FailModelTexturePublication(pending.publication, reason);
                return true;
            }
            const RenderReleaseResult release =
                m_gateway->RequestRelease(reserve.handle);
            if (release.code == RenderReleaseCode::Accepted)
                ++m_renderStats.releasesAccepted;
            if (release.code != RenderReleaseCode::ShuttingDown)
                m_trackedResources.erase(pending.assetId);
            return true;
        };
        if (build.code != RenderUploadRequestBuildCode::Built || !build.request)
            return failBuild("A streamed texture replacement request could not be built");

        // The builder owns a temporary copy until its exact derived size is
        // known. Only retained queue payloads are bounded here. A material
        // without bindings or dependencies has zero derived payload bytes.
        uint64 bytes = build.request->GetDerivedPayloadBytes();
        if (m_renderWorkBudget && bytes != 0)
        {
            RenderWorkLease lease;
            const RenderWorkClass kind = pending.kind == RenderResourceKind::Mesh
                ? RenderWorkClass::Geometry : RenderWorkClass::Texture;
            RenderBudgetResult admission =
                m_renderWorkBudget->TryAcquire(kind, {.queued = bytes}, lease);
            if (virtualUpload && admission != RenderBudgetResult::Accepted)
            {
                FallBackVirtualGeometry("Virtual geometry exceeds the available queued budget");
                virtualUpload = false;
                build.request.reset();
                build = ordinary();
                if (!build.request)
                    return failBuild("The ordinary mesh upload could not be rebuilt");
                bytes = build.request->GetDerivedPayloadBytes();
                admission = m_renderWorkBudget->TryAcquire(kind, {.queued = bytes}, lease);
            }
            if (admission == RenderBudgetResult::Busy)
            {
                // Keep the original CPU resource and reservation for retry,
                // dropping the temporary request before processing the next item.
                ++m_renderStats.uploadBudgetBusy;
                ++m_renderStats.retryAttempts;
                return false;
            }
            if (admission != RenderBudgetResult::Accepted)
            {
                if (admission == RenderBudgetResult::TooLarge)
                {
                    ++m_renderStats.uploadBudgetTooLarge;
                    if (pending.kind == RenderResourceKind::Texture &&
                        pending.operation == RenderResourceContentOperation::Create)
                        FailPendingTextureDependents(pending.assetId, pending.budgetEpoch);
                }
                return failBuild("A streamed texture payload was refused by the upload budget");
            }
            auto owner = std::make_shared<QueuedUploadOwner>();
            owner->lease = std::move(lease);
            owner->request = std::move(build.request);
            build.request = ResourceUploadRequestRef(owner, owner->request.get());
            ++m_renderStats.uploadBudgetAdmissions;
        }

        m_pendingUploads.push_back(PendingUpload{
            pending.assetId,
            pending.kind,
            reserve.handle,
            std::move(build.request),
            pending.priority,
            pending.fifoOrder,
            pending.budgetEpoch,
            pending.publication,
            virtualUpload ? pending.resource : ResourceHandle<IResource>{},
            pending.operation == RenderResourceContentOperation::Replace ? pending.resource.Get() : nullptr});
        if (pending.operation == RenderResourceContentOperation::Create)
        {
            const auto owner = m_trackedResources.find(pending.assetId);
            if (owner != m_trackedResources.end() && owner->second.handle == reserve.handle)
                owner->second.publicationSource = pending.resource.Get();
        }
        if (virtualUpload)
        {
            // A failed queued-budget admission may already have downgraded
            // to L0. Only publish once the actual retained request is queued.
            m_virtualGeometry->activityHandle = reserve.handle;
            m_virtualGeometry->activity = activity;
        }
        return true;
    }

    RenderResourceHandle ResourceSubsystem::ResolveDependency(
        AssetId assetId,
        RenderResourceKind kind) const
    {
        const auto tracked = m_trackedResources.find(assetId);
        if (tracked == m_trackedResources.end() ||
            tracked->second.retirement.IsValid() ||
            tracked->second.kind != kind)
        {
            return {};
        }
        const RenderResourceStatus status =
            m_gateway->QueryResourceStatus(tracked->second.handle);
        // Composite uploads are submitted only after their dependencies are
        // usable by Render. Enqueuing a material beside its texture uploads
        // would otherwise turn ordinary asynchronous ordering into a terminal
        // DependencyUnavailable failure on the Render Thread.
        return status.code == RenderResourceStatusCode::Current &&
                       status.state == RenderResourcePublicState::GPUReady
                   ? tracked->second.handle
                   : RenderResourceHandle{};
    }

    bool ResourceSubsystem::IsSupersededUnload(AssetId assetId, const IResource* source) const
    {
        const auto pending = std::find_if(m_pendingResources.begin(), m_pendingResources.end(),
            [assetId](const PendingResource& item) { return item.assetId == assetId; });
        if (pending != m_pendingResources.end())
            return pending->resource && pending->resource.Get() != source;

        const auto tracked = m_trackedResources.find(assetId);
        if (tracked == m_trackedResources.end())
            return false;
        const auto& owner = tracked->second;
        const IResource* current = owner.publicationSource;
        const auto retained = m_retainedRequests.find(owner.handle);
        if (retained != m_retainedRequests.end() && retained->second.assetId == assetId &&
            retained->second.replacementSource && m_gateway)
        {
            // BeforeUnload may precede the normal Tick drain. Consult only
            // this generation on the issuer, without consuming the request.
            const auto status = m_gateway->QueryResourceStatus(owner.handle);
            if (status.code == RenderResourceStatusCode::Current && IsTerminalStatus(status))
            {
                if (status.state == RenderResourcePublicState::GPUReady &&
                    status.failure == RenderResourceFailureCode::None)
                    current = retained->second.replacementSource;
            }
            else if (retained->second.replacementSource == source)
                return false;
        }

        if (!current || current == source)
            return false;
        return std::none_of(m_pendingUploads.begin(), m_pendingUploads.end(),
            [assetId, source](const PendingUpload& upload)
            {
                return upload.assetId == assetId && upload.replacementSource == source;
            });
    }

    void ResourceSubsystem::ReleaseAsset(AssetId assetId)
    {
        const auto tracked = m_trackedResources.find(assetId);
        if (tracked == m_trackedResources.end() || tracked->second.retirement.IsValid())
            return;
        if (m_gateway == nullptr)
        {
            m_trackedResources.erase(tracked);
            return;
        }

        const RenderReleaseResult release =
            m_gateway->RequestRelease(tracked->second.handle);
        if (release.code == RenderReleaseCode::Accepted)
        {
            ++m_renderStats.releasesAccepted;
            m_trackedResources.erase(tracked);
        }
        else if (release.code == RenderReleaseCode::AlreadyPending ||
                 release.code == RenderReleaseCode::StaleGeneration)
        {
            m_trackedResources.erase(tracked);
        }
        else
        {
            ++m_renderStats.gatewayRejections;
        }
    }

    void ResourceSubsystem::RemovePendingAsset(AssetId assetId, const IResource* unloaded)
    {
        if (m_virtualGeometry && m_virtualGeometry->assetId == assetId)
            FallBackVirtualGeometry("Selected mesh was unloaded");
        std::erase_if(m_pendingResources,
                      [assetId, unloaded](const PendingResource& pending)
                      {
                          return pending.assetId == assetId &&
                                 (!unloaded || pending.resource.Get() == unloaded);
                      });
        auto upload = m_pendingUploads.begin();
        while (upload != m_pendingUploads.end())
        {
            if (upload->assetId != assetId)
            {
                ++upload;
                continue;
            }
            if (upload->request)
            {
                m_localTerminalRequests.push_back(
                    std::move(upload->request));
            }
            upload = m_pendingUploads.erase(upload);
        }
    }

    RenderResourceKind ResourceSubsystem::ToRenderResourceKind(
        ResourceType type)
    {
        switch (type)
        {
            case ResourceType::Mesh: return RenderResourceKind::Mesh;
            case ResourceType::Texture: return RenderResourceKind::Texture;
            case ResourceType::Material: return RenderResourceKind::Material;
            default: return RenderResourceKind::Invalid;
        }
    }

    RenderUploadPriority ResourceSubsystem::GetUploadPriority(
        ResourceType type)
    {
        return type == ResourceType::Texture ? RenderUploadPriority::High
                                             : RenderUploadPriority::Normal;
    }
} // namespace RVX::Resource
