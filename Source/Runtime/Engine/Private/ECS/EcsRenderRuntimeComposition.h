#pragma once

/**
 * @file EcsRenderRuntimeComposition.h
 * @brief Engine-global owner for the pure ECS frozen-scene render path.
 */

#include "Core/Types.h"
#include "EcsRenderFramePipeline.h"
#include "Render/RenderDiagnostics.h"
#include "Render/RenderRuntimeTypes.h"
#include "RenderContracts/RenderFrameTypes.h"
#include "HAL/Window/NativeSurface.h"
#include "Scene/ECS/FrozenSceneSnapshot.h"
#include "ShaderContracts/ShaderProgramProvider.h"

#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace RVX
{
    class RenderSubsystem;
    class WindowSubsystem;

    namespace Resource
    {
        class ResourceSubsystem;
    }

    /** @brief Exact value evidence for the latest reliable ECS frame accepted by Render. */
    struct EcsRenderAcceptedFrameEvidence
    {
        ECS::SceneRuntimeId sceneRuntimeId;
        uint64 frozenSnapshotRevision = 0;
        uint64 targetRenderSceneRevision = 0;
        uint64 carryingFrameSequence = 0;
        ECS::EntityHandle selectedCamera = ECS::EntityHandle::Invalid();
        uint64 selectedCameraCutRevision = 0;
        EcsFrozenSceneBridgeResult bridge{};
        RenderExtractionDiagnostics extraction{};

        [[nodiscard]] bool IsValid() const noexcept
        {
            return sceneRuntimeId.IsValid() && frozenSnapshotRevision != 0 &&
                   targetRenderSceneRevision != 0 && carryingFrameSequence != 0 &&
                   selectedCamera.IsValid() &&
                   bridge.code == EcsFrozenSceneBridgeCode::Complete &&
                   extraction.complete;
        }
    };

    /** @brief Engine-facing value diagnostics for the isolated ECS render owner. */
    struct EcsRenderRuntimeCompositionStats
    {
        uint64 publicationAttempts = 0;
        uint64 publicationAccepted = 0;
        uint64 publicationSceneOnly = 0;
        uint64 publicationRejected = 0;
        uint64 completedProgressRejected = 0;
        uint64 resizeRequests = 0;
        uint64 worldRevision = 0;
        uint64 temporalEpoch = 1;
        uint64 temporalResetCount = 0;
        uint64 lastAttemptedSequence = 0;
        uint64 lastAcknowledgedCaptureRequestId = 0;
        uint64 pendingCaptureFrameSequence = 0;
        uint64 pendingTemporalFrameSequence = 0;
        uint64 surfaceGeneration = 0;
        uint64 shutdownStopAttempts = 0;
        uint64 shutdownStopFailures = 0;
        uint64 terminalDrainAttempts = 0;
        EcsRenderFramePipelineCode lastPipelineCode =
            EcsRenderFramePipelineCode::BridgeFailed;
        EcsSceneRenderPublicationProgress completedProgress{};
        RenderResizeResult lastResizeResult{};
        RenderShutdownResult lastShutdownResult{};
        /** Never inferred from attempts, rejected candidates, or scene-only publication. */
        std::optional<EcsRenderAcceptedFrameEvidence> lastAcceptedFrame;
        /** Exact receipt of the latest scene-only transport disposition, if any. */
        std::optional<EcsRenderFramePublicationReceipt> lastSceneUpdatePublication;
        bool prepared = false;
        bool renderConfigured = false;
        bool acceptingPublications = true;
        bool shutdownBlockedByOutstandingProofs = false;
        bool shutdownComplete = false;
    };

    /** Capture identity for publication acknowledgement. Pixel storage stays in Render. */
    struct EcsRenderCaptureProgress
    {
        RenderFrameCaptureResultCode code = RenderFrameCaptureResultCode::None;
        uint64 requestId = 0;
        uint64 frameSequence = 0;
    };

    /**
     * @brief Narrow subsystem seam needed by the ECS render owner.
     *
     * No World, Scene, Actor, legacy extractor, or retirement object may cross
     * this boundary.  Every frame path is a frozen snapshot plus immutable
     * render packets owned by EcsRenderFramePipeline.
     */
    class IEcsRenderRuntimeCompositionServices
    {
    public:
        virtual ~IEcsRenderRuntimeCompositionServices() = default;

        /** Called only when an explicit cross-owner budget was requested. */
        [[nodiscard]] virtual bool InjectRenderWorkBudget(std::shared_ptr<RenderWorkBudget>)
        {
            return false;
        }
        virtual void InjectRenderResourceGateway() = 0;
        [[nodiscard]] virtual bool IsWindowInitialized() const noexcept = 0;
        [[nodiscard]] virtual HAL::NativeSurfaceDesc CaptureRenderSurface() = 0;
        virtual void ReleaseGraphicsContextFromUpdateThread() = 0;
        virtual void ConfigureRender(const RenderRuntimeConfig& config,
                                     const HAL::NativeSurfaceDesc& surface) = 0;
        [[nodiscard]] virtual bool IsRenderReady() const noexcept = 0;
        [[nodiscard]] virtual IEcsRenderFrameTransport& GetFrameTransport() noexcept = 0;
        [[nodiscard]] virtual EcsSceneRenderPublicationProgress
        ReadCompletedProgress() const noexcept = 0;
        /** @brief Latest exact terminal capture value observed from Render. */
        [[nodiscard]] virtual EcsRenderCaptureProgress
        ReadCaptureProgress() const noexcept = 0;
        [[nodiscard]] virtual RenderResourceHandle ResolveRenderAsset(
            AssetId assetId,
            RenderResourceKind kind) const noexcept = 0;
        [[nodiscard]] virtual RenderResizeResult RequestResize(
            const HAL::NativeSurfaceDesc& surface) = 0;
        /** @brief Request a native resize; Window owns the resulting generation. */
        [[nodiscard]] virtual bool RequestWindowResize(uint32 width,
                                                        uint32 height) = 0;
        virtual void BeginResourceShutdown() = 0;
        [[nodiscard]] virtual RenderShutdownResult StopRender() = 0;
        virtual void DrainTerminalRenderRequests(bool deviceLost = false) = 0;
        [[nodiscard]] virtual bool ConfirmResourceBackendDrained() noexcept = 0;
    };

    /**
     * @brief One Engine-global composition that publishes only frozen ECS snapshots.
     *
     * Per-world composition owns all Scene mutation and retirement progress. It
     * drains its own work before normal Render stop. A global shutdown with
     * unavailable presentation can close Render first, then let the same
     * World coordinators consume exact terminal-backend retirement proof.
     */
    class EcsRenderRuntimeComposition final : public NonMovable
    {
    public:
        EcsRenderRuntimeComposition(
            RenderRuntimeConfig config,
            RenderFrameSettings initialSettings,
            std::unique_ptr<IEcsRenderRuntimeCompositionServices> services);
        ~EcsRenderRuntimeComposition();

        [[nodiscard]] bool PrepareBeforeSubsystemInitialization();
        void BeforeRenderSubsystemInitialize();

        /**
         * @brief Poll Render completion then publish the active immutable snapshot.
         * @return A terminal pipeline result when a snapshot was attempted;
         *         nullopt for no active snapshot, a stopped owner, or an
         *         unavailable renderer.
         */
        [[nodiscard]] std::optional<EcsRenderFramePipelineResult> Tick(
            const SceneECS::FrozenSceneSnapshot* activeSnapshot,
            float32 deltaTime,
            float64 absoluteTime,
            uint64 simulationTick,
            float64 simulationSeconds,
            uint32 deterministicSeed,
            IFramePublicationGate* gate = nullptr);

        /** @brief Observe Render completion even after BeginShutdown sealed publication. */
        [[nodiscard]] bool PollCompletedProgress();

        [[nodiscard]] uint64 RequestTemporalReset() noexcept;
        [[nodiscard]] bool SetFrameSettings(const RenderFrameSettings& settings) noexcept;
        [[nodiscard]] const RenderFrameSettings& GetFrameSettings() const noexcept
        {
            return m_settings;
        }
        [[nodiscard]] bool QueueCapture(const RenderFrameCaptureRequest& request) noexcept;
        [[nodiscard]] bool RequestSurfaceResize(uint32 width, uint32 height);

        /** Seal new publication.  Safe Render stop still waits for exact proofs. */
        void BeginShutdown() noexcept;
        /** @brief True only after publication is sealed and all ECS proofs are acknowledged. */
        [[nodiscard]] bool CanStop() const noexcept;
        [[nodiscard]] bool HasOutstandingProofs() const noexcept;
        /**
         * @brief Execute ordered Resource -> Render -> terminal-drain shutdown.
         * @return False without side effects while ECS proof ownership remains.
         */
        [[nodiscard]] bool TryShutdown();
        /** @brief A suspended or lost native surface prevents further publication. */
        [[nodiscard]] bool IsPresentationSurfaceUnavailable() const;
        [[nodiscard]] bool TryDrainUnavailablePresentation();
        [[nodiscard]] bool IsRenderDeviceLost() const noexcept;
        [[nodiscard]] bool TryDrainDeviceLostRender();

        [[nodiscard]] EcsRenderFramePipeline& GetPipeline() noexcept
        {
            return *m_pipeline;
        }
        [[nodiscard]] const EcsRenderFramePipeline& GetPipeline() const noexcept
        {
            return *m_pipeline;
        }
        [[nodiscard]] const EcsRenderRuntimeCompositionStats& GetStats() const noexcept
        {
            return m_stats;
        }

    private:
        struct CameraFingerprint
        {
            ECS::SceneRuntimeId sceneRuntimeId;
            ECS::EntityHandle entity = ECS::EntityHandle::Invalid();
            uint64 cutRevision = 0;

            bool operator==(const CameraFingerprint&) const = default;
        };

        [[nodiscard]] static bool IsCaptureRequestValid(
            const RenderFrameCaptureRequest& request) noexcept;
        [[nodiscard]] static bool IsTerminalShutdown(
            RenderShutdownCode code) noexcept;
        [[nodiscard]] static bool IsTerminalCapture(
            RenderFrameCaptureResultCode code) noexcept;
        [[nodiscard]] static RenderResourceHandle ResolveAsset(
            void* context,
            AssetId assetId,
            RenderResourceKind kind) noexcept;
        [[nodiscard]] RHIBackendType ResolveBackend() const noexcept;
        [[nodiscard]] std::optional<CameraFingerprint> GetActiveCamera(
            const SceneECS::FrozenSceneSnapshot& snapshot) const noexcept;
        void ObserveSnapshotIdentity(const SceneECS::FrozenSceneSnapshot& snapshot) noexcept;
        [[nodiscard]] bool ObserveWindowSurface();
        void ObservePresentedOneShotValues() noexcept;
        void RecordAcceptedOneShotValues(
            const EcsRenderFramePipelineResult& result,
            uint64 inputTemporalEpoch,
            uint64 inputCaptureId);
        void RecordReliablePublicationEvidence(
            const SceneECS::FrozenSceneSnapshot& snapshot,
            const EcsRenderFramePipelineResult& result) noexcept;

        RenderRuntimeConfig m_config{};
        RenderFrameSettings m_settings{};
        RenderFrameCaptureRequest m_pendingCapture{};
        struct CaptureFrameRange
        {
            uint64 first = 0;
            uint64 last = 0;
        };
        std::vector<CaptureFrameRange> m_pendingCaptureFrames;
        std::unique_ptr<IEcsRenderRuntimeCompositionServices> m_services;
        std::unique_ptr<EcsRenderFramePipeline> m_pipeline;
        HAL::NativeSurfaceDesc m_surface{};
        EcsRenderRuntimeCompositionStats m_stats{};
        std::optional<CameraFingerprint> m_activeCamera;
        ECS::SceneRuntimeId m_activeSceneRuntimeId;
        uint64 m_nextFrameSequence = 1;
        /** Stable identity of this composition's primary output family. */
        uint64 m_viewFamilyId = 0;
        uint64 m_configurationRevision = 1;
        uint64 m_formatRevision = 1;
        uint64 m_temporalEpoch = 1;
        uint64 m_pendingTemporalFrameSequence = 0;
        uint64 m_pendingTemporalEpoch = 0;
        bool m_temporalResetPending = false;
        bool m_prepared = false;
        bool m_renderConfigured = false;
        bool m_acceptingPublications = true;
        bool m_shutdownRequested = false;
        bool m_resourceShutdownBegun = false;
        bool m_shutdownComplete = false;
    };

    [[nodiscard]] std::unique_ptr<IEcsRenderRuntimeCompositionServices>
    CreateEngineEcsRenderRuntimeCompositionServices(
        Resource::ResourceSubsystem& resources,
        RenderSubsystem& render,
        WindowSubsystem& window,
        ShaderProgramProviderFactory shaderProgramProviderFactory,
        std::function<bool()> stopRender);
} // namespace RVX
