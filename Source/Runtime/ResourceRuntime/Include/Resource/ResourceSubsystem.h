#pragma once

/**
 * @file ResourceSubsystem.h
 * @brief Update-thread owner of CPU resources and immutable render uploads.
 */

#include "Core/Subsystem/EngineSubsystem.h"
#include "RenderContracts/IRenderResourceGateway.h"
#include "Resource/Cooked/VirtualGeometryMeshStream.h"
#include "Resource/ResourceDiagnosticsView.h"
#include "Resource/ResourceHandle.h"
#include "Resource/ResourceManager.h"
#include "Resource/ResourcePublicationView.h"
#include "Resource/ResourceRetirementLedger.h"
#include "Resource/Types/ModelResource.h"

#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace RVX
{
    class RenderWorkBudget;
}

namespace RVX::Resource
{
    /** Frozen page-stream counters for one successfully copied V6 Create.
     * No payload ownership, GPU submission or presentation is implied. */
    struct VirtualGeometryPageActivity
    {
        AssetId assetId{};
        uint64 sourceRevision = 0;
        uint64 streamGeneration = 0;
        uint64 epoch = 0;
        uint32 meshIndex = RVX_INVALID_INDEX;
        uint32 firstPage = RVX_INVALID_INDEX;
        uint32 pageCount = 0;
        uint32 waitTicks = 0;
        bool copied = false;
        VirtualGeometryPageStreamStats pages{};
        // Live query fields, never a prediction from the CPU source revision.
        RenderResourceHandle handle{};
        uint64 committedContentRevision = 0;
        // Actual gateway calls after the first attempt to enqueue this suffix.
        uint32 enqueueRetries = 0;
    };

    enum class RenderResourceResolveCode : uint8
    {
        Resolved = 0,
        NotFound = 1,
        KindMismatch = 2,
        StaleGeneration = 3
    };

    struct RenderResourceResolveResult
    {
        RenderResourceResolveCode code = RenderResourceResolveCode::NotFound;
        RenderResourceHandle handle{};
        RenderResourceStatus status{};
    };

    /** @brief Update-side resource-to-render publication diagnostics. */
    struct ResourceRenderStats
    {
        uint64 readyEvents = 0;
        uint64 reloadEvents = 0;
        uint64 unloadEvents = 0;
        uint64 reservations = 0;
        uint64 existingReservations = 0;
        uint64 enqueueAccepted = 0;
        uint64 queueFullByCount = 0;
        uint64 queueFullByBytes = 0;
        uint64 retryAttempts = 0;
        uint64 releasesAccepted = 0;
        uint64 terminalRequestsReclaimed = 0;
        uint64 replacementsQueued = 0;
        uint64 replacementsCoalesced = 0;
        uint64 replacementFailures = 0;
        uint64 buildFailures = 0;
        uint64 gatewayRejections = 0;
        uint64 wrongThreadMutations = 0;
        size_t pendingResourceCount = 0;
        size_t pendingUploadCount = 0;
        size_t retainedRequestCount = 0;
        uint64 uploadBudgetAdmissions = 0;
        uint64 uploadBudgetBusy = 0;
        uint64 uploadBudgetTooLarge = 0;
        uint64 uploadBudgetStale = 0;
        uint64 uploadQueueTooLarge = 0;
        uint64 uploadDependencyFailures = 0;
    };

    /** @brief Immutable evidence retained after ResourceSubsystem shutdown. */
    struct ResourceShutdownDiagnostics
    {
        bool available = false;
        ResourceDiagnosticsSnapshot beforeManagerShutdown{};
        ResourceDiagnosticsSnapshot afterManagerShutdown{};
        bool lifecycleCallbackDetached = false;
        bool managerStopped = false;
        bool clean = false;
    };

    enum class ModelTextureStreamingRenderCancellationState : uint8
    {
        Cancelled = 0,
        AwaitingRenderRetirement
    };

    /** @brief Cancellation result spanning stream CPU ownership and gateway handoff. */
    struct ModelTextureStreamingCancellationReport
    {
        ModelTextureStreamingCancellationResult stream;
        uint64 discardedPendingUploads = 0;
        uint64 discardedPendingReplacements = 0;
        uint64 acceptedRenderReplacements = 0;
        ModelTextureStreamingRenderCancellationState renderState =
            ModelTextureStreamingRenderCancellationState::Cancelled;
    };

    /**
     * @brief Sole update-thread producer for the render-resource gateway.
     */
    class ResourceSubsystem : public EngineSubsystem,
                              public IResourcePublicationView,
                              public IResourceDiagnosticsView
    {
    public:
        // =====================================================================
        // Construction and EngineSubsystem
        // =====================================================================
        ResourceSubsystem() = default;
        ~ResourceSubsystem() override = default;

        const char* GetName() const override { return "ResourceSubsystem"; }
        /** @brief Configure the manager before Engine initializes the subsystem. */
        [[nodiscard]] bool Configure(const ResourceManagerConfig& config);
        /** @brief Install the explicit runtime composition before initialization. */
        [[nodiscard]] bool SetRuntimeDependencies(
            ResourceManagerDependencies dependencies);
        [[nodiscard]] bool Configure(
            const ResourceManagerConfig& config,
            ResourceManagerDependencies dependencies);
        void Initialize() override;
        void Initialize(const ResourceManagerConfig& config);
        void Initialize(
            const ResourceManagerConfig& config,
            ResourceManagerDependencies dependencies);
        void Deinitialize() override;
        bool ShouldTick() const override { return true; }
        void Tick(float deltaTime) override;

        /**
         * @brief Inject Render's non-owning gateway during composition.
         * Use TrySetRenderResourceGateway for a checked replacement or detach.
         */
        void SetRenderResourceGateway(IRenderResourceGateway* gateway);

        /**
         * @brief Leave the current gateway in place on rejection.
         * Keep it alive until every reserved generation has been released
         * or superseded and all pending uploads and retirements have drained.
         * During shutdown only detachment is permitted.
         */
        [[nodiscard]] bool TrySetRenderResourceGateway(IRenderResourceGateway* gateway);

        /**
         * Configure the shared budget before the first render publication.
         * The constructing thread owns setup until the registered update
         * thread takes over. A null budget preserves unmetered operation.
         */
        [[nodiscard]] bool SetRenderWorkBudget(std::shared_ptr<RenderWorkBudget> budget);

        /** Update owner only, after initialization and before any render publication.
         * One static cooked mesh may opt in to a V6 Create. Ready describes CPU
         * assembly or the copied upload, never GPU residency or drawing. */
        [[nodiscard]] bool ConfigureVirtualGeometry(const VirtualGeometryStreamDesc& desc,
                                                    std::string& error);
        [[nodiscard]] VirtualGeometryMeshState GetVirtualGeometryState() const;
        [[nodiscard]] std::string GetVirtualGeometryDiagnostic() const;
        /** Update-thread CPU receipt. Remains available after normal request
         * reclamation only while this exact asset generation is current.
         * A nonzero committedContentRevision requires a current GPUReady
         * observation for handle. It does not establish a visible draw. */
        [[nodiscard]] std::optional<VirtualGeometryPageActivity> GetVirtualGeometryPageActivity() const;

        /** @brief Resolve the current generation. A new publication waiting for
         * an old handle to retire returns NotFound without exposing that handle. */
        RenderResourceResolveResult ResolveRenderResource(
            AssetId assetId,
            RenderResourceKind kind) const;

        /** @brief Update-thread lookup for drawing only. Returns an invalid
         * handle when the exact asset and kind have no usable GPU content.
         * Use ResolveRenderResource when publication details are required. */
        [[nodiscard]] RenderResourceHandle ResolveAvailableRenderHandle(
            AssetId assetId, RenderResourceKind kind) const noexcept;

        /**
         * @brief Read one exact Resource publication without mutating its state.
         *
         * This must be called by the update-owner thread. A different caller
         * receives ResourcePublicationQueryCode::WrongThread without a log or
         * state change.
         */
        [[nodiscard]] ResourcePublicationQueryResult QueryResourcePublication(
            ResourceId resourceId,
            ResourceType expectedType) const noexcept override;

        /**
         * @brief Read the complete Resource diagnostics snapshot by value.
         *
         * This observes update-owned manager and gateway-handoff state, so a
         * non-owner caller is rejected before any mutable container is read.
         */
        [[nodiscard]] ResourceDiagnosticsQueryResult
            QueryResourceDiagnostics() const override;

        /** @brief Publish or atomically replace a runtime-created GPU resource. */
        [[nodiscard]] bool PublishRenderResource(
            ResourceHandle<IResource> resource,
            RenderResourceContentOperation operation =
                RenderResourceContentOperation::Create);

        /**
         * @brief Seal new upload production while preserving mappings needed
         * by already accepted render frames until the terminal drain.
         */
        void BeginRenderShutdown();

        /** @brief Release retained request payloads after observing terminal state. */
        void DrainTerminalRenderRequests();

        /** @brief Enable CPU closure retirement after a successful, normal Render drain. */
        [[nodiscard]] bool ConfirmRenderBackendDrained() noexcept;

        /**
         * @brief Admit an exact ResourceManager closure result for GPU retirement.
         *
         * A later ResourceManager closure implementation must call this before
         * it removes the corresponding tracked render mappings.  The outcome
         * carries only CPU closure ownership; this subsystem snapshots the
         * current AssetId-to-RenderResourceHandle generations before it asks
         * Render to release anything.
         */
        [[nodiscard]] ResourceClosureRetirementSubmitResult
            SubmitClosureRetirement(
                const ResourceClosureRetirementOutcome& outcome);

        /** @brief Poll one exact closure through the narrow render gateway. */
        [[nodiscard]] ResourceClosureRetirementPollResult
            PollClosureRetirement(ResourceRetirementToken token);

        /** @brief Return a copy of an exact closure retirement receipt. */
        [[nodiscard]] std::optional<ResourceClosureRetirementReceipt>
            QueryClosureRetirement(ResourceRetirementToken token) const;

        /** @brief Discard a terminal receipt; stale or duplicate tokens reject. */
        [[nodiscard]] ResourceClosureRetirementAcknowledgeResult
            AcknowledgeClosureRetirement(ResourceRetirementToken token);

        /**
         * @brief Transfer one Scene consumer's exact CPU lease into closure retirement.
         *
         * A non-final consumer completes as shared without touching Render.
         * The final consumer remains queued until ResourceManager has produced
         * its exact removed/shared closure outcome and Render has retired the
         * captured generations.
         */
        [[nodiscard]] ResourceSceneClosureReleaseBeginResult
            BeginSceneAssetClosureRelease(AssetResidencyLease&& lease) noexcept;

        [[nodiscard]] std::optional<ResourceSceneClosureReleaseReceipt>
            QuerySceneAssetClosureRelease(
                ResourceSceneClosureReleaseToken token) const;

        [[nodiscard]] ResourceSceneClosureReleaseAcknowledgeResult
            AcknowledgeSceneAssetClosureRelease(
                ResourceSceneClosureReleaseToken token);

        /** @brief Explicitly fail outstanding receipts after a Render device-loss signal. */
        void NotifyRenderDeviceLost();

        /**
         * @brief Cancel a model stream before Scene teardown touches its actors.
         *
         * CPU decode/publication work is removed immediately. Requests already
         * accepted by the render gateway remain completion-owned and are
         * reported as AwaitingRenderRetirement rather than being unsafely
         * cancelled from the update thread.
         */
        [[nodiscard]] ModelTextureStreamingCancellationReport
            CancelModelTextureStreaming(ResourceHandle<ModelResource> model);

        /** @brief Re-arm a cancelled cached stream for a newly active Scene consumer. */
        [[nodiscard]] bool EnsureModelTextureStreaming(
            ResourceHandle<ModelResource> model);

        /**
         * @brief Begin a previously registered model texture stream.
         *
         * Registration and decode are deliberately separate. The Scene asset
         * coordinator may call this only after its minimum-resident fallback
         * revision has been consumed and presented by Render. ResourceSubsystem
         * does not infer that consumer-visible boundary from GPU resource
         * readiness alone.
         */
        [[nodiscard]] bool BeginModelTextureStreaming(
            ResourceHandle<ModelResource> model);

        /** @brief True while Render owns a cancelled model's accepted replacement. */
        [[nodiscard]] bool IsModelTextureStreamingRetirementPending(
            ResourceId modelId) const;

        /** @brief Transfer a CPU residency pin to the update-side retirement observer. */
        void RetainAssetResidencyUntilModelTextureRetirement(
            ResourceId modelId,
            AssetResidencyLease lease);

        /**
         * @brief True when an update-owned Scene asset coordinator may safely
         * cancel Scene state and transfer completion-owned residency leases.
         *
         * This intentionally uses ResourceSubsystem's resource-lifecycle
         * state, so direct subsystem validation remains supported without
         * relying on EngineSubsystem registration state.
         */
        [[nodiscard]] bool CanTeardownSceneAssets() const noexcept;

        ResourceRenderStats GetRenderResourceStats() const;
        [[nodiscard]] ResourceDiagnosticsSnapshot GetDiagnosticsSnapshot() const;
        [[nodiscard]] const ResourceShutdownDiagnostics&
            GetLastShutdownDiagnostics() const noexcept
        {
            return m_lastShutdownDiagnostics;
        }

        // =====================================================================
        // Resource Loading
        // =====================================================================
        template<typename T>
        ResourceHandle<T> Load(const std::string& path)
        {
            if (!RequireUpdateThread("Load"))
                return {};
            return m_manager.Load<T>(path);
        }

        template<typename T>
        ResourceHandle<T> Load(ResourceId id)
        {
            if (!RequireUpdateThread("Load"))
                return {};
            return m_manager.Load<T>(id);
        }

        /** @brief Retain an already-published loaded resource without initiating I/O. */
        template<typename T>
        [[nodiscard]] ResourceHandle<T> TryAcquireLoaded(ResourceId id)
        {
            return m_manager.TryAcquireLoaded<T>(id);
        }

        template<typename T>
        std::future<ResourceHandle<T>> LoadAsync(const std::string& path)
        {
            if (!RequireUpdateThread("LoadAsync"))
                return {};
            return m_manager.LoadAsync<T>(path);
        }

        /** @brief Begin a coalesced load without blocking the update thread. */
        template<typename T>
        ResourceLoadHandle<T> RequestAsync(
            const std::string& path,
            ResourceLoadOptions options = {})
        {
            if (!m_initialized || !RequireUpdateThread("RequestAsync"))
                return {};
            return m_manager.RequestAsync<T>(
                path,
                std::move(options));
        }

        /** @brief Begin a load with caller-supplied immutable loader state. */
        template<typename T>
        ResourceLoadHandle<T> RequestAsync(
            const std::string& path,
            ResourceLoadOptions options,
            ResourceLoadPreparationStateRef preparationState)
        {
            if (!m_initialized || !RequireUpdateThread("RequestAsync"))
                return {};
            return m_manager.RequestAsync<T>(
                path,
                std::move(options),
                std::move(preparationState));
        }

        template<typename T>
        void LoadAsync(const std::string& path,
                       std::function<void(ResourceHandle<T>)> callback)
        {
            if (!RequireUpdateThread("LoadAsync"))
                return;
            m_manager.LoadAsync<T>(path, std::move(callback));
        }

        bool IsLoaded(const std::string& path) const;
        bool IsLoaded(ResourceId id) const;
        void Unload(const std::string& path);
        void Unload(ResourceId id);
        void UnloadUnused();
        void EnableHotReload(bool enable);
        void OnResourceReloaded(
            std::function<void(ResourceId, IResource*)> callback);
        void SetCacheLimit(size_t bytes);
        void ClearCache();
        ResourceManager::Stats GetStats() const;
        ResourceManager& GetManager();
        const ResourceManager& GetManager() const;

    private:
        std::optional<ResourceManagerDependencies> m_dependencies;
        ResourceManager m_manager;
        // =====================================================================
        // Update-side State
        // =====================================================================
        // A delayed create can still be pending after the old GPU generation
        // retires. Only cache-backed requests require a publication check.
        enum class DeferredCreateSource : uint8
        {
            None,
            Cache,
            Explicit
        };

        struct PendingResource
        {
            AssetId assetId{};
            RenderResourceKind kind = RenderResourceKind::Invalid;
            ResourceHandle<IResource> resource;
            RenderUploadPriority priority = RenderUploadPriority::Normal;
            uint64 fifoOrder = 0;
            uint64 sourceRevision = 0;
            RenderResourceContentOperation operation =
                RenderResourceContentOperation::Create;
            DeferredCreateSource deferredSource = DeferredCreateSource::None;
            uint64 budgetEpoch = 0;
            ModelTexturePublication publication{};
        };

        struct PendingUpload
        {
            AssetId assetId{};
            RenderResourceKind kind = RenderResourceKind::Invalid;
            RenderResourceHandle handle{};
            ResourceUploadRequestRef request{};
            RenderUploadPriority priority = RenderUploadPriority::Normal;
            uint64 fifoOrder = 0;
            uint64 budgetEpoch = 0;
            ModelTexturePublication publication{};
            // Retained only until the gateway admits V6 or refuses its extra bytes.
            ResourceHandle<IResource> virtualSource{};
            // Identity only. A rejected replacement must not displace the live source.
            const IResource* replacementSource = nullptr;
            // Count actual retries after the initial attempt, not update ticks.
            uint32 virtualEnqueueRetries = 0;
            bool virtualEnqueueDeferred = false;
        };

        struct TrackedResource
        {
            RenderResourceKind kind = RenderResourceKind::Invalid;
            RenderResourceHandle handle{};
            ResourceRetirementToken retirement{};
            uint64 publicationEpoch = 0;
            uint64 publicationRequestId = 0;
            // Identity only. The CPU owner and unload event retain the object.
            const IResource* publicationSource = nullptr;
        };

        struct RetainedRequest
        {
            AssetId assetId{};
            RenderResourceHandle handle{};
            ResourceUploadRequestRef request{};
            const IResource* replacementSource = nullptr;
        };

        // =====================================================================
        // Internal Methods
        // =====================================================================
        struct VirtualGeometrySelection
        {
            VirtualGeometryMeshStream stream;
            CookedMeshSourceIdentity source{};
            AssetId assetId{};
            uint64 epoch = 0;
            uint64 sourceRevision = 0;
            uint32 waitTicks = 0;
            uint32 maxEnqueueRetries = 0;
            // Owned only by this gateway, source revision and budget epoch.
            RenderResourceHandle reservedHandle{};
            IRenderResourceGateway* reservationGateway = nullptr;
            bool copied = false;
            std::optional<VirtualGeometryPageActivity> activity;
            RenderResourceHandle activityHandle{};
            uint64 committedRevision = 0;
            VirtualGeometryMeshState state = VirtualGeometryMeshState::Closed;
            std::string diagnostic;
        };

        void PumpVirtualGeometry();
        void FallBackVirtualGeometry(const char* reason);
        [[nodiscard]] bool IsVirtualGeometryCandidate(const PendingResource& pending) const;
        bool IsOnUpdateThread() const;
        bool RequireUpdateThread(const char* operation);
        void HandleLifecycleEvent(const ResourceLifecycleEvent& event);
        void QueueReadyResource(
            const ResourceLifecycleEvent& event,
            RenderResourceContentOperation operation);
        [[nodiscard]] bool QueueRenderResourceTree(
            ResourceHandle<IResource> resource,
            RenderResourceContentOperation operation,
            bool publishedRoot = false);
        void ProcessPendingResources();
        void ProcessPendingUploads();
        void FailPendingTextureDependents(AssetId texture, uint64 budgetEpoch);
        void ProcessModelTextureStreaming();
        void TrackModelTextureStreaming(
            ResourceHandle<ModelResource> model);
        void FailModelTexturePublication(
            const ModelTexturePublication& publication,
            const std::string& reason);
        void RetireModelTextureStreamingRequest(
            const RenderResourceHandle& handle);
        bool TryBuildPendingResource(PendingResource& pending);
        RenderResourceHandle ResolveDependency(AssetId assetId,
                                               RenderResourceKind kind) const;
        [[nodiscard]] bool GatewayResourcesReleased() const;
        [[nodiscard]] bool IsSupersededUnload(AssetId assetId, const IResource* source) const;
        void ReleaseAsset(AssetId assetId);
        void RemovePendingAsset(AssetId assetId, const IResource* unloaded = nullptr);
        [[nodiscard]] ResourceClosureRetirementAdmission
            AdmitClosureRetirement(
                const ResourceClosureRetirementOutcome& outcome);
        void PollClosureRetirements();
        /**
         * @brief Discard only terminal Scene receipts during subsystem shutdown.
         *
         * Runtime callers keep terminal evidence until they explicitly
         * acknowledge it. Shutdown is the one ownership boundary where no
         * caller can observe the receipt again, so terminal ledger and Scene
         * tombstones must be drained before ResourceManager tears down its
         * residency control.
         */
        void DrainTerminalSceneClosureReleasesForShutdown();
        bool CompleteRetirement(const ResourceClosureRetirementReceipt& receipt);
        void UpdateSceneClosureReleaseFromAdmission(
            const ResourceClosureRetirementOutcome& outcome,
            const ResourceClosureRetirementAdmission& admission);
        static RenderResourceKind ToRenderResourceKind(ResourceType type);
        static RenderUploadPriority GetUploadPriority(ResourceType type);

        // =====================================================================
        // Members
        // =====================================================================
        ResourceManagerConfig m_config{};
        IRenderResourceGateway* m_gateway = nullptr;
        std::thread::id m_updateThreadId{};
        // Query admission is synchronized independently from the update-owned
        // resource maps so a tooling thread can be rejected safely while the
        // subsystem enters or leaves its owner-thread lifetime.
        mutable std::mutex m_publicationViewMutex;
        std::thread::id m_publicationViewOwner = std::this_thread::get_id();
        bool m_publicationViewAvailable = false;
        std::shared_ptr<RenderWorkBudget> m_renderWorkBudget;
        std::unique_ptr<VirtualGeometrySelection> m_virtualGeometry;
        bool m_renderPublicationStarted = false;
        bool m_initialized = false;
        bool m_renderShuttingDown = false;
        bool m_renderBackendDrained = false;
        uint64 m_nextRequestSequence = 1;
        uint64 m_nextFifoOrder = 1;
        uint64 m_nextSourceRevision = 1;

        std::vector<PendingResource> m_pendingResources{};
        std::vector<PendingUpload> m_pendingUploads{};
        std::unordered_map<AssetId, TrackedResource, AssetIdHash>
            m_trackedResources{};
        std::unordered_map<RenderResourceHandle,
                           RetainedRequest,
                           RenderResourceHandleHash>
            m_retainedRequests{};
        // One generation per slot, including releases no longer in the asset lookup.
        // Only a gateway change needs to query this set.
        std::unordered_map<uint32, uint32> m_gatewayGenerations{};
        std::vector<ResourceUploadRequestRef> m_localTerminalRequests{};
        std::vector<ResourceHandle<ModelResource>> m_streamingModels{};
        std::unordered_map<ResourceId,
                           std::unordered_set<RenderResourceHandle,
                                              RenderResourceHandleHash>>
            m_pendingModelTextureRetirements{};
        std::unordered_map<ResourceId, std::vector<AssetResidencyLease>>
            m_retainedModelTextureLeases{};

        struct SceneClosureReleaseEntry
        {
            ResourceSceneClosureReleaseReceipt receipt{};
            ResourceManager::SceneReactivation reactivation{};
            bool renderAcknowledged = false;
            // A failed manager consumption never drops the original lease.
            // This preserves CPU residency and a retryable value-owned proof.
            AssetResidencyLease retainedLease{};
        };
        uint64 m_nextSceneClosureReleaseToken = 1;
        std::vector<SceneClosureReleaseEntry> m_sceneClosureReleases{};
        std::vector<ResourceRetirementToken> m_activeClosureRetirements{};
        ResourceRetirementLedger m_retirementLedger{};
        ResourceRenderStats m_renderStats{};
        ResourceShutdownDiagnostics m_lastShutdownDiagnostics{};
    };
} // namespace RVX::Resource

namespace RVX
{
    using Resource::RenderResourceResolveCode;
    using Resource::RenderResourceResolveResult;
    using Resource::IResourcePublicationView;
    using Resource::IResourceDiagnosticsView;
    using Resource::ResourceDiagnosticsQueryCode;
    using Resource::ResourceDiagnosticsQueryResult;
    using Resource::ResourcePublicationQueryCode;
    using Resource::ResourcePublicationQueryResult;
    using Resource::ResourceRenderStats;
    using Resource::ResourceShutdownDiagnostics;
    using Resource::ModelTextureStreamingCancellationReport;
    using Resource::ModelTextureStreamingRenderCancellationState;
    using Resource::ResourceSubsystem;
} // namespace RVX
