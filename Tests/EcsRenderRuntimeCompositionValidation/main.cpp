#include "EcsRenderRuntimeComposition.h"

#include "Core/Log.h"
#include "Engine/FramePublicationGate.h"
#include "Render/RenderSubsystem.h"
#include "RenderContracts/IRenderResourceGateway.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace
{
using namespace RVX;
using namespace RVX::HAL;
using namespace RVX::SceneECS;
using namespace RVX::ResourceSceneAdapters;

// A gateway implementing only the original full-status interface must keep
// the same public availability rules as extraction.
class StatusOnlyGateway final : public IRenderResourceGateway
{
public:
    RenderResourceStatus status{};
    mutable uint32 queries = 0;
    mutable RenderResourceHandle queried{};

    RenderResourceReserveResult ReserveResource(AssetId, RenderResourceKind) noexcept override
    {
        return {};
    }
    RenderUploadEnqueueResult TryEnqueueUpload(const ResourceUploadRequestRef&) noexcept override
    {
        return {};
    }
    RenderReleaseResult RequestRelease(RenderResourceHandle) noexcept override
    {
        return {};
    }
    RenderResourceStatus QueryResourceStatus(RenderResourceHandle handle) const noexcept override
    {
        ++queries;
        queried = handle;
        return status;
    }
};

class FakeTransport final : public IEcsRenderFrameTransport
{
public:
    EcsRenderFrameTransportDisposition disposition =
        EcsRenderFrameTransportDisposition::Accepted;
    EcsSceneRenderPublicationProgress progress{};
    uint32 publishCount = 0;
    RenderFrameHeaderV5 lastHeader{};
    bool lastTemporalReset = false;
    RenderFrameCaptureRequest lastCaptureRequest{};

    EcsRenderFrameTransportReceipt TryPublish(
        EcsRenderFrameTransportCandidate candidate) noexcept override
    {
        ++publishCount;
        if (candidate.frameV5 != nullptr)
        {
            lastHeader = candidate.frameV5->GetHeader();
            lastTemporalReset = candidate.frameV5->GetSettings().temporal.resetHistory;
            lastCaptureRequest = candidate.frameV5->GetCaptureRequest();
        }
        return {
            .disposition = candidate.IsStructurallyValid()
                               ? disposition
                               : EcsRenderFrameTransportDisposition::NotAccepted,
            .candidateIdentity = candidate.candidateIdentity,
            .sourceSceneRuntimeId = candidate.sourceSceneRuntimeId,
            .sourceSnapshotRevision = candidate.sourceSnapshotRevision,
            .targetRenderSceneRevision = candidate.targetRenderSceneRevision,
            .frameSequence = candidate.frameSequence,
            .completedProgress = progress,
        };
    }
};

class FakeServices final : public IEcsRenderRuntimeCompositionServices
{
public:
    bool windowInitialized = true;
    bool renderReady = true;
    bool assetsReady = true;
    uint32 injectedGatewayCount = 0;
    bool acceptWorkBudget = true;
    std::shared_ptr<RenderWorkBudget> workBudget;
    uint32 configureCount = 0;
    EcsSceneRenderPublicationProgress completedProgress{};
    NativeSurfaceDesc surface{
        .platform = NativeSurfacePlatform::Win32,
        .nativeWindow = 1,
        .width = 640,
        .height = 480,
        .generation = 1,
    };
    RenderResizeResult resizeResult{
        .code = RenderResizeCode::Accepted,
        .generation = 2,
    };
    bool windowResizeAccepted = true;
    uint32 windowResizeRequestCount = 0;
    uint32 renderResizeRequestCount = 0;
    NativeSurfaceDesc lastRenderResizeSurface{};
    FakeTransport transport;
    RenderShutdownResult stopResult{.code = RenderShutdownCode::Completed};
    RenderFrameCaptureResult captureResult{};
    std::vector<std::string> shutdownOrder;

    bool InjectRenderWorkBudget(std::shared_ptr<RenderWorkBudget> budget) override
    {
        EXPECT_EQ(injectedGatewayCount, 0u);
        if (!acceptWorkBudget)
            return false;
        workBudget = std::move(budget);
        return true;
    }
    void InjectRenderResourceGateway() override { ++injectedGatewayCount; }
    bool IsWindowInitialized() const noexcept override { return windowInitialized; }
    NativeSurfaceDesc CaptureRenderSurface() override { return surface; }
    void ReleaseGraphicsContextFromUpdateThread() override {}
    void ConfigureRender(const RenderRuntimeConfig& config,
                         const NativeSurfaceDesc&) override
    {
        EXPECT_EQ(static_cast<bool>(workBudget), config.workBudget.has_value());
        if (workBudget)
            EXPECT_EQ(workBudget->GetSnapshot().limits, config.workBudget.value());
        ++configureCount;
    }
    bool IsRenderReady() const noexcept override { return renderReady; }
    IEcsRenderFrameTransport& GetFrameTransport() noexcept override { return transport; }
    EcsSceneRenderPublicationProgress ReadCompletedProgress() const noexcept override
    {
        return completedProgress;
    }
    EcsRenderCaptureProgress ReadCaptureProgress() const noexcept override
    {
        return {captureResult.code, captureResult.requestId, captureResult.frameSequence};
    }
    RenderResourceHandle ResolveRenderAsset(AssetId assetId,
                                            RenderResourceKind) const noexcept override
    {
        return assetsReady && assetId.value != 0
                   ? RenderResourceHandle{static_cast<uint32>(assetId.value), 1}
                   : RenderResourceHandle{};
    }
    RenderResizeResult RequestResize(const NativeSurfaceDesc& value) override
    {
        ++renderResizeRequestCount;
        lastRenderResizeSurface = value;
        return resizeResult;
    }
    bool RequestWindowResize(uint32 width, uint32 height) override
    {
        ++windowResizeRequestCount;
        if (!windowResizeAccepted)
        {
            return false;
        }
        surface.width = width;
        surface.height = height;
        ++surface.generation;
        return true;
    }
    void BeginResourceShutdown() override { shutdownOrder.emplace_back("resource"); }
    RenderShutdownResult StopRender() override
    {
        shutdownOrder.emplace_back("render");
        return stopResult;
    }
    void DrainTerminalRenderRequests(bool deviceLost) override
    {
        shutdownOrder.emplace_back(deviceLost ? "lost-drain" : "drain");
    }
    bool ConfirmResourceBackendDrained() noexcept override
    {
        resourceBackendDrained = allowResourceBackendDrain;
        return resourceBackendDrained;
    }

    bool allowResourceBackendDrain = true;
    bool resourceBackendDrained = false;
};

FrozenSceneObjectId Id(ECS::SceneRuntimeId runtime,
                       ECS::EntityHandle entity,
                       FrozenSceneObjectType type,
                       uint32 slot = 0)
{
    return MakeFrozenSceneObjectId(runtime, entity, type, slot);
}

FrozenSceneSnapshot MakeSnapshot(ECS::SceneRuntimeId runtime,
                                 uint64 revision,
                                 uint64 cutRevision,
                                 bool includeMesh = true)
{
    FrozenSceneSnapshot snapshot;
    snapshot.sceneRuntimeId = runtime;
    snapshot.revision = revision;
    snapshot.structuralJournalSequence = revision;
    snapshot.renderWorldTransformWriteVersion = revision;

    const ECS::EntityHandle cameraEntity = ECS::EntityHandle::Create(1, 1);
    FrozenSceneCamera camera;
    camera.id = Id(runtime, cameraEntity, FrozenSceneObjectType::Camera);
    camera.source.nearPlane = 0.1f;
    camera.source.farPlane = 100.0f;
    camera.source.aspectRatio = 1.0f;
    camera.source.normalizedViewport = {0.0f, 0.0f, 1.0f, 1.0f};
    camera.source.cutRevision = cutRevision;
    snapshot.cameras.push_back(camera);
    snapshot.selectedCamera = camera.id;

    if (includeMesh)
    {
        const ECS::EntityHandle meshEntity = ECS::EntityHandle::Create(11, 1);
        FrozenSceneMesh mesh;
        mesh.id = Id(runtime, meshEntity, FrozenSceneObjectType::Mesh);
        mesh.sourceEntity = meshEntity;
        mesh.source.meshAssetId = {.value = 101};
        mesh.source.submeshCount = 1;
        mesh.visibility.visible = true;
        mesh.visibilityWriteVersion = revision;
        mesh.bounds.extents = {1.0f, 1.0f, 1.0f};
        mesh.transformSourceRevision = revision;
        mesh.previousSimulationSourceRevision = revision;
        mesh.materialSlotsSource.count = 1;
        mesh.materialSlotsSource.values[0].materialAssetId = {.value = 201};
        mesh.materialSlots.push_back({
            .id = Id(runtime, meshEntity, FrozenSceneObjectType::MaterialSlot),
            .source = mesh.materialSlotsSource.values[0],
        });
        snapshot.meshes.push_back(std::move(mesh));
    }
    return snapshot;
}

std::unique_ptr<EcsRenderRuntimeComposition> MakeComposition(FakeServices*& outServices)
{
    auto services = std::make_unique<FakeServices>();
    outServices = services.get();
    RenderRuntimeConfig config;
    config.backendType = RHIBackendType::DX12;
    return std::make_unique<EcsRenderRuntimeComposition>(
        config, RenderFrameSettings{}, std::move(services));
}

void Prepare(EcsRenderRuntimeComposition& composition)
{
    ASSERT_TRUE(composition.PrepareBeforeSubsystemInitialization());
    composition.BeforeRenderSubsystemInitialize();
}

class TestEffectFrameClock
{
public:
    [[nodiscard]] std::optional<EcsRenderFramePipelineResult> Tick(
        EcsRenderRuntimeComposition& composition,
        const FrozenSceneSnapshot* snapshot,
        float32 deltaTime,
        float64 absoluteTime)
    {
        const EffectFrameTime effectTime{
            .simulationTick = m_tick,
            .fixedDeltaSeconds = deltaTime,
            .simulationSeconds = m_seconds,
            .deterministicSeed = DeterministicSeed,
        };
        auto result = composition.Tick(snapshot,
                                       deltaTime,
                                       absoluteTime,
                                       effectTime.simulationTick,
                                       effectTime.simulationSeconds,
                                       effectTime.deterministicSeed);
        ++m_tick;
        m_seconds += static_cast<float64>(deltaTime);
        return result;
    }

    static constexpr uint32 DeterministicSeed = 0x52565845u;

private:
    uint64 m_tick = 0;
    float64 m_seconds = 0.0;
};
} // namespace

TEST(EcsRenderRuntimeCompositionValidation,
     AvailabilityRequiresCurrentGenerationAndPublicGpuReadyState)
{
    StatusOnlyGateway gateway;
    const IRenderResourceGateway& api = gateway;
    const RenderResourceHandle handle{7, 3};
    static_assert(noexcept(api.IsAvailableForRendering(handle)));
    gateway.status.code = RenderResourceStatusCode::Current;
    gateway.status.state = RenderResourcePublicState::GPUReady;
    EXPECT_FALSE(api.IsAvailableForRendering({0, 3}));
    EXPECT_FALSE(api.IsAvailableForRendering({7, 0}));
    EXPECT_EQ(gateway.queries, 0u);
    EXPECT_TRUE(api.IsAvailableForRendering(handle));
    EXPECT_EQ(gateway.queried, handle);
    EXPECT_EQ(gateway.queries, 1u);

    // Replacement activity and a failed replacement leave old contents usable.
    gateway.status.replacementState = RenderResourceReplacementState::Queued;
    EXPECT_TRUE(api.IsAvailableForRendering(handle));
    gateway.status.replacementState = RenderResourceReplacementState::Uploading;
    EXPECT_TRUE(api.IsAvailableForRendering(handle));
    gateway.status.replacementState = RenderResourceReplacementState::None;
    gateway.status.failure = RenderResourceFailureCode::ResourceCreationFailed;
    EXPECT_TRUE(api.IsAvailableForRendering(handle));
    gateway.status.code = RenderResourceStatusCode::StaleGeneration;
    EXPECT_FALSE(api.IsAvailableForRendering(handle));
    gateway.status.code = RenderResourceStatusCode::InvalidHandle;
    EXPECT_FALSE(api.IsAvailableForRendering(handle));
    gateway.status.code = RenderResourceStatusCode::Current;
    for (const auto state : {RenderResourcePublicState::Reserved, RenderResourcePublicState::UploadQueued,
                             RenderResourcePublicState::Uploading, RenderResourcePublicState::Evicting,
                             RenderResourcePublicState::Released, RenderResourcePublicState::Failed,
                             RenderResourcePublicState::ReplacementQueued, RenderResourcePublicState::Replacing})
    {
        gateway.status.state = state;
        EXPECT_FALSE(api.IsAvailableForRendering(handle));
    }

    RenderSubsystem unconfigured;
    EXPECT_FALSE(unconfigured.IsAvailableForRendering(handle));
    EXPECT_EQ(unconfigured.QueryResourceStatus(handle).code, RenderResourceStatusCode::InvalidHandle);
}

TEST(EcsRenderRuntimeCompositionValidation,
     PublicationDiagnosticsDoNotRequireGlobalLogger)
{
    ASSERT_FALSE(Log::GetCoreLogger());
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    TestEffectFrameClock effectClock;
    Prepare(*composition);

    EXPECT_FALSE(effectClock.Tick(*composition, nullptr, 1.0f / 60.0f, 1.0f));
    services->renderReady = false;
    const FrozenSceneSnapshot snapshot = MakeSnapshot(ECS::SceneRuntimeId{1001}, 1, 1);
    EXPECT_FALSE(effectClock.Tick(*composition, &snapshot, 1.0f / 60.0f, 2.0f));
    EXPECT_EQ(services->transport.publishCount, 0U);
    EXPECT_TRUE(composition->TryShutdown());
}

TEST(EcsRenderRuntimeCompositionValidation,
     OptionalWorkBudgetPrecedesGatewayAndSurvivesWindowInitialization)
{
    auto owner = std::make_unique<FakeServices>();
    auto* services = owner.get();
    RenderRuntimeConfig config;
    config.backendType = RHIBackendType::DX12;
    config.workBudget = RenderWorkBudgetLimits{.decoded = 17, .device = 23};
    EcsRenderRuntimeComposition composition(config, RenderFrameSettings{}, std::move(owner));
    services->acceptWorkBudget = false;
    EXPECT_FALSE(composition.PrepareBeforeSubsystemInitialization());
    EXPECT_EQ(services->injectedGatewayCount, 0u);
    EXPECT_FALSE(services->workBudget);
    services->acceptWorkBudget = true;
    ASSERT_TRUE(composition.PrepareBeforeSubsystemInitialization());
    ASSERT_TRUE(services->workBudget);
    const auto budget = services->workBudget;
    RenderWorkLease lease;
    ASSERT_EQ(budget->TryAcquire(RenderWorkClass::Texture, {.decoded = 17}, lease),
              RenderBudgetResult::Accepted);
    EXPECT_FALSE(composition.PrepareBeforeSubsystemInitialization());
    composition.BeforeRenderSubsystemInitialize();
    EXPECT_EQ(services->configureCount, 1u);
    EXPECT_EQ(services->workBudget.get(), budget.get());
    EXPECT_EQ(budget->GetSnapshot().used.decoded, 17u);
    lease.Reset();
    EXPECT_TRUE(composition.TryShutdown());
}

TEST(EcsRenderRuntimeCompositionValidation,
     PreparesBeforeWindowButCapturesOnlyAtTheRenderInitializationHook)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    services->windowInitialized = false;
    EXPECT_TRUE(composition->PrepareBeforeSubsystemInitialization());
    EXPECT_EQ(services->injectedGatewayCount, 1U);
    EXPECT_EQ(services->configureCount, 0U);
    EXPECT_THROW(composition->BeforeRenderSubsystemInitialize(), std::runtime_error);

    services->windowInitialized = true;
    composition->BeforeRenderSubsystemInitialize();
    EXPECT_EQ(services->configureCount, 1U);
    EXPECT_EQ(composition->GetStats().surfaceGeneration, 1U);
    EXPECT_TRUE(composition->TryShutdown());
}

TEST(EcsRenderRuntimeCompositionValidation,
     ConfiguresOnlyEcsPipelineAndFailsClosedForUnavailableAssets)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    TestEffectFrameClock effectClock;
    Prepare(*composition);
    ASSERT_EQ(services->injectedGatewayCount, 1U);
    ASSERT_EQ(services->configureCount, 1U);

    const FrozenSceneSnapshot snapshot = MakeSnapshot(ECS::SceneRuntimeId{1001}, 1, 1);
    services->assetsReady = false;
    const auto missing = effectClock.Tick(*composition, &snapshot, 1.0f / 60.0f, 1.0f);
    ASSERT_TRUE(missing.has_value());
    EXPECT_EQ(missing->code, EcsRenderFramePipelineCode::ExtractionFailed);
    EXPECT_EQ(missing->extractionCode,
              EcsFrameExtractionResultCode::RequiredAssetUnresolved);
    EXPECT_EQ(services->transport.publishCount, 0U);

    services->assetsReady = true;
    services->transport.progress = {.appliedRenderSceneRevision = 1,
                                    .presentedFrameSequence = 1};
    const auto published = effectClock.Tick(*composition, &snapshot, 1.0f / 60.0f, 2.0f);
    ASSERT_TRUE(published.has_value());
    EXPECT_EQ(published->code, EcsRenderFramePipelineCode::Published);
    EXPECT_EQ(services->transport.publishCount, 1U);
    EXPECT_EQ(services->transport.lastHeader.simulationTick, 1U);
    EXPECT_FLOAT_EQ(services->transport.lastHeader.effectFixedDeltaSeconds,
                    1.0f / 60.0f);
    EXPECT_DOUBLE_EQ(services->transport.lastHeader.effectSimulationSeconds,
                     static_cast<float64>(1.0f / 60.0f));
    EXPECT_EQ(services->transport.lastHeader.deterministicSeed,
              TestEffectFrameClock::DeterministicSeed);
    EXPECT_EQ(composition->GetStats().publicationAccepted, 1U);
    EXPECT_TRUE(composition->TryShutdown());
}

TEST(EcsRenderRuntimeCompositionValidation, CaptureQueuedAfterExtractionWaitsForNextPacket)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    Prepare(*composition);
    struct Gate final : IFramePublicationGate
    {
        EcsRenderRuntimeComposition* owner = nullptr;
        bool BeforePublish(uint64) noexcept override
        {
            return owner->QueueCapture({.requestId = 91, .kind = RenderFrameCaptureKind::Color,
                                        .width = 64, .height = 64});
        }
    } gate;
    gate.owner = composition.get();
    const auto first = MakeSnapshot(ECS::SceneRuntimeId{1002}, 1, 1);
    const auto result = composition->Tick(&first, 0.01f, 1.0, 0, 0.0,
                                          TestEffectFrameClock::DeterministicSeed, &gate);
    ASSERT_TRUE(result && result->IsPublished());
    EXPECT_EQ(services->transport.lastCaptureRequest.requestId, 0u);
    EXPECT_EQ(composition->GetStats().pendingCaptureFrameSequence, 0u);
    const auto second = MakeSnapshot(ECS::SceneRuntimeId{1002}, 2, 1);
    const auto next = composition->Tick(&second, 0.01f, 1.01, 1, 0.01,
                                       TestEffectFrameClock::DeterministicSeed);
    ASSERT_TRUE(next && next->IsPublished());
    EXPECT_EQ(services->transport.lastCaptureRequest.requestId, 91u);
    EXPECT_EQ(composition->GetStats().pendingCaptureFrameSequence,
              services->transport.lastHeader.sequence);
    services->captureResult = {.code = RenderFrameCaptureResultCode::Completed,
        .requestId = 91, .frameSequence = services->transport.lastHeader.sequence,
        .kind = RenderFrameCaptureKind::Color, .width = 64, .height = 64};
    services->completedProgress = {.appliedRenderSceneRevision = 1,
                                   .presentedFrameSequence = services->transport.lastHeader.sequence};
    EXPECT_TRUE(composition->PollCompletedProgress());
    EXPECT_EQ(composition->GetStats().lastAcknowledgedCaptureRequestId, 91u);
    EXPECT_TRUE(composition->TryShutdown());
}

TEST(EcsRenderRuntimeCompositionValidation,
     CameraWorldAndOneShotValuesProduceExactTemporalBoundaries)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    TestEffectFrameClock effectClock;
    Prepare(*composition);
    services->transport.progress = {.appliedRenderSceneRevision = 1,
                                    .presentedFrameSequence = 0};

    FrozenSceneSnapshot first = MakeSnapshot(ECS::SceneRuntimeId{1002}, 1, 1);
    const auto firstResult = effectClock.Tick(*composition, &first, 0.01f, 1.0f);
    ASSERT_TRUE(firstResult.has_value());
    ASSERT_EQ(firstResult->code, EcsRenderFramePipelineCode::Published);
    EXPECT_EQ(composition->GetStats().worldRevision, 1U);
    EXPECT_EQ(composition->GetStats().temporalEpoch, 2U);
    EXPECT_TRUE(services->transport.lastHeader.explicitDiscontinuity);
    services->completedProgress = services->transport.progress;

    const RenderFrameCaptureRequest capture{
        .requestId = 17,
        .kind = RenderFrameCaptureKind::Color,
        .width = 64,
        .height = 64,
    };
    ASSERT_TRUE(composition->QueueCapture(capture));
    services->transport.disposition =
        EcsRenderFrameTransportDisposition::SceneUpdateAcceptedWithoutFrame;
    services->transport.progress = {.appliedRenderSceneRevision = 2,
                                    .presentedFrameSequence = 1};
    FrozenSceneSnapshot cut = MakeSnapshot(ECS::SceneRuntimeId{1002}, 2, 2);
    cut.meshes.front().worldTransform[3].x += 1.0f;
    const auto cutResult = effectClock.Tick(*composition, &cut, 0.01f, 2.0f);
    ASSERT_TRUE(cutResult.has_value());
    ASSERT_EQ(cutResult->code,
              EcsRenderFramePipelineCode::SceneUpdatePublishedWithoutFrame);
    EXPECT_EQ(composition->GetStats().lastAcknowledgedCaptureRequestId, 0U);
    EXPECT_EQ(composition->GetStats().temporalEpoch, 3U);
    services->completedProgress = services->transport.progress;

    services->transport.disposition = EcsRenderFrameTransportDisposition::Accepted;
    services->transport.progress = {.appliedRenderSceneRevision = 3,
                                    .presentedFrameSequence = 3};
    FrozenSceneSnapshot accepted = MakeSnapshot(ECS::SceneRuntimeId{1002}, 3, 2);
    const auto acceptedResult =
        effectClock.Tick(*composition, &accepted, 0.01f, 3.0f);
    ASSERT_TRUE(acceptedResult.has_value());
    ASSERT_EQ(acceptedResult->code, EcsRenderFramePipelineCode::Published);
    EXPECT_EQ(composition->GetStats().lastAcknowledgedCaptureRequestId, 0U);
    services->completedProgress = services->transport.progress;
    services->captureResult = {
        .code = RenderFrameCaptureResultCode::Completed,
        .requestId = 17,
        .frameSequence = services->transport.lastHeader.sequence,
        .kind = RenderFrameCaptureKind::Color,
        .width = 64,
        .height = 64,
    };
    EXPECT_FALSE(effectClock.Tick(*composition, nullptr, 0.01f, 3.5f).has_value());
    EXPECT_EQ(composition->GetStats().lastAcknowledgedCaptureRequestId, 17U);

    ASSERT_TRUE(composition->RequestSurfaceResize(800, 600));
    services->surface.nativeWindow = 2;
    EXPECT_EQ(services->windowResizeRequestCount, 1U);
    EXPECT_EQ(composition->GetStats().surfaceGeneration, 1U);
    EXPECT_EQ(composition->GetStats().temporalEpoch, 3U);

    services->transport.progress = {.appliedRenderSceneRevision = 4,
                                    .presentedFrameSequence = 4};
    FrozenSceneSnapshot swapped = MakeSnapshot(ECS::SceneRuntimeId{1003}, 1, 2);
    const auto swappedResult =
        effectClock.Tick(*composition, &swapped, 0.01f, 4.0f);
    ASSERT_TRUE(swappedResult.has_value());
    ASSERT_EQ(swappedResult->code, EcsRenderFramePipelineCode::Published);
    EXPECT_EQ(services->renderResizeRequestCount, 1U);
    EXPECT_EQ(services->lastRenderResizeSurface.generation, 2U);
    EXPECT_EQ(services->lastRenderResizeSurface.width, 800U);
    EXPECT_EQ(services->lastRenderResizeSurface.height, 600U);
    EXPECT_EQ(services->lastRenderResizeSurface.nativeWindow, 2U);
    EXPECT_EQ(composition->GetStats().surfaceGeneration, 2U);
    EXPECT_EQ(composition->GetStats().worldRevision, 2U);
    EXPECT_EQ(composition->GetStats().temporalEpoch, 5U);
    EXPECT_TRUE(composition->TryShutdown());
}

TEST(EcsRenderRuntimeCompositionValidation, ContentScaleRequiresItsOwnSurfaceGeneration)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    TestEffectFrameClock effectClock;
    Prepare(*composition);
    const ECS::SceneRuntimeId runtime{1049};
    const auto initial = services->surface;
    FrozenSceneSnapshot snapshot = MakeSnapshot(runtime, 1, 1);
    services->surface.contentScale = 1.5f;
    EXPECT_FALSE(effectClock.Tick(*composition, &snapshot, 0.01f, 1.0f).has_value());
    EXPECT_EQ(services->renderResizeRequestCount, 0u);
    EXPECT_EQ(composition->GetStats().surfaceGeneration, initial.generation);
    ++services->surface.generation;
    services->transport.progress = {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 1};
    const auto frame = effectClock.Tick(*composition, &snapshot, 0.01f, 2.0f);
    ASSERT_TRUE(frame.has_value());
    EXPECT_EQ(services->renderResizeRequestCount, 1u);
    EXPECT_EQ(services->lastRenderResizeSurface.width, initial.width);
    EXPECT_EQ(services->lastRenderResizeSurface.height, initial.height);
    EXPECT_EQ(services->lastRenderResizeSurface.contentScale, 1.5f);
    EXPECT_EQ(services->lastRenderResizeSurface.generation, 2u);
    EXPECT_EQ(composition->GetStats().surfaceGeneration, 2u);
    services->completedProgress = services->transport.progress;
    EXPECT_TRUE(composition->TryShutdown());
}

TEST(EcsRenderRuntimeCompositionValidation,
     CompletedProgressAndExactProofsGateOrderedShutdown)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    TestEffectFrameClock effectClock;
    Prepare(*composition);
    services->transport.progress = {.appliedRenderSceneRevision = 1,
                                    .presentedFrameSequence = 0};
    const ECS::SceneRuntimeId runtime{1004};
    FrozenSceneSnapshot first = MakeSnapshot(runtime, 1, 1);
    const auto firstResult = effectClock.Tick(*composition, &first, 0.01f, 1.0f);
    ASSERT_TRUE(firstResult.has_value());
    ASSERT_EQ(firstResult->code, EcsRenderFramePipelineCode::Published);
    services->completedProgress = services->transport.progress;

    IEcsSceneAssetRetirementProofGateway& proof =
        composition->GetPipeline().GetAssetRetirementProofGateway();
    const EcsSceneAssetRetirementBeginReceipt begin = proof.BeginRetirement({
        .sceneRuntimeId = runtime,
        .rootEntity = ECS::EntityHandle::Create(11, 1),
        .members = {ECS::EntityHandle::Create(11, 1)},
    });
    ASSERT_TRUE(begin.IsAccepted());

    services->transport.progress = {.appliedRenderSceneRevision = 2,
                                    .presentedFrameSequence = 0};
    FrozenSceneSnapshot removed = MakeSnapshot(runtime, 2, 1, false);
    const auto removedResult =
        effectClock.Tick(*composition, &removed, 0.01f, 2.0f);
    ASSERT_TRUE(removedResult.has_value());
    ASSERT_EQ(removedResult->code, EcsRenderFramePipelineCode::Published);
    EXPECT_EQ(proof.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::AppliedNotPresented);

    // Frame 2 can be replaced. Publish frame 3 with the entity still absent
    // before observing its presentation. Progress alone cannot prove a frame.
    services->completedProgress = services->transport.progress;
    FrozenSceneSnapshot successor = MakeSnapshot(runtime, 3, 1, false);
    const auto successorResult = effectClock.Tick(*composition, &successor, 0.01f, 2.5f);
    ASSERT_TRUE(successorResult.has_value());
    ASSERT_EQ(successorResult->code, EcsRenderFramePipelineCode::Published);
    ASSERT_EQ(services->transport.lastHeader.sequence, 3u);
    EXPECT_EQ(proof.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::AppliedNotPresented);
    services->completedProgress = {.appliedRenderSceneRevision = 3,
                                   .presentedFrameSequence = 3};
    EXPECT_FALSE(effectClock.Tick(*composition, nullptr, 0.01f, 3.0f).has_value());
    EXPECT_EQ(proof.QueryRetirementProof(begin.token).presentedFrameSequence, 3u);
    EXPECT_EQ(composition->GetStats().completedProgress.presentedFrameSequence, 3U);
    services->completedProgress = {.appliedRenderSceneRevision = 2,
                                   .presentedFrameSequence = 2};
    EXPECT_FALSE(effectClock.Tick(*composition, nullptr, 0.01f, 4.0f).has_value());
    EXPECT_EQ(composition->GetStats().completedProgressRejected, 1U);

    composition->BeginShutdown();
    EXPECT_TRUE(composition->HasOutstandingProofs());
    EXPECT_FALSE(composition->CanStop());
    EXPECT_FALSE(composition->TryShutdown());
    EXPECT_TRUE(services->shutdownOrder.empty());

    services->completedProgress = {.appliedRenderSceneRevision = 2,
                                   .presentedFrameSequence = 2};
    EXPECT_FALSE(effectClock.Tick(*composition, nullptr, 0.01f, 2.5f).has_value());
    EXPECT_EQ(proof.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::Presented);
    EXPECT_TRUE(composition->HasOutstandingProofs());

    ASSERT_TRUE(proof.AcknowledgeRetirementProof(begin.token));
    EXPECT_FALSE(composition->HasOutstandingProofs());
    EXPECT_TRUE(composition->CanStop());
    EXPECT_TRUE(composition->TryShutdown());
    EXPECT_EQ(services->shutdownOrder,
              (std::vector<std::string>{"resource", "render", "drain"}));
}

TEST(EcsRenderRuntimeCompositionValidation,
     ConsecutiveCapturesConsumeOnlyTheCompletedCarryingPresentation)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    TestEffectFrameClock clock;
    Prepare(*composition);
    RenderFrameCaptureRequest request{
        .requestId = 41, .kind = RenderFrameCaptureKind::Color, .width = 64, .height = 64};
    ASSERT_TRUE(composition->QueueCapture(request));
    ++request.requestId;
    EXPECT_FALSE(composition->QueueCapture(request));
    const ECS::SceneRuntimeId runtime{1062};
    services->transport.progress = {.appliedRenderSceneRevision = 1, .presentedFrameSequence = 0};
    FrozenSceneSnapshot first = MakeSnapshot(runtime, 1, 1);
    const auto frame = clock.Tick(*composition, &first, 0.01f, 1.0f);
    ASSERT_TRUE(frame);
    ASSERT_EQ(frame->code, EcsRenderFramePipelineCode::Published);
    const auto sequence = services->transport.lastHeader.sequence;
    ASSERT_EQ(services->transport.lastCaptureRequest.requestId, 41U);
    services->completedProgress = services->transport.progress;
    services->captureResult = {.code = RenderFrameCaptureResultCode::Completed,
        .requestId = 41, .frameSequence = sequence, .kind = RenderFrameCaptureKind::Color,
        .width = 64, .height = 64};
    EXPECT_FALSE(composition->QueueCapture(request));
    services->completedProgress.presentedFrameSequence = sequence;
    services->captureResult.requestId = 40;
    EXPECT_FALSE(composition->QueueCapture(request));
    services->captureResult.requestId = 41;
    services->captureResult.frameSequence = sequence + 1;
    EXPECT_FALSE(composition->QueueCapture(request));
    services->captureResult.frameSequence = sequence;
    ASSERT_TRUE(composition->QueueCapture(request));
    EXPECT_EQ(composition->GetStats().lastAcknowledgedCaptureRequestId, 41U);
    EXPECT_EQ(services->transport.lastHeader.sequence, sequence);
    EXPECT_FALSE(composition->QueueCapture(request));
    services->transport.progress = {.appliedRenderSceneRevision = 2, .presentedFrameSequence = sequence};
    FrozenSceneSnapshot second = MakeSnapshot(runtime, 2, 1);
    const auto next = clock.Tick(*composition, &second, 0.01f, 2.0f);
    ASSERT_TRUE(next);
    EXPECT_EQ(next->code, EcsRenderFramePipelineCode::Published);
    EXPECT_EQ(services->transport.lastHeader.sequence, sequence + 1);
    EXPECT_EQ(services->transport.lastCaptureRequest.requestId, 42U);
    services->captureResult.requestId = 42;
    services->captureResult.frameSequence = sequence + 1;
    services->completedProgress = {.appliedRenderSceneRevision = 2, .presentedFrameSequence = sequence + 1};
    ASSERT_TRUE(composition->PollCompletedProgress());
    EXPECT_EQ(composition->GetStats().lastAcknowledgedCaptureRequestId, 42U);
    EXPECT_FALSE(composition->QueueCapture(request));
    EXPECT_TRUE(composition->TryShutdown());
}

TEST(EcsRenderRuntimeCompositionValidation,
     EarlierPresentedFrameAcknowledgesCaptureAndTemporalReset)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    TestEffectFrameClock effectClock;
    Prepare(*composition);
    ASSERT_TRUE(composition->QueueCapture({
        .requestId = 22,
        .kind = RenderFrameCaptureKind::Color,
        .width = 64,
        .height = 64,
    }));

    const ECS::SceneRuntimeId runtime{1005};
    services->transport.progress = {.appliedRenderSceneRevision = 1,
                                    .presentedFrameSequence = 0};
    FrozenSceneSnapshot first = MakeSnapshot(runtime, 1, 1);
    const auto firstResult = effectClock.Tick(*composition, &first, 0.01f, 1.0f);
    ASSERT_TRUE(firstResult.has_value());
    ASSERT_EQ(firstResult->code, EcsRenderFramePipelineCode::Published);
    const uint64 firstCaptureSequence = services->transport.lastHeader.sequence;
    EXPECT_TRUE(services->transport.lastTemporalReset);
    EXPECT_EQ(services->transport.lastCaptureRequest.requestId, 22U);

    services->completedProgress = services->transport.progress;
    services->transport.progress = {.appliedRenderSceneRevision = 2,
                                    .presentedFrameSequence = 0};
    FrozenSceneSnapshot replacement = MakeSnapshot(runtime, 2, 1);
    const auto replacementResult =
        effectClock.Tick(*composition, &replacement, 0.01f, 2.0f);
    ASSERT_TRUE(replacementResult.has_value());
    ASSERT_EQ(replacementResult->code, EcsRenderFramePipelineCode::Published);
    const uint64 carryingCaptureSequence = services->transport.lastHeader.sequence;
    EXPECT_GT(carryingCaptureSequence, firstCaptureSequence);
    EXPECT_TRUE(services->transport.lastTemporalReset);
    EXPECT_EQ(composition->GetStats().pendingCaptureFrameSequence,
              carryingCaptureSequence);
    EXPECT_EQ(composition->GetStats().pendingTemporalFrameSequence,
              firstCaptureSequence);

    services->completedProgress = {.appliedRenderSceneRevision = 2,
                                   .presentedFrameSequence = 0};
    services->captureResult = {
        .code = RenderFrameCaptureResultCode::Completed,
        .requestId = 22,
        .frameSequence = firstCaptureSequence,
        .kind = RenderFrameCaptureKind::Color,
        .width = 64,
        .height = 64,
    };
    EXPECT_FALSE(effectClock.Tick(*composition, nullptr, 0.01f, 2.5f).has_value());
    EXPECT_EQ(composition->GetStats().lastAcknowledgedCaptureRequestId, 0U);
    EXPECT_NE(composition->GetStats().pendingTemporalFrameSequence, 0U);

    services->completedProgress.presentedFrameSequence = firstCaptureSequence;
    EXPECT_FALSE(effectClock.Tick(*composition, nullptr, 0.01f, 2.75f).has_value());
    EXPECT_EQ(composition->GetStats().lastAcknowledgedCaptureRequestId, 22U);
    EXPECT_EQ(composition->GetStats().pendingCaptureFrameSequence, 0U);
    EXPECT_EQ(composition->GetStats().pendingTemporalFrameSequence, 0U);

    services->transport.progress = {.appliedRenderSceneRevision = 3,
                                    .presentedFrameSequence = firstCaptureSequence};
    FrozenSceneSnapshot afterPresentation = MakeSnapshot(runtime, 3, 1);
    const auto afterPresentationResult =
        effectClock.Tick(*composition, &afterPresentation, 0.01f, 4.0f);
    ASSERT_TRUE(afterPresentationResult.has_value());
    ASSERT_EQ(afterPresentationResult->code,
              EcsRenderFramePipelineCode::Published);
    EXPECT_FALSE(services->transport.lastTemporalReset);
    EXPECT_EQ(services->transport.lastCaptureRequest.requestId, 0U);
    EXPECT_TRUE(composition->TryShutdown());
}

TEST(EcsRenderRuntimeCompositionValidation,
     UnpresentedCaptureAcknowledgesOnlyAnAcceptedFrameCarryingItsRequest)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    TestEffectFrameClock effectClock;
    Prepare(*composition);

    const ECS::SceneRuntimeId runtime{1007};
    FrozenSceneSnapshot initial = MakeSnapshot(runtime, 1, 1);
    const auto initialResult = effectClock.Tick(*composition, &initial, 0.01f, 1.0f);
    ASSERT_TRUE(initialResult.has_value());
    ASSERT_EQ(initialResult->code, EcsRenderFramePipelineCode::Published);
    const uint64 beforeCapture = services->transport.lastHeader.sequence;

    ASSERT_TRUE(composition->QueueCapture({
        .requestId = 31,
        .kind = RenderFrameCaptureKind::Color,
        .width = 64,
        .height = 64,
    }));
    FrozenSceneSnapshot first = MakeSnapshot(runtime, 2, 1);
    const auto firstResult = effectClock.Tick(*composition, &first, 0.01f, 2.0f);
    ASSERT_TRUE(firstResult.has_value());
    ASSERT_EQ(firstResult->code, EcsRenderFramePipelineCode::Published);
    const uint64 firstCarrying = services->transport.lastHeader.sequence;

    services->transport.disposition = EcsRenderFrameTransportDisposition::NotAccepted;
    FrozenSceneSnapshot rejected = MakeSnapshot(runtime, 3, 1);
    const auto rejectedResult = effectClock.Tick(*composition, &rejected, 0.01f, 3.0f);
    ASSERT_TRUE(rejectedResult.has_value());
    ASSERT_EQ(rejectedResult->code, EcsRenderFramePipelineCode::TransportNotAccepted);
    const uint64 notCarrying = services->transport.lastHeader.sequence;

    services->transport.disposition = EcsRenderFrameTransportDisposition::Accepted;
    FrozenSceneSnapshot latest = MakeSnapshot(runtime, 4, 1);
    const auto latestResult = effectClock.Tick(*composition, &latest, 0.01f, 4.0f);
    ASSERT_TRUE(latestResult.has_value());
    ASSERT_EQ(latestResult->code, EcsRenderFramePipelineCode::Published);
    const uint64 latestCarrying = services->transport.lastHeader.sequence;
    ASSERT_LT(beforeCapture, firstCarrying);
    ASSERT_LT(firstCarrying, notCarrying);
    ASSERT_LT(notCarrying, latestCarrying);

    services->captureResult.code = RenderFrameCaptureResultCode::NotPresented;
    services->captureResult.requestId = 31;
    const uint64 foreignSequences[] = {0, beforeCapture, notCarrying, latestCarrying + 1};
    for (const uint64 foreignSequence : foreignSequences)
    {
        services->captureResult.frameSequence = foreignSequence;
        ASSERT_TRUE(composition->PollCompletedProgress());
        EXPECT_EQ(composition->GetStats().lastAcknowledgedCaptureRequestId, 0U);
    }
    services->captureResult.frameSequence = firstCarrying;
    services->captureResult.requestId = 32;
    ASSERT_TRUE(composition->PollCompletedProgress());
    EXPECT_EQ(composition->GetStats().lastAcknowledgedCaptureRequestId, 0U);

    services->captureResult.requestId = 31;
    ASSERT_TRUE(composition->PollCompletedProgress());
    EXPECT_EQ(composition->GetStats().lastAcknowledgedCaptureRequestId, 31U);
    EXPECT_EQ(composition->GetStats().pendingCaptureFrameSequence, 0U);
    EXPECT_EQ(composition->GetStats().completedProgress.presentedFrameSequence, 0U);
    EXPECT_TRUE(composition->TryShutdown());
}

TEST(EcsRenderRuntimeCompositionValidation,
     ReliableAcceptedEvidenceIgnoresRejectedAndSceneOnlyCandidates)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    TestEffectFrameClock effectClock;
    Prepare(*composition);

    const ECS::SceneRuntimeId firstRuntime{1006};
    services->transport.progress = {.appliedRenderSceneRevision = 1,
                                    .presentedFrameSequence = 1};
    FrozenSceneSnapshot first = MakeSnapshot(firstRuntime, 1, 7);
    const auto firstResult = effectClock.Tick(*composition, &first, 0.01f, 1.0f);
    ASSERT_TRUE(firstResult.has_value());
    ASSERT_EQ(firstResult->code, EcsRenderFramePipelineCode::Published);
    ASSERT_TRUE(composition->GetStats().lastAcceptedFrame.has_value());
    const EcsRenderAcceptedFrameEvidence firstEvidence =
        *composition->GetStats().lastAcceptedFrame;
    EXPECT_TRUE(firstEvidence.IsValid());
    EXPECT_EQ(firstEvidence.sceneRuntimeId, firstRuntime);
    EXPECT_EQ(firstEvidence.frozenSnapshotRevision, 1U);
    EXPECT_EQ(firstEvidence.targetRenderSceneRevision, 1U);
    EXPECT_EQ(firstEvidence.carryingFrameSequence, 1U);
    EXPECT_EQ(firstEvidence.selectedCamera, ECS::EntityHandle::Create(1, 1));
    EXPECT_EQ(firstEvidence.selectedCameraCutRevision, 7U);
    EXPECT_EQ(firstEvidence.bridge.primitiveCount, 1U);
    EXPECT_EQ(firstEvidence.bridge.materialBindingCount, 1U);
    EXPECT_EQ(firstEvidence.bridge.cameraCount, 1U);
    EXPECT_TRUE(firstEvidence.extraction.complete);
    EXPECT_EQ(firstEvidence.extraction.code, RenderExtractionCode::Complete);

    services->completedProgress = services->transport.progress;
    services->transport.disposition = EcsRenderFrameTransportDisposition::NotAccepted;
    services->transport.progress = {.appliedRenderSceneRevision = 1,
                                    .presentedFrameSequence = 1};
    FrozenSceneSnapshot rejected = MakeSnapshot(firstRuntime, 2, 8);
    const auto rejectedResult =
        effectClock.Tick(*composition, &rejected, 0.01f, 2.0f);
    ASSERT_TRUE(rejectedResult.has_value());
    ASSERT_EQ(rejectedResult->code,
              EcsRenderFramePipelineCode::TransportNotAccepted);
    ASSERT_TRUE(composition->GetStats().lastAcceptedFrame.has_value());
    EXPECT_EQ(composition->GetStats().lastAcceptedFrame->sceneRuntimeId,
              firstEvidence.sceneRuntimeId);
    EXPECT_EQ(composition->GetStats().lastAcceptedFrame->frozenSnapshotRevision,
              firstEvidence.frozenSnapshotRevision);
    EXPECT_EQ(composition->GetStats().lastAcceptedFrame->carryingFrameSequence,
              firstEvidence.carryingFrameSequence);

    services->transport.disposition =
        EcsRenderFrameTransportDisposition::SceneUpdateAcceptedWithoutFrame;
    services->transport.progress = {.appliedRenderSceneRevision = 2,
                                    .presentedFrameSequence = 1};
    FrozenSceneSnapshot sceneOnly = MakeSnapshot(firstRuntime, 3, 9);
    sceneOnly.meshes.front().worldTransform[3].x += 1.0f;
    const auto sceneOnlyResult =
        effectClock.Tick(*composition, &sceneOnly, 0.01f, 3.0f);
    ASSERT_TRUE(sceneOnlyResult.has_value());
    ASSERT_EQ(sceneOnlyResult->code,
              EcsRenderFramePipelineCode::SceneUpdatePublishedWithoutFrame);
    ASSERT_TRUE(composition->GetStats().lastSceneUpdatePublication.has_value());
    EXPECT_EQ(composition->GetStats().lastSceneUpdatePublication->
                  frozenSourceSnapshotRevision,
              3U);
    EXPECT_EQ(composition->GetStats().lastAcceptedFrame->frozenSnapshotRevision,
              firstEvidence.frozenSnapshotRevision);

    services->completedProgress = services->transport.progress;
    services->transport.disposition = EcsRenderFrameTransportDisposition::Accepted;
    services->transport.progress = {.appliedRenderSceneRevision = 3,
                                    .presentedFrameSequence = 3};
    const ECS::SceneRuntimeId secondRuntime{1007};
    FrozenSceneSnapshot worldSwap = MakeSnapshot(secondRuntime, 1, 11);
    const auto worldSwapResult =
        effectClock.Tick(*composition, &worldSwap, 0.01f, 4.0f);
    ASSERT_TRUE(worldSwapResult.has_value());
    ASSERT_EQ(worldSwapResult->code, EcsRenderFramePipelineCode::Published);
    ASSERT_TRUE(composition->GetStats().lastAcceptedFrame.has_value());
    EXPECT_EQ(composition->GetStats().lastAcceptedFrame->sceneRuntimeId,
              secondRuntime);
    EXPECT_EQ(composition->GetStats().lastAcceptedFrame->selectedCameraCutRevision,
              11U);
    EXPECT_EQ(composition->GetStats().lastSceneUpdatePublication->
                  frozenSourceSnapshotRevision,
              3U);

    services->completedProgress = services->transport.progress;
    services->transport.progress = {.appliedRenderSceneRevision = 4,
                                    .presentedFrameSequence = 4};
    FrozenSceneSnapshot cameraCut = MakeSnapshot(secondRuntime, 2, 12);
    const auto cameraCutResult =
        effectClock.Tick(*composition, &cameraCut, 0.01f, 5.0f);
    ASSERT_TRUE(cameraCutResult.has_value());
    ASSERT_EQ(cameraCutResult->code, EcsRenderFramePipelineCode::Published);
    EXPECT_EQ(composition->GetStats().lastAcceptedFrame->sceneRuntimeId,
              secondRuntime);
    EXPECT_EQ(composition->GetStats().lastAcceptedFrame->frozenSnapshotRevision,
              2U);
    EXPECT_EQ(composition->GetStats().lastAcceptedFrame->selectedCameraCutRevision,
              12U);
    EXPECT_TRUE(composition->TryShutdown());
}

TEST(EcsRenderRuntimeCompositionValidation,
     ShutdownFailureRetainsRetryStateAndStillDrainsResourceRequests)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    Prepare(*composition);

    services->stopResult.code = RenderShutdownCode::TimedOut;
    EXPECT_FALSE(composition->TryShutdown());
    EXPECT_FALSE(composition->GetStats().shutdownComplete);
    EXPECT_EQ(composition->GetStats().lastShutdownResult.code,
              RenderShutdownCode::TimedOut);
    EXPECT_EQ(composition->GetStats().shutdownStopAttempts, 1U);
    EXPECT_EQ(composition->GetStats().shutdownStopFailures, 1U);
    EXPECT_EQ(composition->GetStats().terminalDrainAttempts, 1U);
    EXPECT_EQ(services->shutdownOrder,
              (std::vector<std::string>{"resource", "render", "drain"}));

    services->stopResult.code = RenderShutdownCode::ExecutorJoinFailed;
    EXPECT_FALSE(composition->TryShutdown());
    EXPECT_EQ(composition->GetStats().lastShutdownResult.code,
              RenderShutdownCode::ExecutorJoinFailed);
    EXPECT_EQ(composition->GetStats().shutdownStopAttempts, 2U);
    EXPECT_EQ(composition->GetStats().shutdownStopFailures, 2U);

    services->stopResult.code = RenderShutdownCode::None;
    EXPECT_FALSE(composition->TryShutdown());
    EXPECT_EQ(composition->GetStats().lastShutdownResult.code,
              RenderShutdownCode::None);
    EXPECT_EQ(composition->GetStats().shutdownStopFailures, 3U);

    services->stopResult.code = RenderShutdownCode::Completed;
    EXPECT_TRUE(composition->TryShutdown());
    EXPECT_TRUE(composition->GetStats().shutdownComplete);
    EXPECT_EQ(composition->GetStats().shutdownStopAttempts, 4U);
    EXPECT_EQ(composition->GetStats().terminalDrainAttempts, 4U);
    EXPECT_EQ(services->shutdownOrder,
              (std::vector<std::string>{"resource", "render", "drain",
                                        "render", "drain", "render", "drain",
                                        "render", "drain"}));
}

TEST(EcsRenderRuntimeCompositionValidation,
     UnavailablePresentationRetiresOnlyAfterNormalBackendDrain)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    TestEffectFrameClock effectClock;
    Prepare(*composition);
    const ECS::SceneRuntimeId runtime{1040};
    FrozenSceneSnapshot snapshot = MakeSnapshot(runtime, 1, 1);
    services->transport.progress = {.appliedRenderSceneRevision = 1,
                                    .presentedFrameSequence = 0};
    ASSERT_TRUE(effectClock.Tick(*composition, &snapshot, 0.01f, 1.0f).has_value());
    services->completedProgress = services->transport.progress;
    auto& proof = composition->GetPipeline().GetAssetRetirementProofGateway();
    const auto begin = proof.BeginRetirement({
        .sceneRuntimeId = runtime,
        .rootEntity = ECS::EntityHandle::Create(11, 1),
        .members = {ECS::EntityHandle::Create(11, 1)},
    });
    ASSERT_TRUE(begin.IsAccepted());

    EXPECT_FALSE(composition->TryShutdown());
    EXPECT_TRUE(services->shutdownOrder.empty());
    EXPECT_FALSE(proof.AcknowledgeRetirementProof(begin.token));

    services->stopResult = {.code = RenderShutdownCode::TimedOut,
                            .terminalCause = RenderTerminalCause::WatchdogTimeout,
                            .teardownMode = RenderTeardownMode::FatalTimeout};
    EXPECT_FALSE(composition->TryDrainUnavailablePresentation());
    EXPECT_FALSE(services->resourceBackendDrained);
    EXPECT_EQ(proof.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::Pending);
    EXPECT_FALSE(proof.AcknowledgeRetirementProof(begin.token));

    services->stopResult = {.code = RenderShutdownCode::Completed,
                            .terminalCause = RenderTerminalCause::NormalStop,
                            .teardownMode = RenderTeardownMode::NormalDrain};
    ASSERT_TRUE(composition->TryDrainUnavailablePresentation());
    EXPECT_TRUE(services->resourceBackendDrained);
    EXPECT_EQ(services->shutdownOrder,
              (std::vector<std::string>{"resource", "render", "drain", "render", "drain"}));
    EXPECT_EQ(proof.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::BackendDrained);
    EXPECT_EQ(proof.QueryRetirementProof(begin.token).appliedRenderSceneRevision, 0U);
    EXPECT_EQ(proof.QueryRetirementProof(begin.token).presentedFrameSequence, 0U);
    EXPECT_EQ(composition->GetStats().completedProgress.presentedFrameSequence, 0U);
    EXPECT_TRUE(proof.AcknowledgeRetirementProof(begin.token));

    const ECS::EntityHandle lateEntity = ECS::EntityHandle::Create(12, 1);
    const auto late = proof.BeginRetirement({
        .sceneRuntimeId = ECS::SceneRuntimeId{1041},
        .rootEntity = lateEntity,
        .members = {lateEntity},
    });
    ASSERT_TRUE(late.IsAccepted());
    EXPECT_EQ(proof.QueryRetirementProof(late.token).state,
              EcsSceneAssetRetirementProofState::BackendDrained);
    EXPECT_TRUE(proof.AcknowledgeRetirementProof(late.token));
    EXPECT_FALSE(composition->HasOutstandingProofs());
}

TEST(EcsRenderRuntimeCompositionValidation,
     SuspendedSurfaceCanDrainAfterTheLastPublishedFramePresented)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    TestEffectFrameClock effectClock;
    Prepare(*composition);
    EXPECT_FALSE(composition->IsPresentationSurfaceUnavailable());

    const ECS::SceneRuntimeId runtime{1042};
    FrozenSceneSnapshot snapshot = MakeSnapshot(runtime, 1, 1);
    services->transport.progress = {.appliedRenderSceneRevision = 1,
                                    .presentedFrameSequence = 1};
    ASSERT_TRUE(effectClock.Tick(*composition, &snapshot, 0.01f, 1.0f).has_value());
    services->completedProgress = services->transport.progress;

    auto& proof = composition->GetPipeline().GetAssetRetirementProofGateway();
    const ECS::EntityHandle entity = ECS::EntityHandle::Create(11, 1);
    const auto begin = proof.BeginRetirement({
        .sceneRuntimeId = runtime, .rootEntity = entity, .members = {entity},
    });
    ASSERT_TRUE(begin.IsAccepted());

    ++services->surface.generation;
    services->surface.width = 0;
    services->surface.height = 0;
    EXPECT_TRUE(composition->IsPresentationSurfaceUnavailable());
    FrozenSceneSnapshot removed = MakeSnapshot(runtime, 2, 1, false);
    EXPECT_FALSE(effectClock.Tick(*composition, &removed, 0.01f, 2.0f).has_value());
    EXPECT_EQ(composition->GetStats().publicationAccepted, 1U);
    EXPECT_EQ(composition->GetStats().completedProgress.presentedFrameSequence, 1U);
    EXPECT_EQ(proof.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::Pending);

    services->stopResult = {.code = RenderShutdownCode::Completed,
                            .terminalCause = RenderTerminalCause::NormalStop,
                            .teardownMode = RenderTeardownMode::NormalDrain,
                            .lastSubmittedFrameSequence = 1};
    ASSERT_TRUE(composition->TryDrainUnavailablePresentation());
    EXPECT_EQ(proof.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::BackendDrained);
    EXPECT_EQ(composition->GetStats().completedProgress.presentedFrameSequence, 1U);
    EXPECT_TRUE(proof.AcknowledgeRetirementProof(begin.token));
}

TEST(EcsRenderRuntimeCompositionValidation,
     DeviceLostDrainsRetirementsAfterTerminalStopAndResourceConfirmation)
{
    FakeServices* services = nullptr;
    auto composition = MakeComposition(services);
    TestEffectFrameClock effectClock;
    Prepare(*composition);
    const ECS::SceneRuntimeId runtime{1043};
    FrozenSceneSnapshot snapshot = MakeSnapshot(runtime, 1, 1);
    services->transport.progress = {.appliedRenderSceneRevision = 1,
                                    .presentedFrameSequence = 1};
    ASSERT_TRUE(effectClock.Tick(*composition, &snapshot, 0.01f, 1.0f).has_value());
    services->completedProgress = services->transport.progress;
    auto& proof = composition->GetPipeline().GetAssetRetirementProofGateway();
    const auto entity = ECS::EntityHandle::Create(11, 1);
    const auto begin = proof.BeginRetirement({
        .sceneRuntimeId = runtime, .rootEntity = entity, .members = {entity},
    });
    ASSERT_TRUE(begin.IsAccepted());
    EXPECT_FALSE(composition->TryDrainDeviceLostRender());
    EXPECT_TRUE(services->shutdownOrder.empty());
    EXPECT_FALSE(composition->IsPresentationSurfaceUnavailable());

    // The first frame error stays an ownership violation. Device loss is
    // learned later from the shutdown result, after the final native idle.
    const RenderRuntimeResult originalFrameFailure{
        .code = RenderRuntimeCode::OwnershipViolation,
        .resultClass = RenderResultClass::RuntimeFatal,
        .lifecycle = RenderLifecycleState::Failed,
        .terminalCause = RenderTerminalCause::OwnershipViolation,
        .teardownMode = RenderTeardownMode::NormalDrain,
        .message = "Frame retirement failed",
    };
    RenderDiagnosticsSnapshot afterFailure;
    afterFailure.sceneValues.available = true;
    afterFailure.sceneValues.appliedSceneRevision = 1;
    afterFailure.lastPresentedFrameSequence = 1;
    afterFailure.lastFailure.available = true;
    afterFailure.lastFailure.runtime = originalFrameFailure;
    afterFailure.lastFailure.context = "Frame retirement failed | device lost";
    afterFailure.lastFailure.shutdown = {
        .code = RenderShutdownCode::TimedOut,
        .resultClass = RenderResultClass::RuntimeFatal,
        .lifecycle = RenderLifecycleState::Failed,
        .terminalCause = RenderTerminalCause::WatchdogTimeout,
        .teardownMode = RenderTeardownMode::FatalTimeout,
    };
    const auto observeProgress = [&]
    {
        services->completedProgress =
            EcsRenderSubsystemFrameTransport::ResolveCompletedProgress(
                originalFrameFailure, &afterFailure);
    };
    observeProgress();
    EXPECT_FALSE(composition->IsRenderDeviceLost());
    EXPECT_FALSE(composition->TryDrainDeviceLostRender());
    EXPECT_TRUE(services->shutdownOrder.empty());

    // A code with inconsistent teardown evidence must also fail closed.
    afterFailure.lastFailure.shutdown.code = RenderShutdownCode::DeviceLost;
    observeProgress();
    EXPECT_FALSE(composition->IsRenderDeviceLost());
    EXPECT_FALSE(composition->TryDrainDeviceLostRender());
    EXPECT_TRUE(services->shutdownOrder.empty());

    afterFailure.lastFailure.shutdown = {
        .code = RenderShutdownCode::DeviceLost,
        .resultClass = RenderResultClass::RuntimeFatal,
        .lifecycle = RenderLifecycleState::Failed,
        .terminalCause = RenderTerminalCause::DeviceLost,
        .teardownMode = RenderTeardownMode::DeviceLostTeardown,
        .backend = RHIBackendType::Vulkan,
        .nativeError = 0xfffffffcU,
        .message = "Native idle confirmed device loss",
    };
    observeProgress();
    ASSERT_TRUE(composition->IsRenderDeviceLost());
    services->renderReady = false;
    services->stopResult = {.code = RenderShutdownCode::TimedOut,
                            .terminalCause = RenderTerminalCause::WatchdogTimeout,
                            .teardownMode = RenderTeardownMode::FatalTimeout};
    ASSERT_TRUE(composition->PollCompletedProgress());
    EXPECT_EQ(proof.QueryRetirementProof(begin.token).state,
              EcsSceneAssetRetirementProofState::DeviceLost);
    EXPECT_FALSE(composition->TryDrainDeviceLostRender());
    EXPECT_EQ(services->shutdownOrder, (std::vector<std::string>{"resource", "render"}));
    EXPECT_FALSE(proof.HasConfirmedDeviceLostTeardown());

    services->stopResult = afterFailure.lastFailure.shutdown;
    services->renderReady = true;
    EXPECT_FALSE(composition->TryDrainDeviceLostRender());
    EXPECT_EQ(composition->GetStats().terminalDrainAttempts, 0u);

    services->renderReady = false;
    services->allowResourceBackendDrain = false;
    EXPECT_FALSE(composition->TryDrainDeviceLostRender());
    EXPECT_FALSE(proof.AcknowledgeRetirementProof(begin.token));

    services->allowResourceBackendDrain = true;
    ASSERT_TRUE(composition->TryDrainDeviceLostRender());
    ASSERT_TRUE(proof.HasConfirmedDeviceLostTeardown());
    const auto terminal = proof.QueryRetirementProof(begin.token);
    EXPECT_EQ(terminal.state, EcsSceneAssetRetirementProofState::BackendDrained);
    EXPECT_EQ(terminal.appliedRenderSceneRevision, 0u);
    EXPECT_EQ(terminal.presentedFrameSequence, 0u);
    EXPECT_EQ(composition->GetStats().completedProgress.presentedFrameSequence, 1u);
    EXPECT_FALSE(composition->TryShutdown());
    EXPECT_TRUE(proof.AcknowledgeRetirementProof(begin.token));
    EXPECT_TRUE(composition->TryShutdown());
    EXPECT_EQ(composition->GetStats().lastShutdownResult.code, RenderShutdownCode::DeviceLost);
    EXPECT_EQ(composition->GetStats().lastShutdownResult.nativeError, 0xfffffffcU);
    EXPECT_EQ(composition->GetStats().lastShutdownResult.message, "Native idle confirmed device loss");
    EXPECT_EQ(afterFailure.lastFailure.runtime.code, RenderRuntimeCode::OwnershipViolation);
    EXPECT_EQ(afterFailure.lastFailure.runtime.message, "Frame retirement failed");
    EXPECT_EQ(services->shutdownOrder,
              (std::vector<std::string>{"resource", "render", "render", "render", "lost-drain",
                                        "render", "lost-drain"}));
}

TEST(EcsRenderRuntimeCompositionValidation,
     AlreadyStoppedAndDeviceLostAreTerminalShutdownOutcomes)
{
    {
        FakeServices* services = nullptr;
        auto composition = MakeComposition(services);
        Prepare(*composition);
        services->stopResult.code = RenderShutdownCode::AlreadyStopped;
        EXPECT_TRUE(composition->TryShutdown());
        EXPECT_TRUE(composition->GetStats().shutdownComplete);
    }
    {
        FakeServices* services = nullptr;
        auto composition = MakeComposition(services);
        Prepare(*composition);
        services->stopResult.code = RenderShutdownCode::DeviceLost;
        EXPECT_TRUE(composition->TryShutdown());
        EXPECT_TRUE(composition->GetStats().shutdownComplete);
    }
}
