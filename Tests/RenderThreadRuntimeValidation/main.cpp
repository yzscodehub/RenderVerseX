#include "Common/DeterministicShaderProgramProvider.h"
#include "Common/RenderRuntimeTestSupport.h"
#include "Render/RenderDiagnostics.h"
#include "Render/RenderRuntimeTypes.h"
#include "Render/RenderSubsystem.h"
#include "Render/Renderer/RenderScene.h"
#include "RenderContracts/RenderFramePacketV5.h"
#include "RenderContracts/RenderSceneUpdate.h"
#include "Resources/RenderResourceRegistry.h"
#include "Runtime/DedicatedRenderExecutor.h"
#include "Runtime/RenderDiagnosticsPublisher.h"
#include "Runtime/RenderThreadRuntime.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <latch>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <vector>

namespace RVX
{
    using HAL::NativeSurfaceDesc;
    using HAL::NativeSurfacePlatform;

    [[nodiscard]] ShaderProgramProviderFactory
    MakeDeterministicShaderProviderFactory()
    {
        return []()
        {
            return Tests::CreateDeterministicShaderProgramProvider();
        };
    }

    void RenderThreadRuntimeTestAccess::ReportTransportFatal(
        RenderThreadRuntime& runtime,
        const char* message) noexcept
    {
        {
            std::lock_guard lock(runtime.m_publicationMutex);
            RenderThreadRuntime::RuntimeFatalThunk(&runtime, message);
        }
        runtime.NotifyExecutor();
    }

    void RenderThreadRuntimeTestAccess::
        ForceReleasePublicationInvariantFailure(
            RenderThreadRuntime& runtime) noexcept
    {
        RenderReleaseQueue& queue =
            runtime.m_resourceGateway->m_releaseQueue;
        std::lock_guard lock(queue.m_mutex);
        queue.m_forceNextPublicationFailureForTest = true;
    }

namespace
{
    using namespace std::chrono_literals;

    static_assert(std::is_same_v<std::underlying_type_t<RenderExecutorKind>, uint8>);
    static_assert(static_cast<uint8>(RenderExecutorKind::None) == 0);
    static_assert(static_cast<uint8>(RenderExecutorKind::Dedicated) == 1);
    static_assert(static_cast<uint8>(RenderExecutorKind::InlineTest) == 2);

    static_assert(std::is_same_v<std::underlying_type_t<RenderLifecycleState>, uint8>);
    static_assert(static_cast<uint8>(RenderLifecycleState::Stopped) == 0);
    static_assert(static_cast<uint8>(RenderLifecycleState::Starting) == 1);
    static_assert(static_cast<uint8>(RenderLifecycleState::Running) == 2);
    static_assert(static_cast<uint8>(RenderLifecycleState::StopRequested) == 3);
    static_assert(static_cast<uint8>(RenderLifecycleState::Draining) == 4);
    static_assert(static_cast<uint8>(RenderLifecycleState::Failed) == 5);

    static_assert(std::is_same_v<std::underlying_type_t<RenderResultClass>, uint8>);
    static_assert(static_cast<uint8>(RenderResultClass::Success) == 0);
    static_assert(static_cast<uint8>(RenderResultClass::ExpectedPressure) == 1);
    static_assert(static_cast<uint8>(RenderResultClass::RecoverableFrame) == 2);
    static_assert(static_cast<uint8>(RenderResultClass::FrameFatal) == 3);
    static_assert(static_cast<uint8>(RenderResultClass::RuntimeFatal) == 4);

    static_assert(std::is_same_v<std::underlying_type_t<RenderFramePublishCode>, uint8>);
    static_assert(static_cast<uint8>(RenderFramePublishCode::Accepted) == 0);
    static_assert(static_cast<uint8>(RenderFramePublishCode::ReplacedOlder) == 1);
    static_assert(static_cast<uint8>(RenderFramePublishCode::InvalidPacket) == 2);
    static_assert(static_cast<uint8>(RenderFramePublishCode::OutOfOrder) == 3);
    static_assert(static_cast<uint8>(RenderFramePublishCode::ShuttingDown) == 4);
    static_assert(static_cast<uint8>(RenderFramePublishCode::NotRunning) == 5);

    static_assert(std::is_same_v<std::underlying_type_t<RenderResizeCode>, uint8>);
    static_assert(static_cast<uint8>(RenderResizeCode::Accepted) == 0);
    static_assert(static_cast<uint8>(RenderResizeCode::CoalescedOlder) == 1);
    static_assert(static_cast<uint8>(RenderResizeCode::StaleGeneration) == 2);
    static_assert(static_cast<uint8>(RenderResizeCode::InvalidSurface) == 3);
    static_assert(static_cast<uint8>(RenderResizeCode::ShuttingDown) == 4);
    static_assert(static_cast<uint8>(RenderResizeCode::NotRunning) == 5);

    static_assert(std::is_same_v<std::underlying_type_t<RenderRuntimeCode>, uint8>);
    static_assert(static_cast<uint8>(RenderRuntimeCode::None) == 0);
    static_assert(static_cast<uint8>(RenderRuntimeCode::Running) == 1);
    static_assert(static_cast<uint8>(RenderRuntimeCode::StopRequested) == 2);
    static_assert(static_cast<uint8>(RenderRuntimeCode::Stopped) == 3);
    static_assert(static_cast<uint8>(RenderRuntimeCode::InvalidConfiguration) == 4);
    static_assert(static_cast<uint8>(RenderRuntimeCode::InvalidSurface) == 5);
    static_assert(static_cast<uint8>(RenderRuntimeCode::ExecutorStartFailed) == 6);
    static_assert(static_cast<uint8>(RenderRuntimeCode::DeviceCreationFailed) == 7);
    static_assert(static_cast<uint8>(RenderRuntimeCode::SurfaceCreationFailed) == 8);
    static_assert(static_cast<uint8>(RenderRuntimeCode::RenderGraphValidationFailed) == 9);
    static_assert(static_cast<uint8>(RenderRuntimeCode::DeviceLost) == 10);
    static_assert(static_cast<uint8>(RenderRuntimeCode::UnhandledException) == 11);
    static_assert(static_cast<uint8>(RenderRuntimeCode::OwnershipViolation) == 12);
    static_assert(static_cast<uint8>(RenderRuntimeCode::StartupTimedOut) == 13);
    static_assert(static_cast<uint8>(RenderRuntimeCode::ShutdownTimedOut) == 14);

    static_assert(std::is_same_v<std::underlying_type_t<RenderTerminalCause>, uint8>);
    static_assert(static_cast<uint8>(RenderTerminalCause::None) == 0);
    static_assert(static_cast<uint8>(RenderTerminalCause::NormalStop) == 1);
    static_assert(static_cast<uint8>(RenderTerminalCause::StartupFailure) == 2);
    static_assert(static_cast<uint8>(RenderTerminalCause::DeviceLost) == 3);
    static_assert(static_cast<uint8>(RenderTerminalCause::UnhandledException) == 4);
    static_assert(static_cast<uint8>(RenderTerminalCause::OwnershipViolation) == 5);
    static_assert(static_cast<uint8>(RenderTerminalCause::WatchdogTimeout) == 6);
    static_assert(static_cast<uint8>(RenderTerminalCause::ExecutorFailure) == 7);

    static_assert(std::is_same_v<std::underlying_type_t<RenderTeardownMode>, uint8>);
    static_assert(static_cast<uint8>(RenderTeardownMode::None) == 0);
    static_assert(static_cast<uint8>(RenderTeardownMode::NormalDrain) == 1);
    static_assert(static_cast<uint8>(RenderTeardownMode::DeviceLostTeardown) == 2);
    static_assert(static_cast<uint8>(RenderTeardownMode::FatalTimeout) == 3);

    static_assert(std::is_same_v<std::underlying_type_t<RenderShutdownCode>, uint8>);
    static_assert(static_cast<uint8>(RenderShutdownCode::None) == 0);
    static_assert(static_cast<uint8>(RenderShutdownCode::Completed) == 1);
    static_assert(static_cast<uint8>(RenderShutdownCode::AlreadyStopped) == 2);
    static_assert(static_cast<uint8>(RenderShutdownCode::DeviceLost) == 3);
    static_assert(static_cast<uint8>(RenderShutdownCode::TimedOut) == 4);
    static_assert(static_cast<uint8>(RenderShutdownCode::ExecutorJoinFailed) == 5);

    static_assert(
        std::is_same_v<std::underlying_type_t<RenderToonOutlineQualificationRequestState>,
                       uint8>);
    static_assert(
        static_cast<uint8>(
            RenderToonOutlineQualificationRequestState::NotRequested) == 0);
    static_assert(
        static_cast<uint8>(
            RenderToonOutlineQualificationRequestState::PendingRenderOwnerAdmission) ==
        1);
    static_assert(
        static_cast<uint8>(
            RenderToonOutlineQualificationRequestState::Accepted) == 2);
    static_assert(
        static_cast<uint8>(
            RenderToonOutlineQualificationRequestState::RejectedByRenderOwner) ==
        3);
    static_assert(
        static_cast<uint8>(
            RenderToonOutlineQualificationRequestState::RejectedByRuntimeShutdown) ==
        4);

    static_assert(
        std::is_same_v<
            std::underlying_type_t<RenderHiZReflectionQualificationRequestState>,
            uint8>);
    static_assert(
        static_cast<uint8>(
            RenderHiZReflectionQualificationRequestState::NotRequested) == 0);
    static_assert(
        static_cast<uint8>(RenderHiZReflectionQualificationRequestState::
                               PendingRenderOwnerAdmission) == 1);
    static_assert(
        static_cast<uint8>(
            RenderHiZReflectionQualificationRequestState::Accepted) == 2);
    static_assert(
        static_cast<uint8>(RenderHiZReflectionQualificationRequestState::
                               RejectedByRenderOwner) == 3);
    static_assert(
        static_cast<uint8>(RenderHiZReflectionQualificationRequestState::
                               RejectedByRuntimeShutdown) == 4);

    constexpr auto RVX_TEST_TIMEOUT = 2s;

    class BlockingRuntimeBootstrapHook final
        : public IDedicatedRenderExecutorBootstrapHook,
          public NonMovable
    {
    public:
        void BeforePlatformBootstrap() noexcept override
        {
            std::unique_lock lock(m_mutex);
            m_entered = true;
            m_cv.notify_all();
            m_cv.wait(lock, [this]() { return m_released; });
        }

        [[nodiscard]] bool WaitUntilEntered(
            std::chrono::milliseconds timeout)
        {
            std::unique_lock lock(m_mutex);
            return m_cv.wait_for(lock,
                                 timeout,
                                 [this]() { return m_entered; });
        }

        void Release()
        {
            {
                std::lock_guard lock(m_mutex);
                m_released = true;
            }
            m_cv.notify_all();
        }

    private:
        std::mutex m_mutex;
        std::condition_variable m_cv;
        bool m_entered = false;
        bool m_released = false;
    };

    class BlockingPublicationHook final : public IRenderPublicationHook,
                                          public NonMovable
    {
    public:
        explicit BlockingPublicationHook(RenderPublicationPath path)
            : m_path(path)
        {
        }

        void BeforeMutation(RenderPublicationPath path) noexcept override
        {
            if (path != m_path)
            {
                return;
            }
            std::unique_lock lock(m_mutex);
            m_entered = true;
            m_cv.notify_all();
            m_cv.wait(lock, [this]() { return m_released; });
        }

        void BeforeSeal() noexcept override
        {
            {
                std::lock_guard lock(m_mutex);
                m_sealEntered = true;
            }
            m_cv.notify_all();
        }

        [[nodiscard]] bool WaitUntilEntered(
            std::chrono::milliseconds timeout)
        {
            std::unique_lock lock(m_mutex);
            return m_cv.wait_for(lock,
                                 timeout,
                                 [this]() { return m_entered; });
        }

        void Release()
        {
            {
                std::lock_guard lock(m_mutex);
                m_released = true;
            }
            m_cv.notify_all();
        }

        [[nodiscard]] bool WaitUntilSealEntered(
            std::chrono::milliseconds timeout)
        {
            std::unique_lock lock(m_mutex);
            return m_cv.wait_for(lock,
                                 timeout,
                                 [this]() { return m_sealEntered; });
        }

    private:
        RenderPublicationPath m_path;
        std::mutex m_mutex;
        std::condition_variable m_cv;
        bool m_entered = false;
        bool m_released = false;
        bool m_sealEntered = false;
    };

    class CompletionSignal final : public NonMovable
    {
    public:
        void Complete()
        {
            {
                std::lock_guard lock(m_mutex);
                m_complete = true;
            }
            m_cv.notify_all();
        }

        [[nodiscard]] bool Wait(std::chrono::milliseconds timeout)
        {
            std::unique_lock lock(m_mutex);
            return m_cv.wait_for(lock,
                                 timeout,
                                 [this]() { return m_complete; });
        }

    private:
        std::mutex m_mutex;
        std::condition_variable m_cv;
        bool m_complete = false;
    };

    class BlockingWaitPredicateHook final : public IRenderWaitHook,
                                            public NonMovable
    {
    public:
        void AfterFalseWaitPredicate() noexcept override
        {
            std::unique_lock lock(m_mutex);
            if (!m_armed)
            {
                return;
            }
            m_entered = true;
            m_cv.notify_all();
            m_cv.wait(lock, [this]() { return m_released; });
        }

        void Arm()
        {
            std::lock_guard lock(m_mutex);
            m_armed = true;
        }

        [[nodiscard]] bool WaitUntilEntered(
            std::chrono::milliseconds timeout)
        {
            std::unique_lock lock(m_mutex);
            return m_cv.wait_for(lock,
                                 timeout,
                                 [this]() { return m_entered; });
        }

        void Release()
        {
            {
                std::lock_guard lock(m_mutex);
                m_released = true;
            }
            m_cv.notify_all();
        }

    private:
        std::mutex m_mutex;
        std::condition_variable m_cv;
        bool m_armed = false;
        bool m_entered = false;
        bool m_released = false;
    };

    class BlockingFrameAcquireHook final : public IRenderFrameAcquireHook,
                                           public NonMovable
    {
    public:
        void BeforeFrameAcquire() noexcept override
        {
            std::unique_lock lock(m_mutex);
            if (!m_armed)
            {
                return;
            }
            m_entered = true;
            m_cv.notify_all();
            m_cv.wait(lock, [this]() { return m_released; });
        }

        void Arm()
        {
            std::lock_guard lock(m_mutex);
            m_armed = true;
        }

        [[nodiscard]] bool WaitUntilEntered(
            std::chrono::milliseconds timeout)
        {
            std::unique_lock lock(m_mutex);
            return m_cv.wait_for(lock,
                                 timeout,
                                 [this]() { return m_entered; });
        }

        void Release()
        {
            {
                std::lock_guard lock(m_mutex);
                m_released = true;
            }
            m_cv.notify_all();
        }

    private:
        std::mutex m_mutex;
        std::condition_variable m_cv;
        bool m_armed = false;
        bool m_entered = false;
        bool m_released = false;
    };

    NativeSurfaceDesc MakeSurface(uint64 generation = 1,
                                  uint32 width = 64,
                                  uint32 height = 64)
    {
        NativeSurfaceDesc surface;
        surface.platform = NativeSurfacePlatform::Win32;
        surface.nativeWindow = 1;
        surface.width = width;
        surface.height = height;
        surface.generation = generation;
        return surface;
    }

    struct TestFrameSet
    {
        std::unique_ptr<const RenderSceneUpdateBatch> sceneUpdate;
        std::unique_ptr<const RenderFramePacketV5> frame;
    };

    TestFrameSet MakePacket(
        uint64 sequence,
        std::vector<RenderPrimitiveSnapshot> primitives = {},
        NativeSurfaceDesc surface = MakeSurface())
    {
        RenderSceneMutationAccumulator accumulator;
        accumulator.Begin(0, true);
        for (RenderPrimitiveSnapshot& primitive : primitives)
        {
            if (!primitive.source.IsValid())
            {
                primitive.source = {
                    .sceneRuntimeId = 1,
                    .entitySlot = static_cast<uint32>(primitive.objectId),
                    .entityGeneration = 0,
                };
            }
            EXPECT_TRUE(accumulator.UpsertPrimitive(
                std::move(primitive), true));
        }
        accumulator.UpsertSky(RenderSkySnapshot{});
        accumulator.UpsertEnvironment(RenderEnvironmentSnapshot{});

        RenderFrameHeaderV5 header;
        header.sequence = sequence;
        header.requiredSceneRevision = sequence;
        header.worldRevision = 1;
        header.temporalEpoch = 1;
        header.viewFamilyId = 1;
        header.surfaceGeneration = surface.generation;
        header.configurationRevision = 1;
        header.formatRevision = 1;
        header.simulationTick = sequence;
        header.deterministicSeed = 1;
        header.outputWidth = surface.width;
        header.outputHeight = surface.height;
        RenderViewSnapshot view;
        view.identity = {
            .sceneRuntimeId = 1,
            .cameraEntityPacked = 1,
        };
        view.cameraCutRevision = 1;
        view.viewportWidth = surface.width;
        view.viewportHeight = surface.height;
        view.deltaTime = 1.0F / 60.0F;
        RenderExtractionDiagnostics extraction;
        extraction.complete = true;
        TestFrameSet result;
        result.sceneUpdate =
            std::make_unique<const RenderSceneUpdateBatch>(
                accumulator.Build(sequence));
        result.frame = RenderFramePacketV5::Create(
            header,
            view,
            RenderFrameSettings{},
            RenderFrameCaptureRequest{},
            extraction);
        return result;
    }

    TestFrameSet MakeViewOnlyPacket(uint64 sequence, uint64 requiredRevision,
                                    NativeSurfaceDesc surface = MakeSurface())
    {
        auto packet = MakePacket(sequence, {}, surface).frame;
        auto header = packet->GetHeader();
        header.requiredSceneRevision = requiredRevision;
        return {nullptr, RenderFramePacketV5::Create(
            header, packet->GetView(), packet->GetSettings(),
            packet->GetCaptureRequest(), packet->GetExtractionDiagnostics())};
    }

    TestFrameSet MakeSkyDelta(uint64 sequence, uint64 revision,
                              NativeSurfaceDesc surface = MakeSurface())
    {
        RenderSceneMutationAccumulator update;
        update.Begin(revision - 1, false);
        update.UpsertSky(RenderSkySnapshot{});
        auto packet = MakeViewOnlyPacket(sequence, revision, surface);
        packet.sceneUpdate =
            std::make_unique<const RenderSceneUpdateBatch>(update.Build(revision));
        return packet;
    }

    RenderFramePublishResult PublishFrame(RenderThreadRuntime& runtime,
                                           TestFrameSet frameSet)
    {
        return runtime.TryPublishFrameSet(
            std::move(frameSet.sceneUpdate),
            std::move(frameSet.frame));
    }

    size_t CountOccurrences(const std::string& value,
                            const std::string& needle)
    {
        size_t count = 0;
        size_t offset = 0;
        while ((offset = value.find(needle, offset)) != std::string::npos)
        {
            ++count;
            offset += needle.size();
        }
        return count;
    }

    std::string ReadSourceFile(const std::filesystem::path& path)
    {
        std::ifstream file(path);
        return std::string(std::istreambuf_iterator<char>(file),
                           std::istreambuf_iterator<char>());
    }

    struct PendingGatewayWork
    {
        RenderResourceHandle handle;
        ResourceUploadRequestRef request;
    };

    PendingGatewayWork PrepareGatewayWork(RenderThreadRuntime& runtime,
                                          uint64 assetValue)
    {
        const AssetId assetId{assetValue};
        const RenderResourceReserveResult reserve =
            runtime.ReserveResource(assetId, RenderResourceKind::Material);
        EXPECT_EQ(reserve.code, RenderResourceReserveCode::Reserved);

        ResourceUploadRequestCreateInfo requestInfo;
        requestInfo.sequence = 1;
        requestInfo.assetId = assetId;
        requestInfo.handle = reserve.handle;
        requestInfo.kind = RenderResourceKind::Material;
        requestInfo.payload = MaterialUploadPayload{};
        requestInfo.declaredPayloadBytes = 0;
        const ResourceUploadRequestCreateResult request =
            ResourceUploadRequest::Create(std::move(requestInfo));
        EXPECT_EQ(request.code, ResourceUploadRequestCreateCode::Created);
        return PendingGatewayWork{reserve.handle, request.request};
    }

    void ExpectTerminalPublicationSealed(RenderThreadRuntime& runtime,
                                         const PendingGatewayWork& work,
                                         uint64 nextAssetValue)
    {
        EXPECT_EQ(runtime.ReserveResource(
                      AssetId{nextAssetValue},
                      RenderResourceKind::Material)
                      .code,
                  RenderResourceReserveCode::ShuttingDown);
        EXPECT_EQ(runtime.TryEnqueueUpload(work.request).code,
                  RenderUploadEnqueueCode::ShuttingDown);
        EXPECT_EQ(runtime.RequestRelease(work.handle).code,
                  RenderReleaseCode::ShuttingDown);
        const RenderResourceStatus status =
            runtime.QueryResourceStatus(work.handle);
        EXPECT_EQ(status.code, RenderResourceStatusCode::Current);
        EXPECT_EQ(status.state, RenderResourcePublicState::Reserved);
        EXPECT_EQ(PublishFrame(runtime, MakePacket(4000)).code,
                  RenderFramePublishCode::ShuttingDown);
        EXPECT_EQ(runtime.RequestResize(MakeSurface(4000)).code,
                  RenderResizeCode::ShuttingDown);
        const RenderDiagnosticsSnapshot diagnostics =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(diagnostics.frameTransport.currentUsage, 0U);
        EXPECT_EQ(diagnostics.uploadTransport.currentRequestUsage, 0U);
        EXPECT_EQ(diagnostics.releaseTransport.currentUsage, 0U);
    }

    bool WaitForPresentedFrame(const RenderThreadRuntime& runtime,
                               uint64 sequence)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (runtime.GetDiagnosticsSnapshot().lastPresentedFrameSequence ==
                sequence)
            {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    bool WaitForSurfaceGeneration(const RenderThreadRuntime& runtime,
                                  uint64 generation)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (runtime.GetDiagnosticsSnapshot().surfaceGeneration ==
                generation)
            {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    bool WaitForRuntimeLifecycle(const RenderThreadRuntime& runtime,
                                 RenderLifecycleState lifecycle)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (runtime.GetLastRuntimeResult().lifecycle == lifecycle)
            {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    bool WaitForToonOutlineQualificationRequestTerminal(
        const RenderThreadRuntime& runtime)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (runtime.GetToonOutlineQualificationProbeRequestResult()
                    .IsTerminal())
            {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    bool WaitForHiZReflectionQualificationRequestTerminal(
        const RenderThreadRuntime& runtime)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (runtime.GetHiZReflectionQualificationProbeRequestResult()
                    .IsTerminal())
            {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    bool WaitForPumpIterationCount(const RenderThreadRuntime& runtime,
                                   uint64 minimumCount)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (runtime.GetDiagnosticsSnapshot().pumpIterationCount >=
                minimumCount)
            {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    bool WaitForReleaseDiagnostics(const RenderThreadRuntime& runtime,
                                   uint64 acceptedCount,
                                   uint32 currentUsage)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (std::chrono::steady_clock::now() < deadline)
        {
            const RenderReleaseTransportDiagnostics diagnostics =
                runtime.GetDiagnosticsSnapshot().releaseTransport;
            if (diagnostics.acceptedCount == acceptedCount &&
                diagnostics.currentUsage == currentUsage)
            {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    bool WaitForTransportHighWaterAndDrain(
        const RenderThreadRuntime& runtime)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (std::chrono::steady_clock::now() < deadline)
        {
            const RenderDiagnosticsSnapshot diagnostics =
                runtime.GetDiagnosticsSnapshot();
            if (diagnostics.frameTransport.highWaterMark >= 1U &&
                diagnostics.frameTransport.currentUsage == 0U &&
                diagnostics.uploadTransport.requestHighWaterMark >= 1U &&
                diagnostics.uploadTransport.currentRequestUsage == 0U &&
                diagnostics.releaseTransport.highWaterMark >= 1U &&
                diagnostics.releaseTransport.currentUsage == 0U)
            {
                return true;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    class StartupIdentityFrameConsumer final : public IRenderFrameConsumer,
                                               public NonMovable
    {
    public:
        void PopulateDiagnostics(
            RenderDiagnosticsSnapshot& diagnostics) const override
        {
            m_populateDiagnosticsCount.fetch_add(1,
                                                 std::memory_order_release);
            diagnostics.adapterName = "startup-adapter";
            diagnostics.driverVersion = "startup-driver";
        }

        [[nodiscard]] uint32 GetPopulateDiagnosticsCount() const noexcept
        {
            return m_populateDiagnosticsCount.load(std::memory_order_acquire);
        }

        RenderRuntimeResult Initialize(
            const RenderRuntimeConfig& config,
            const NativeSurfaceDesc& surface,
            RenderResourceStatusTable&) override
        {
            m_backend = config.backendType;
            m_surfaceGeneration = surface.generation;
            return MakeRunningResult();
        }

        RenderRuntimeResult ApplySurface(
            const NativeSurfaceDesc& surface) override
        {
            m_surfaceGeneration = surface.generation;
            return MakeRunningResult();
        }

        void ProcessRelease(RenderResourceHandle) override {}
        void ProcessUpload(ResourceUploadRequestRef) override {}

        RenderRuntimeResult ConsumeFrameV5(
            const RenderFramePacketV5&,
            const RenderSceneDatabase&) override
        {
            return MakeRunningResult();
        }

        void PollCompletion() override {}
        void RetireCompleted() override {}

        RenderShutdownResult Shutdown(RenderTeardownMode) noexcept override
        {
            RenderShutdownResult result;
            result.code = RenderShutdownCode::Completed;
            result.backend = m_backend;
            result.surfaceGeneration = m_surfaceGeneration;
            return result;
        }

    private:
        RenderRuntimeResult MakeRunningResult() const
        {
            RenderRuntimeResult result;
            result.code = RenderRuntimeCode::Running;
            result.backend = m_backend;
            result.surfaceGeneration = m_surfaceGeneration;
            return result;
        }

        mutable std::atomic<uint32> m_populateDiagnosticsCount = 0;
        RHIBackendType m_backend = RHIBackendType::None;
        uint64 m_surfaceGeneration = 0;
    };

    class QualificationBundleLatchFrameConsumer final
        : public IRenderFrameConsumer,
          public NonMovable
    {
    public:
        explicit QualificationBundleLatchFrameConsumer(bool acceptArm) noexcept
            : m_acceptArm(acceptArm)
        {
        }

        RenderRuntimeResult Initialize(const RenderRuntimeConfig& config,
                                       const NativeSurfaceDesc& surface,
                                       RenderResourceStatusTable&) override
        {
            m_backend = config.backendType;
            m_surfaceGeneration = surface.generation;
            return MakeRunningResult();
        }

        RenderRuntimeResult ApplySurface(
            const NativeSurfaceDesc& surface) override
        {
            m_surfaceGeneration = surface.generation;
            return MakeRunningResult();
        }

        void ProcessRelease(RenderResourceHandle) override {}
        void ProcessUpload(ResourceUploadRequestRef) override {}

        RenderRuntimeResult ConsumeFrameV5(
            const RenderFramePacketV5& packet,
            const RenderSceneDatabase&) override
        {
            RenderRuntimeResult result = MakeRunningResult();
            result.frameSequence = packet.GetHeader().sequence;
            return result;
        }

        bool RequestQualificationCaptureBundle() override
        {
            m_armCount.fetch_add(1, std::memory_order_release);
            if (m_acceptArm)
            {
                // The concrete bridge resets its prior terminal state during
                // a successful arm; model that contract for the runtime test.
                m_terminal.store(false, std::memory_order_release);
            }
            return m_acceptArm;
        }

        [[nodiscard]] bool IsQualificationCaptureBundleTerminal()
            const noexcept override
        {
            return m_terminal.load(std::memory_order_acquire);
        }

        void PollCompletion() override
        {
            m_completionPollCount.fetch_add(1, std::memory_order_release);
        }

        void RetireCompleted() override {}

        RenderShutdownResult Shutdown(RenderTeardownMode) noexcept override
        {
            RenderShutdownResult result;
            result.code = RenderShutdownCode::Completed;
            result.backend = m_backend;
            result.surfaceGeneration = m_surfaceGeneration;
            return result;
        }

        void SetTerminal() noexcept
        {
            m_terminal.store(true, std::memory_order_release);
        }

        [[nodiscard]] uint32 GetArmCount() const noexcept
        {
            return m_armCount.load(std::memory_order_acquire);
        }

        [[nodiscard]] uint32 GetCompletionPollCount() const noexcept
        {
            return m_completionPollCount.load(std::memory_order_acquire);
        }

    private:
        [[nodiscard]] RenderRuntimeResult MakeRunningResult() const
        {
            RenderRuntimeResult result;
            result.code = RenderRuntimeCode::Running;
            result.backend = m_backend;
            result.surfaceGeneration = m_surfaceGeneration;
            return result;
        }

        bool m_acceptArm = false;
        std::atomic<bool> m_terminal = false;
        std::atomic<uint32> m_armCount = 0;
        std::atomic<uint32> m_completionPollCount = 0;
        RHIBackendType m_backend = RHIBackendType::None;
        uint64 m_surfaceGeneration = 0;
    };

    // Use the real scene and the runtime's own database. Only the outcome
    // at the swap-chain boundary is controlled by the test.
    class PresentingSceneConsumer final : public IRenderFrameConsumer
    {
    public:
        bool present = true;

        RenderRuntimeResult Initialize(const RenderRuntimeConfig& config,
                                       const NativeSurfaceDesc& surface,
                                       RenderResourceStatusTable&) override
        {
            m_result.code = RenderRuntimeCode::Running;
            m_result.backend = config.backendType;
            return ApplySurface(surface);
        }

        RenderRuntimeResult ApplySurface(const NativeSurfaceDesc& surface) override
        {
            m_result.surfaceGeneration = surface.generation;
            return m_result;
        }

        RenderRuntimeResult ConsumeFrameV5(
            const RenderFramePacketV5& packet,
            const RenderSceneDatabase& database) override
        {
            EXPECT_TRUE(m_scene.ApplyFrameV5(packet, database, m_registry).IsApplied());
            RenderRuntimeResult result = m_result;
            result.frameSequence = packet.GetHeader().sequence;
            result.submissionNotPresented = !present;
            if (present)
            {
                m_scene.MarkAcceptedFrameRendered();
                m_receipt = m_scene.GetPendingPresentedSceneReceipt();
                m_receipt.available =
                    m_scene.CommitPendingPresentedSceneReceipt(result.frameSequence);
            }
            return result;
        }

        void PopulateDiagnostics(RenderDiagnosticsSnapshot& diagnostics) const override
        {
            diagnostics.mutationEvidence.presentedScene = m_receipt;
        }

        void ProcessRelease(RenderResourceHandle) override {}
        void ProcessUpload(ResourceUploadRequestRef) override {}
        void PollCompletion() override {}
        void RetireCompleted() override {}

        RenderShutdownResult Shutdown(RenderTeardownMode) noexcept override
        {
            RenderShutdownResult result;
            result.code = RenderShutdownCode::Completed;
            return result;
        }

    private:
        RenderRuntimeResult m_result;
        RenderResourceRegistry m_registry;
        RenderScene m_scene;
        RenderPresentedSceneReceipt m_receipt;
    };

    class TimingDiagnosticsFrameConsumer final : public IRenderFrameConsumer,
                                                  public NonMovable
    {
    public:
        RenderRuntimeResult Initialize(const RenderRuntimeConfig& config,
                                       const NativeSurfaceDesc& surface,
                                       RenderResourceStatusTable&) override
        {
            m_backend = config.backendType;
            m_surfaceGeneration = surface.generation;
            return MakeRunningResult();
        }

        RenderRuntimeResult ApplySurface(
            const NativeSurfaceDesc& surface) override
        {
            m_surfaceGeneration = surface.generation;
            return MakeRunningResult();
        }

        void ProcessRelease(RenderResourceHandle) override {}
        void ProcessUpload(ResourceUploadRequestRef) override {}

        RenderRuntimeResult ConsumeFrameV5(
            const RenderFramePacketV5& packet,
            const RenderSceneDatabase&) override
        {
            RenderRuntimeResult result = MakeRunningResult();
            result.code = m_frameCode;
            result.frameSequence = packet.GetHeader().sequence;
            result.submissionNotPresented = m_submissionNotPresented;
            return result;
        }

        void PollCompletion() override {}
        void RetireCompleted() override {}

        void PopulateDiagnostics(
            RenderDiagnosticsSnapshot& diagnostics) const override
        {
            diagnostics.cpuFrameTiming = m_cpuTiming;
            diagnostics.mutationEvidence = m_mutationEvidence;
        }

        void PopulateCompletionDiagnostics(
            RenderDiagnosticsSnapshot& diagnostics) const override
        {
            if (m_publishGpuOnlyAfterShutdown && !m_shutdownComplete)
            {
                return;
            }
            diagnostics.gpuFrameTiming = m_gpuTiming;
            ++m_completionDiagnosticsCount;
        }

        void PopulateTeardownDiagnostics(
            RenderDiagnosticsSnapshot& diagnostics) const noexcept override
        {
            if (m_publishNativeOnlyAfterShutdown && m_shutdownComplete)
            {
                diagnostics.nativeValidation = m_shutdownNativeValidation;
            }
        }

        RenderShutdownResult Shutdown(RenderTeardownMode) noexcept override
        {
            m_shutdownComplete = true;
            if (m_publishGpuOnlyAfterShutdown)
            {
                m_gpuTiming = m_shutdownGpuTiming;
            }
            RenderShutdownResult result;
            result.code = RenderShutdownCode::Completed;
            result.backend = m_backend;
            result.surfaceGeneration = m_surfaceGeneration;
            return result;
        }

        void SetCpuTiming(uint64 sourceSequence, uint64 revision)
        {
            RenderCpuFramePhaseDurations phases;
            phases.frameApply = 0;
            phases.frameBeginAcquire = 0;
            phases.renderPrepare = 3;
            phases.policy = 5;
            phases.graphBuild = 7;
            phases.graphCompile = 11;
            phases.graphRealizeRecord = 13;
            phases.frameEndSubmit = 17;
            phases.present = 19;
            m_cpuTiming.sourceFrameSequence = sourceSequence;
            m_cpuTiming.requiredSceneRevision = revision;
            m_cpuTiming.appliedSceneRevision = revision;
            m_cpuTiming.phases =
                DiagnosticValue<RenderCpuFramePhaseDurations>::Available(phases);
        }

        void SetGpuTiming(uint64 sourceSequence, uint64 completionValue)
        {
            m_gpuTiming.terminalCriticalPathMilliseconds =
                DiagnosticValue<float64>::Available(0.0);
            m_gpuTiming.sourceFrameSequence = sourceSequence;
            m_gpuTiming.completionValue = completionValue;
            m_gpuTiming.timestampFrequency = 1000000;
        }

        void SetGpuTimingOnShutdown(uint64 sourceSequence,
                                    uint64 completionValue)
        {
            m_shutdownGpuTiming.terminalCriticalPathMilliseconds =
                DiagnosticValue<float64>::Available(0.0);
            m_shutdownGpuTiming.sourceFrameSequence = sourceSequence;
            m_shutdownGpuTiming.completionValue = completionValue;
            m_shutdownGpuTiming.timestampFrequency = 1000000;
            m_publishGpuOnlyAfterShutdown = true;
        }

        void SetNativeValidationOnShutdown(uint64 errorCount,
                                           uint64 corruptionCount)
        {
            m_shutdownNativeValidation.available = true;
            m_shutdownNativeValidation.enabled = true;
            m_shutdownNativeValidation.readComplete = true;
            m_shutdownNativeValidation.messageCount =
                errorCount + corruptionCount;
            m_shutdownNativeValidation.errorCount = errorCount;
            m_shutdownNativeValidation.corruptionCount = corruptionCount;
            m_publishNativeOnlyAfterShutdown = true;
        }

        void SetFrameResult(RenderRuntimeCode code,
                            bool submissionNotPresented = false) noexcept
        {
            m_frameCode = code;
            m_submissionNotPresented = submissionNotPresented;
        }

        void SetMutationEvidence(
            RenderMutationEvidenceDiagnostics evidence) noexcept
        {
            m_mutationEvidence = std::move(evidence);
        }

        [[nodiscard]] uint32 GetCompletionDiagnosticsCount() const noexcept
        {
            return m_completionDiagnosticsCount;
        }

    private:
        [[nodiscard]] RenderRuntimeResult MakeRunningResult() const
        {
            RenderRuntimeResult result;
            result.code = RenderRuntimeCode::Running;
            result.backend = m_backend;
            result.surfaceGeneration = m_surfaceGeneration;
            return result;
        }

        RenderRuntimeCode m_frameCode = RenderRuntimeCode::Running;
        bool m_submissionNotPresented = false;
        RenderCpuFrameTimingDiagnostics m_cpuTiming{};
        RenderGpuFrameTimingDiagnostics m_gpuTiming{};
        RenderGpuFrameTimingDiagnostics m_shutdownGpuTiming{};
        RenderNativeValidationDiagnostics m_shutdownNativeValidation{};
        RenderMutationEvidenceDiagnostics m_mutationEvidence{};
        bool m_publishGpuOnlyAfterShutdown = false;
        bool m_publishNativeOnlyAfterShutdown = false;
        bool m_shutdownComplete = false;
        mutable uint32 m_completionDiagnosticsCount = 0;
        RHIBackendType m_backend = RHIBackendType::None;
        uint64 m_surfaceGeneration = 0;
    };

    /** @brief Models a fence that becomes retireable only on an idle owner wake. */
    class DelayedRetirementFrameConsumer final : public IRenderFrameConsumer,
                                                  public NonMovable
    {
    public:
        RenderRuntimeResult Initialize(const RenderRuntimeConfig& config,
                                       const NativeSurfaceDesc& surface,
                                       RenderResourceStatusTable&) override
        {
            m_backend = config.backendType;
            m_surfaceGeneration = surface.generation;
            return MakeRunningResult();
        }

        RenderRuntimeResult ApplySurface(
            const NativeSurfaceDesc& surface) override
        {
            m_surfaceGeneration = surface.generation;
            return MakeRunningResult();
        }

        void ProcessRelease(RenderResourceHandle) override {}
        void ProcessUpload(ResourceUploadRequestRef) override {}

        RenderRuntimeResult ConsumeFrameV5(
            const RenderFramePacketV5& packet,
            const RenderSceneDatabase&) override
        {
            m_consumedFrameCount.fetch_add(1, std::memory_order_release);
            m_retirementEntryCount.store(1, std::memory_order_release);
            m_noPendingCompletionWaitObserved.store(false,
                                                    std::memory_order_release);
            RenderRuntimeResult result = MakeRunningResult();
            result.frameSequence = packet.GetHeader().sequence;
            return result;
        }

        void PollCompletion() override
        {
            m_completionPollCount.fetch_add(1, std::memory_order_release);
        }

        void RetireCompleted() override
        {
            // The test arms completion after the frame has presented. A
            // following idle wake must observe and retire it without another
            // ConsumeFrame call.
            if (m_completionReady.load(std::memory_order_acquire))
            {
                m_retirementEntryCount.store(0, std::memory_order_release);
            }
        }

        [[nodiscard]] bool HasPendingCompletionWork() const noexcept override
        {
            const bool pending =
                m_retirementEntryCount.load(std::memory_order_acquire) != 0U;
            if (!pending)
            {
                m_noPendingCompletionWaitObserved.store(
                    true, std::memory_order_release);
            }
            return pending;
        }

        void PopulateCompletionDiagnostics(
            RenderDiagnosticsSnapshot& diagnostics) const override
        {
            diagnostics.retirement.entryCount =
                m_retirementEntryCount.load(std::memory_order_acquire);
        }

        RenderShutdownResult Shutdown(RenderTeardownMode) noexcept override
        {
            RenderShutdownResult result;
            result.code = RenderShutdownCode::Completed;
            result.backend = m_backend;
            result.surfaceGeneration = m_surfaceGeneration;
            return result;
        }

        [[nodiscard]] uint32 GetConsumedFrameCount() const noexcept
        {
            return m_consumedFrameCount.load(std::memory_order_acquire);
        }

        [[nodiscard]] uint32 GetCompletionPollCount() const noexcept
        {
            return m_completionPollCount.load(std::memory_order_acquire);
        }

        void ArmCompletion() noexcept
        {
            m_completionReady.store(true, std::memory_order_release);
        }

        [[nodiscard]] bool HasObservedNoPendingCompletionWait() const noexcept
        {
            return m_noPendingCompletionWaitObserved.load(
                std::memory_order_acquire);
        }

    private:
        [[nodiscard]] RenderRuntimeResult MakeRunningResult() const
        {
            RenderRuntimeResult result;
            result.code = RenderRuntimeCode::Running;
            result.backend = m_backend;
            result.surfaceGeneration = m_surfaceGeneration;
            return result;
        }

        std::atomic<uint32> m_consumedFrameCount = 0;
        std::atomic<uint32> m_completionPollCount = 0;
        std::atomic<uint32> m_retirementEntryCount = 0;
        std::atomic<bool> m_completionReady = false;
        mutable std::atomic<bool> m_noPendingCompletionWaitObserved = false;
        RHIBackendType m_backend = RHIBackendType::None;
        uint64 m_surfaceGeneration = 0;
    };

    TEST(RenderThreadRuntimeValidation, PublicResultDefaultsAreExact)
    {
        const RenderFramePublishResult frame;
        EXPECT_EQ(frame.code, RenderFramePublishCode::InvalidPacket);
        EXPECT_EQ(frame.resultClass, RenderResultClass::RecoverableFrame);
        EXPECT_EQ(frame.sequence, 0U);
        EXPECT_EQ(frame.replacedSequence, 0U);

        const RenderResizeResult resize;
        EXPECT_EQ(resize.code, RenderResizeCode::InvalidSurface);
        EXPECT_EQ(resize.resultClass, RenderResultClass::RecoverableFrame);
        EXPECT_EQ(resize.generation, 0U);
        EXPECT_EQ(resize.replacedGeneration, 0U);

        const RenderRuntimeResult runtime;
        EXPECT_EQ(runtime.code, RenderRuntimeCode::None);
        EXPECT_EQ(runtime.resultClass, RenderResultClass::Success);
        EXPECT_EQ(runtime.lifecycle, RenderLifecycleState::Stopped);
        EXPECT_EQ(runtime.executor, RenderExecutorKind::None);
        EXPECT_EQ(runtime.terminalCause, RenderTerminalCause::None);
        EXPECT_EQ(runtime.teardownMode, RenderTeardownMode::None);
        EXPECT_EQ(runtime.backend, RHIBackendType::None);
        EXPECT_EQ(runtime.frameSequence, 0U);
        EXPECT_EQ(runtime.requestSequence, 0U);
        EXPECT_FALSE(runtime.assetId.IsValid());
        EXPECT_FALSE(runtime.handle.IsValid());
        EXPECT_EQ(runtime.surfaceGeneration, 0U);
        EXPECT_EQ(runtime.nativeError, 0U);
        EXPECT_TRUE(runtime.message.empty());

        const RenderShutdownResult shutdown;
        EXPECT_EQ(shutdown.code, RenderShutdownCode::None);
        EXPECT_EQ(shutdown.resultClass, RenderResultClass::Success);
        EXPECT_EQ(shutdown.lifecycle, RenderLifecycleState::Stopped);
        EXPECT_EQ(shutdown.terminalCause, RenderTerminalCause::None);
        EXPECT_EQ(shutdown.teardownMode, RenderTeardownMode::None);
        EXPECT_EQ(shutdown.backend, RHIBackendType::None);
        EXPECT_EQ(shutdown.lastSubmittedFrameSequence, 0U);
        EXPECT_EQ(shutdown.surfaceGeneration, 0U);
        EXPECT_EQ(shutdown.nativeError, 0U);
        EXPECT_TRUE(shutdown.message.empty());
    }

    TEST(RenderThreadRuntimeValidation, ExactOutcomeMappingsRejectUnknownValues)
    {
        EXPECT_EQ(ClassifyRenderFramePublishCode(RenderFramePublishCode::Accepted),
                  RenderResultClass::Success);
        EXPECT_EQ(ClassifyRenderFramePublishCode(RenderFramePublishCode::ReplacedOlder),
                  RenderResultClass::ExpectedPressure);
        EXPECT_EQ(ClassifyRenderFramePublishCode(RenderFramePublishCode::InvalidPacket),
                  RenderResultClass::RecoverableFrame);
        EXPECT_EQ(ClassifyRenderFramePublishCode(RenderFramePublishCode::OutOfOrder),
                  RenderResultClass::RecoverableFrame);
        EXPECT_EQ(ClassifyRenderFramePublishCode(RenderFramePublishCode::ShuttingDown),
                  RenderResultClass::ExpectedPressure);
        EXPECT_EQ(ClassifyRenderFramePublishCode(RenderFramePublishCode::NotRunning),
                  RenderResultClass::ExpectedPressure);
        EXPECT_FALSE(IsDeclaredRenderFramePublishCode(static_cast<RenderFramePublishCode>(255)));

        EXPECT_EQ(ClassifyRenderResizeCode(RenderResizeCode::Accepted), RenderResultClass::Success);
        EXPECT_EQ(ClassifyRenderResizeCode(RenderResizeCode::CoalescedOlder), RenderResultClass::ExpectedPressure);
        EXPECT_EQ(ClassifyRenderResizeCode(RenderResizeCode::StaleGeneration), RenderResultClass::RecoverableFrame);
        EXPECT_EQ(ClassifyRenderResizeCode(RenderResizeCode::InvalidSurface), RenderResultClass::RecoverableFrame);
        EXPECT_EQ(ClassifyRenderResizeCode(RenderResizeCode::ShuttingDown), RenderResultClass::ExpectedPressure);
        EXPECT_EQ(ClassifyRenderResizeCode(RenderResizeCode::NotRunning), RenderResultClass::ExpectedPressure);
        EXPECT_FALSE(IsDeclaredRenderResizeCode(static_cast<RenderResizeCode>(255)));

        EXPECT_FALSE(IsDeclaredRenderRuntimeCode(static_cast<RenderRuntimeCode>(255)));
        EXPECT_FALSE(IsDeclaredRenderShutdownCode(static_cast<RenderShutdownCode>(255)));
    }

    TEST(RenderThreadRuntimeValidation, RuntimeCodeMappingsAndNativeContextAreExact)
    {
        struct Mapping
        {
            RenderRuntimeCode code;
            RenderResultClass resultClass;
            RenderLifecycleState lifecycle;
            RenderTerminalCause terminalCause;
            RenderTeardownMode teardownMode;
        };
        const std::array mappings{
            Mapping{RenderRuntimeCode::None, RenderResultClass::Success, RenderLifecycleState::Stopped, RenderTerminalCause::None, RenderTeardownMode::None},
            Mapping{RenderRuntimeCode::Running, RenderResultClass::Success, RenderLifecycleState::Running, RenderTerminalCause::None, RenderTeardownMode::None},
            Mapping{RenderRuntimeCode::StopRequested, RenderResultClass::Success, RenderLifecycleState::StopRequested, RenderTerminalCause::NormalStop, RenderTeardownMode::NormalDrain},
            Mapping{RenderRuntimeCode::Stopped, RenderResultClass::Success, RenderLifecycleState::Stopped, RenderTerminalCause::NormalStop, RenderTeardownMode::NormalDrain},
            Mapping{RenderRuntimeCode::InvalidConfiguration, RenderResultClass::RuntimeFatal, RenderLifecycleState::Failed, RenderTerminalCause::StartupFailure, RenderTeardownMode::NormalDrain},
            Mapping{RenderRuntimeCode::InvalidSurface, RenderResultClass::RuntimeFatal, RenderLifecycleState::Failed, RenderTerminalCause::StartupFailure, RenderTeardownMode::NormalDrain},
            Mapping{RenderRuntimeCode::ExecutorStartFailed, RenderResultClass::RuntimeFatal, RenderLifecycleState::Failed, RenderTerminalCause::StartupFailure, RenderTeardownMode::NormalDrain},
            Mapping{RenderRuntimeCode::DeviceCreationFailed, RenderResultClass::RuntimeFatal, RenderLifecycleState::Failed, RenderTerminalCause::StartupFailure, RenderTeardownMode::NormalDrain},
            Mapping{RenderRuntimeCode::SurfaceCreationFailed, RenderResultClass::RuntimeFatal, RenderLifecycleState::Failed, RenderTerminalCause::StartupFailure, RenderTeardownMode::NormalDrain},
            Mapping{RenderRuntimeCode::RenderGraphValidationFailed, RenderResultClass::FrameFatal, RenderLifecycleState::Running, RenderTerminalCause::None, RenderTeardownMode::None},
            Mapping{RenderRuntimeCode::DeviceLost, RenderResultClass::RuntimeFatal, RenderLifecycleState::Failed, RenderTerminalCause::DeviceLost, RenderTeardownMode::DeviceLostTeardown},
            Mapping{RenderRuntimeCode::UnhandledException, RenderResultClass::RuntimeFatal, RenderLifecycleState::Failed, RenderTerminalCause::UnhandledException, RenderTeardownMode::NormalDrain},
            Mapping{RenderRuntimeCode::OwnershipViolation, RenderResultClass::RuntimeFatal, RenderLifecycleState::Failed, RenderTerminalCause::OwnershipViolation, RenderTeardownMode::NormalDrain},
            Mapping{RenderRuntimeCode::StartupTimedOut, RenderResultClass::RuntimeFatal, RenderLifecycleState::Failed, RenderTerminalCause::WatchdogTimeout, RenderTeardownMode::FatalTimeout},
            Mapping{RenderRuntimeCode::ShutdownTimedOut, RenderResultClass::RuntimeFatal, RenderLifecycleState::Failed, RenderTerminalCause::WatchdogTimeout, RenderTeardownMode::FatalTimeout}};

        for (const Mapping& mapping : mappings)
        {
            SCOPED_TRACE(static_cast<uint32>(mapping.code));
            auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
            probe->startupCode = mapping.code;
            probe->startupNativeError = 73U;
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::InlineTest,
                CreateInlineRenderExecutor(),
                CreateRecordingRenderFrameConsumer(probe));
            const RenderRuntimeResult result = runtime.Start();
            EXPECT_EQ(result.code, mapping.code);
            EXPECT_EQ(result.resultClass, mapping.resultClass);
            EXPECT_EQ(result.lifecycle, mapping.lifecycle);
            EXPECT_EQ(result.terminalCause, mapping.terminalCause);
            EXPECT_EQ(result.teardownMode, mapping.teardownMode);
            EXPECT_EQ(result.executor, RenderExecutorKind::InlineTest);
            EXPECT_EQ(result.backend, RHIBackendType::DX11);
            EXPECT_EQ(result.surfaceGeneration, 1U);
            EXPECT_EQ(result.nativeError, 73U);
            if (mapping.code == RenderRuntimeCode::Running)
            {
                EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
            }
        }
    }

    TEST(RenderThreadRuntimeValidation, ShutdownCodeMappingsAndNativeContextAreExact)
    {
        struct Mapping
        {
            RenderShutdownCode code;
            RenderResultClass resultClass;
            RenderLifecycleState lifecycle;
            RenderTerminalCause terminalCause;
            RenderTeardownMode teardownMode;
        };
        const std::array mappings{
            Mapping{RenderShutdownCode::None, RenderResultClass::Success, RenderLifecycleState::Stopped, RenderTerminalCause::None, RenderTeardownMode::None},
            Mapping{RenderShutdownCode::Completed, RenderResultClass::Success, RenderLifecycleState::Stopped, RenderTerminalCause::NormalStop, RenderTeardownMode::NormalDrain},
            Mapping{RenderShutdownCode::AlreadyStopped, RenderResultClass::Success, RenderLifecycleState::Stopped, RenderTerminalCause::NormalStop, RenderTeardownMode::None},
            Mapping{RenderShutdownCode::DeviceLost, RenderResultClass::RuntimeFatal, RenderLifecycleState::Failed, RenderTerminalCause::DeviceLost, RenderTeardownMode::DeviceLostTeardown},
            Mapping{RenderShutdownCode::TimedOut, RenderResultClass::RuntimeFatal, RenderLifecycleState::Failed, RenderTerminalCause::WatchdogTimeout, RenderTeardownMode::FatalTimeout},
            Mapping{RenderShutdownCode::ExecutorJoinFailed, RenderResultClass::RuntimeFatal, RenderLifecycleState::Failed, RenderTerminalCause::ExecutorFailure, RenderTeardownMode::FatalTimeout}};

        for (const Mapping& mapping : mappings)
        {
            SCOPED_TRACE(static_cast<uint32>(mapping.code));
            auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
            probe->shutdownCode = mapping.code;
            probe->shutdownNativeError = 91U;
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::InlineTest,
                CreateInlineRenderExecutor(),
                CreateRecordingRenderFrameConsumer(probe));
            ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
            const RenderShutdownResult result = runtime.Stop();
            EXPECT_EQ(result.code, mapping.code);
            EXPECT_EQ(result.resultClass, mapping.resultClass);
            EXPECT_EQ(result.lifecycle, mapping.lifecycle);
            EXPECT_EQ(result.terminalCause, mapping.terminalCause);
            EXPECT_EQ(result.teardownMode, mapping.teardownMode);
            EXPECT_EQ(result.backend, RHIBackendType::DX11);
            EXPECT_EQ(result.surfaceGeneration, 1U);
            EXPECT_EQ(result.nativeError, 91U);
        }
    }

    TEST(RenderThreadRuntimeValidation,
         CompletedShutdownRemainsFirstWinnerAcrossRepeatedStop)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        const RenderShutdownResult first = runtime.Stop();
        const RenderShutdownResult second = runtime.Stop();

        EXPECT_EQ(first.code, RenderShutdownCode::Completed);
        EXPECT_EQ(second.code, RenderShutdownCode::Completed);
        EXPECT_EQ(runtime.GetLastShutdownResult().code,
                  RenderShutdownCode::Completed);
        EXPECT_EQ(second.terminalCause, RenderTerminalCause::NormalStop);
        EXPECT_EQ(second.teardownMode, RenderTeardownMode::NormalDrain);
        const RenderFailureDiagnostics failure =
            runtime.GetDiagnosticsSnapshot().lastFailure;
        EXPECT_FALSE(failure.available);
        EXPECT_EQ(failure.shutdown.code, RenderShutdownCode::None);
        EXPECT_TRUE(failure.context.empty());
    }

    TEST(RenderThreadRuntimeValidation,
         StartupPublishesDeviceIdentityBeforeFirstFrame)
    {
        auto consumer = std::make_unique<StartupIdentityFrameConsumer>();
        StartupIdentityFrameConsumer* consumerProbe = consumer.get();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX12;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            std::move(consumer));

        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        const RenderDiagnosticsSnapshot diagnostics =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(diagnostics.lifecycle, RenderLifecycleState::Running);
        EXPECT_EQ(diagnostics.adapterName, "startup-adapter");
        EXPECT_EQ(diagnostics.driverVersion, "startup-driver");
        EXPECT_EQ(consumerProbe->GetPopulateDiagnosticsCount(), 1U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         ConsumerValueDiagnosticsArePublishedAfterFrameConsumption)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->frameDiagnostics.available = true;
        probe->frameDiagnostics.frameSequence = 7;
        probe->frameDiagnostics.rendered = true;
        probe->frameDiagnostics.renderGraphTotalPasses = 11;
        probe->frameDiagnostics.visibleObjectCount = 3;
        probe->frameDiagnostics.sceneWork.available = true;
        probe->frameDiagnostics.sceneWork.incrementalUpdateCount = 4;
        probe->frameDiagnostics.sceneWork.lastRebuiltObjectCount = 10;
        probe->frameDiagnostics.sceneWork.drawPacketHitCount = 27;
        probe->frameDiagnostics.sceneWork.drawPacketBuildCount = 3;
        probe->frameDiagnostics.gpuDrivenCulling
            .canonicalInstanceUploadWork.cpuCopiedPayloadBytes = 96;
        probe->frameDiagnostics.gpuDrivenCulling
            .canonicalInstanceUploadWork.committedPayloadBytes = 96;
        probe->frameDiagnostics.gpuDrivenCulling
            .canonicalInstanceUploadWork.mappedRangeCount = 2;
        probe->frameDiagnostics.gpuDrivenCulling
            .canonicalInstanceUploadWork.committedRangeCount = 2;
        probe->frameDiagnostics.gpuDrivenCulling
            .canonicalInstanceUploadWork.hostVisibilitySynchronizedBytes =
            DiagnosticValue<uint64>::Available(128);
        probe->frameDiagnostics.gpuScene.uploadWork.cpuCopiedPayloadBytes = 64;
        probe->frameDiagnostics.gpuScene.uploadWork.committedPayloadBytes = 64;
        probe->frameDiagnostics.gpuScene.uploadWork.gpuCopyBytes = 64;
        probe->frameDiagnostics.gpuScene.uploadWork.gpuCopyRangeCount = 1;

        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(7)).code,
                  RenderFramePublishCode::Accepted);

        const RenderDiagnosticsSnapshot diagnostics =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(diagnostics.lastPresentedFrameSequence, 7U);
        EXPECT_TRUE(diagnostics.frameFeatures.available);
        EXPECT_EQ(diagnostics.frameFeatures.frameSequence, 7U);
        EXPECT_TRUE(diagnostics.frameFeatures.rendered);
        EXPECT_EQ(diagnostics.frameFeatures.renderGraphTotalPasses, 11U);
        EXPECT_EQ(diagnostics.frameFeatures.visibleObjectCount, 3U);
        EXPECT_TRUE(diagnostics.frameFeatures.sceneWork.available);
        EXPECT_EQ(
            diagnostics.frameFeatures.sceneWork.incrementalUpdateCount, 4U);
        EXPECT_EQ(
            diagnostics.frameFeatures.sceneWork.lastRebuiltObjectCount, 10U);
        EXPECT_EQ(
            diagnostics.frameFeatures.sceneWork.drawPacketHitCount, 27U);
        EXPECT_EQ(
            diagnostics.frameFeatures.sceneWork.drawPacketBuildCount, 3U);
        const RenderUploadWorkDiagnostics& canonicalWork = diagnostics
            .frameFeatures.gpuDrivenCulling.canonicalInstanceUploadWork;
        EXPECT_EQ(canonicalWork.cpuCopiedPayloadBytes, 96U);
        EXPECT_EQ(canonicalWork.committedPayloadBytes, 96U);
        EXPECT_EQ(canonicalWork.mappedRangeCount, 2U);
        EXPECT_EQ(canonicalWork.committedRangeCount, 2U);
        ASSERT_TRUE(canonicalWork.hostVisibilitySynchronizedBytes.IsAvailable());
        EXPECT_EQ(*canonicalWork.hostVisibilitySynchronizedBytes.GetValue(),
                  128U);
        EXPECT_EQ(diagnostics.frameFeatures.gpuScene.uploadWork.gpuCopyBytes,
                  64U);
        EXPECT_EQ(diagnostics.frameFeatures.gpuScene.uploadWork.gpuCopyRangeCount,
                  1U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         UnpresentedSceneMutationSurvivesAViewOnlyRetry)
    {
        auto consumer = std::make_unique<PresentingSceneConsumer>();
        auto* presentation = consumer.get();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config, MakeSurface(), RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(), std::move(consumer));
        ASSERT_EQ(RenderRuntimeCode::Running, runtime.Start().code);
        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakePacket(1)).code);
        const auto first =
            runtime.GetDiagnosticsSnapshot().mutationEvidence.presentedScene;
        ASSERT_TRUE(first.IsValid());

        presentation->present = false;
        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakeSkyDelta(2, 2)).code);
        const auto skipped = runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(2U, skipped.lastSubmittedFrameSequence);
        EXPECT_EQ(1U, skipped.lastPresentedFrameSequence);

        presentation->present = true;
        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakeViewOnlyPacket(3, 2)).code);
        const auto committed =
            runtime.GetDiagnosticsSnapshot().mutationEvidence.presentedScene;
        EXPECT_EQ(RenderShutdownCode::Completed, runtime.Stop().code);
        ASSERT_TRUE(committed.IsValid());
        EXPECT_EQ(first.databaseInstanceId, committed.databaseInstanceId);
        EXPECT_EQ(3U, committed.completedPresentedFrameSequence);
        EXPECT_EQ(1U, committed.baseSceneRevision);
        EXPECT_EQ(2U, committed.appliedSceneRevision);
        EXPECT_EQ(RenderSceneDatabaseTransition::Incremental,
                  committed.databaseTransition);
        EXPECT_EQ(1U, committed.mutations.sky.upsertCount);
        EXPECT_NE(0U, committed.canonicalMutationDigest);
    }

    TEST(RenderThreadRuntimeValidation,
         FailedFirstPresentationAndMultipleUpdatesUseTheActualAppliedRevision)
    {
        auto consumer = std::make_unique<PresentingSceneConsumer>();
        auto* presentation = consumer.get();
        presentation->present = false;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config, MakeSurface(), RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(), std::move(consumer));
        ASSERT_EQ(RenderRuntimeCode::Running, runtime.Start().code);

        RenderSceneDatabase reference;
        for (uint64 revision = 1; revision <= 3; ++revision)
        {
            auto packet = revision == 1 ? MakePacket(1) : MakeSkyDelta(revision, revision);
            ASSERT_TRUE(reference.Apply(*packet.sceneUpdate).IsApplied());
            ASSERT_EQ(RenderFramePublishCode::Accepted,
                      PublishFrame(runtime, std::move(packet)).code);
        }
        EXPECT_EQ(0U, runtime.GetDiagnosticsSnapshot().lastPresentedFrameSequence);
        presentation->present = true;
        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakeViewOnlyPacket(4, 2)).code);
        const auto receipt =
            runtime.GetDiagnosticsSnapshot().mutationEvidence.presentedScene;
        ASSERT_TRUE(receipt.IsValid());
        EXPECT_EQ(RenderSceneDatabaseTransition::FullReset, receipt.databaseTransition);
        EXPECT_EQ(0U, receipt.baseSceneRevision);
        EXPECT_EQ(2U, receipt.requiredSceneRevision);
        EXPECT_EQ(3U, receipt.appliedSceneRevision);
        EXPECT_EQ(3U, receipt.mutations.sky.upsertCount);
        EXPECT_EQ(reference.CollectChangesSince(0).canonicalMutationDigest,
                  receipt.canonicalMutationDigest);

        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakeViewOnlyPacket(5, 3)).code);
        const auto repeated =
            runtime.GetDiagnosticsSnapshot().mutationEvidence.presentedScene;
        EXPECT_EQ(RenderShutdownCode::Completed, runtime.Stop().code);
        ASSERT_TRUE(repeated.IsValid());
        EXPECT_EQ(3U, repeated.baseSceneRevision);
        EXPECT_EQ(RenderSceneDatabaseTransition::None, repeated.databaseTransition);
        EXPECT_EQ(0U, repeated.mutations.sky.upsertCount);
    }

    TEST(RenderThreadRuntimeValidation,
         UnconfirmedHistoryIsBoundedAndResumesOnlyAtARealCheckpoint)
    {
        RenderSceneDatabase database;
        ASSERT_TRUE(database.Apply(*MakePacket(1).sceneUpdate).IsApplied());
        for (uint64 revision = 2; revision <= 257; ++revision)
        {
            ASSERT_TRUE(database.Apply(*MakeSkyDelta(revision, revision).sceneUpdate)
                            .IsApplied());
        }
        // Losing the beginning of a range must never turn it into a reset.
        EXPECT_FALSE(database.CollectChangesSince(0).available);
        const auto tail = database.CollectChangesSince(256);
        ASSERT_TRUE(tail.available);
        EXPECT_FALSE(tail.fullReset);
        EXPECT_EQ(1U, tail.mutationSummary.sky.upsertCount);

        ASSERT_TRUE(database.Apply(*MakePacket(258).sceneUpdate).IsApplied());
        const auto restored = database.CollectChangesSince(0);
        EXPECT_TRUE(restored.available);
        EXPECT_TRUE(restored.fullReset);
        EXPECT_EQ(1U, restored.mutationSummary.sky.upsertCount);
    }

    TEST(RenderThreadRuntimeValidation,
         GapRequestsOneCheckpointWithoutBlockingTheReliableChannel)
    {
        auto consumer = std::make_unique<PresentingSceneConsumer>();
        auto* presentation = consumer.get();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config, MakeSurface(), RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(), std::move(consumer));
        ASSERT_EQ(RenderRuntimeCode::Running, runtime.Start().code);
        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakePacket(1)).code);
        presentation->present = false;
        for (uint64 revision = 2; revision <= 258; ++revision)
        {
            const auto result = PublishFrame(runtime, MakeSkyDelta(revision, revision));
            ASSERT_EQ(RenderFramePublishCode::Accepted, result.code);
            EXPECT_FALSE(result.sceneCheckpointRequested);
        }

        presentation->present = true;
        const auto view = PublishFrame(runtime, MakeViewOnlyPacket(259, 258));
        EXPECT_EQ(RenderFramePublishCode::Accepted, view.code);
        EXPECT_TRUE(view.sceneCheckpointRequested);
        const auto missing = runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(259U, missing.lastPresentedFrameSequence);
        EXPECT_FALSE(missing.mutationEvidence.presentedScene.IsValid());

        const auto reset = PublishFrame(runtime, MakePacket(260));
        EXPECT_FALSE(reset.sceneCheckpointRequested);
        const auto receipt =
            runtime.GetDiagnosticsSnapshot().mutationEvidence.presentedScene;
        ASSERT_TRUE(receipt.IsValid());
        EXPECT_EQ(RenderSceneDatabaseTransition::FullReset, receipt.databaseTransition);
        EXPECT_EQ(260U, receipt.appliedSceneRevision);
        const auto subsequent = PublishFrame(runtime, MakeSkyDelta(261, 261));
        EXPECT_FALSE(subsequent.sceneCheckpointRequested);
        EXPECT_EQ(261U, runtime.GetDiagnosticsSnapshot().lastPresentedFrameSequence);
        EXPECT_EQ(RenderShutdownCode::Completed, runtime.Stop().code);
    }

    TEST(RenderThreadRuntimeValidation,
         DatabaseRejectedCheckpointRequestsANewerFullScene)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config, MakeSurface(), RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(), CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(RenderRuntimeCode::Running, runtime.Start().code);
        RenderPrimitiveSnapshot primitive;
        primitive.objectId = 11;
        primitive.source = {.sceneRuntimeId = 1, .entitySlot = 11, .entityGeneration = 0};
        primitive.mesh = RenderResourceHandle{1, 1};
        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakePacket(1, {primitive})).code);

        // The queue can validate the packet shape, but only the database
        // knows that this render ID is already owned by a different source.
        primitive.source.entitySlot = 12;
        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakePacket(2, {primitive})).code);
        ASSERT_EQ(1U, runtime.GetDiagnosticsSnapshot().lastPresentedFrameSequence);
        const auto retry = PublishFrame(runtime, MakeViewOnlyPacket(3, 2));
        EXPECT_TRUE(retry.sceneCheckpointRequested);
        EXPECT_EQ(1U, runtime.GetDiagnosticsSnapshot().lastPresentedFrameSequence);

        primitive.source.entitySlot = 11;
        const auto reset = PublishFrame(runtime, MakePacket(4, {primitive}));
        EXPECT_FALSE(reset.sceneCheckpointRequested);
        EXPECT_EQ(4U, runtime.GetDiagnosticsSnapshot().lastPresentedFrameSequence);
        EXPECT_FALSE(PublishFrame(runtime, MakeViewOnlyPacket(5, 4))
                         .sceneCheckpointRequested);
        EXPECT_EQ(RenderShutdownCode::Completed, runtime.Stop().code);
    }

    TEST(RenderThreadRuntimeValidation,
         PresentedSceneReceiptPublishesOnlyAfterSuccessfulFrameConsumption)
    {
        auto consumer = std::make_unique<TimingDiagnosticsFrameConsumer>();
        TimingDiagnosticsFrameConsumer* consumerProbe = consumer.get();

        RenderMutationEvidenceDiagnostics firstEvidence;
        firstEvidence.presentedScene.available = true;
        firstEvidence.presentedScene.databaseInstanceId = 9;
        firstEvidence.presentedScene.completedPresentedFrameSequence = 71;
        firstEvidence.presentedScene.requiredSceneRevision = 71;
        firstEvidence.presentedScene.baseSceneRevision = 0;
        firstEvidence.presentedScene.appliedSceneRevision = 71;
        firstEvidence.presentedScene.databaseTransition =
            RenderSceneDatabaseTransition::FullReset;
        firstEvidence.presentedScene.realizationMode =
            RenderSceneRealizationMode::FullRebuild;
        firstEvidence.presentedScene.mutations.primitives.upsertCount = 1;
        firstEvidence.presentedScene.canonicalMutationDigest = 0x1234;
        ASSERT_TRUE(firstEvidence.presentedScene.IsValid());
        consumerProbe->SetMutationEvidence(firstEvidence);
        consumerProbe->SetCpuTiming(71, 71);

        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            std::move(consumer));
        ASSERT_EQ(RenderRuntimeCode::Running, runtime.Start().code);
        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakePacket(71)).code);

        const RenderPresentedSceneReceipt accepted =
            runtime.GetDiagnosticsSnapshot().mutationEvidence.presentedScene;
        ASSERT_TRUE(accepted.IsValid());
        EXPECT_EQ(71U, accepted.completedPresentedFrameSequence);
        EXPECT_EQ(9U, accepted.databaseInstanceId);

        RenderMutationEvidenceDiagnostics rejectedEvidence = firstEvidence;
        rejectedEvidence.presentedScene.completedPresentedFrameSequence = 72;
        rejectedEvidence.presentedScene.requiredSceneRevision = 72;
        rejectedEvidence.presentedScene.appliedSceneRevision = 72;
        rejectedEvidence.presentedScene.canonicalMutationDigest = 0x5678;
        consumerProbe->SetMutationEvidence(rejectedEvidence);
        consumerProbe->SetFrameResult(
            RenderRuntimeCode::RenderGraphValidationFailed);
        static_cast<void>(PublishFrame(runtime, MakePacket(72)));

        const RenderPresentedSceneReceipt retained =
            runtime.GetDiagnosticsSnapshot().mutationEvidence.presentedScene;
        ASSERT_TRUE(retained.IsValid());
        EXPECT_EQ(71U, retained.completedPresentedFrameSequence);
        EXPECT_EQ(0x1234U, retained.canonicalMutationDigest);

        rejectedEvidence.presentedScene.completedPresentedFrameSequence = 73;
        rejectedEvidence.presentedScene.requiredSceneRevision = 73;
        rejectedEvidence.presentedScene.appliedSceneRevision = 73;
        consumerProbe->SetMutationEvidence(rejectedEvidence);
        consumerProbe->SetCpuTiming(73, 73);
        consumerProbe->SetFrameResult(RenderRuntimeCode::Running,
                                      /*submissionNotPresented=*/true);
        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakePacket(73)).code);

        const RenderDiagnosticsSnapshot skipped =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(RenderLifecycleState::Running, skipped.lifecycle);
        EXPECT_EQ(73U, skipped.lastAppliedFrameSequence);
        EXPECT_EQ(73U, skipped.lastSubmittedFrameSequence);
        EXPECT_EQ(71U, skipped.lastPresentedFrameSequence);
        EXPECT_EQ(71U, skipped.sceneValues.frameSequence);
        ASSERT_TRUE(skipped.cpuFrameTiming.phases.IsAvailable());
        EXPECT_EQ(71U, skipped.cpuFrameTiming.sourceFrameSequence);
        EXPECT_EQ(71U, skipped.mutationEvidence.presentedScene
                           .completedPresentedFrameSequence);
        EXPECT_EQ(0x1234U, skipped.mutationEvidence.presentedScene
                               .canonicalMutationDigest);

        RenderMutationEvidenceDiagnostics retryEvidence = firstEvidence;
        retryEvidence.presentedScene.completedPresentedFrameSequence = 74;
        retryEvidence.presentedScene.requiredSceneRevision = 74;
        retryEvidence.presentedScene.baseSceneRevision = 71;
        retryEvidence.presentedScene.appliedSceneRevision = 74;
        retryEvidence.presentedScene.databaseTransition =
            RenderSceneDatabaseTransition::Incremental;
        retryEvidence.presentedScene.realizationMode =
            RenderSceneRealizationMode::StaticReuse;
        retryEvidence.presentedScene.mutations = {};
        retryEvidence.presentedScene.mutations.sky.upsertCount = 1;
        retryEvidence.presentedScene.canonicalMutationDigest = 0x9ABC;
        ASSERT_TRUE(retryEvidence.presentedScene.IsValid());
        consumerProbe->SetMutationEvidence(retryEvidence);
        consumerProbe->SetCpuTiming(74, 74);
        consumerProbe->SetFrameResult(RenderRuntimeCode::Running);
        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakePacket(74)).code);

        const RenderDiagnosticsSnapshot recovered =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(74U, recovered.lastAppliedFrameSequence);
        EXPECT_EQ(74U, recovered.lastSubmittedFrameSequence);
        EXPECT_EQ(74U, recovered.lastPresentedFrameSequence);
        EXPECT_EQ(74U, recovered.cpuFrameTiming.sourceFrameSequence);
        const RenderPresentedSceneReceipt retried =
            recovered.mutationEvidence.presentedScene;
        ASSERT_TRUE(retried.IsValid());
        EXPECT_EQ(74U, retried.completedPresentedFrameSequence);
        EXPECT_EQ(71U, retried.baseSceneRevision);
        EXPECT_EQ(74U, retried.appliedSceneRevision);
        EXPECT_EQ(RenderSceneDatabaseTransition::Incremental,
                  retried.databaseTransition);
        EXPECT_EQ(RenderSceneRealizationMode::StaticReuse,
                  retried.realizationMode);
        EXPECT_EQ(1U, retried.mutations.sky.upsertCount);
        EXPECT_EQ(0x9ABCU, retried.canonicalMutationDigest);
        EXPECT_EQ(RenderShutdownCode::Completed, runtime.Stop().code);
    }

    TEST(RenderThreadRuntimeValidation, TraceHandoffBelongsToTheLastPresentedPacket)
    {
        auto consumer = std::make_unique<TimingDiagnosticsFrameConsumer>();
        auto* probe = consumer.get();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX12;
        config.captureGraphSetupTiming = true;
        RenderThreadRuntime runtime(config, MakeSurface(), RenderExecutorKind::InlineTest,
                                    CreateInlineRenderExecutor(), std::move(consumer));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        probe->SetCpuTiming(1, 1);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(1)).code, RenderFramePublishCode::Accepted);
        const auto first = runtime.GetDiagnosticsSnapshot().cpuFrameTiming;
        ASSERT_TRUE(first.phases.IsAvailable());
        ASSERT_TRUE(first.phases.GetValue()->handoff.has_value());

        probe->SetCpuTiming(2, 2);
        probe->SetFrameResult(RenderRuntimeCode::Running, true);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(2)).code, RenderFramePublishCode::Accepted);
        const auto skipped = runtime.GetDiagnosticsSnapshot().cpuFrameTiming;
        EXPECT_EQ(skipped.sourceFrameSequence, 1U);
        ASSERT_TRUE(skipped.phases.IsAvailable());
        ASSERT_TRUE(skipped.phases.GetValue()->handoff.has_value());
        EXPECT_EQ(skipped.phases.GetValue()->handoff->publishToAcquireNs,
                  first.phases.GetValue()->handoff->publishToAcquireNs);
        EXPECT_EQ(skipped.phases.GetValue()->handoff->acquireToConsumeNs,
                  first.phases.GetValue()->handoff->acquireToConsumeNs);

        probe->SetCpuTiming(3, 3);
        probe->SetFrameResult(RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(3)).code, RenderFramePublishCode::Accepted);
        const auto recovered = runtime.GetDiagnosticsSnapshot().cpuFrameTiming;
        EXPECT_EQ(recovered.sourceFrameSequence, 3U);
        ASSERT_TRUE(recovered.phases.IsAvailable());
        EXPECT_TRUE(recovered.phases.GetValue()->handoff.has_value());
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         CompletedFrameTimingSeparatesCpuSuccessFromDelayedGpuCompletion)
    {
        auto consumer = std::make_unique<TimingDiagnosticsFrameConsumer>();
        TimingDiagnosticsFrameConsumer* consumerProbe = consumer.get();
        // Zero-valued phases remain valid when the consumer supplies the exact
        // completed frame and RenderScene provenance.
        consumerProbe->SetCpuTiming(8101, 8101);
        consumerProbe->SetGpuTiming(8099, 42);

        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX12;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            std::move(consumer));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(8101)).code,
                  RenderFramePublishCode::Accepted);

        const RenderDiagnosticsSnapshot accepted =
            runtime.GetDiagnosticsSnapshot();
        ASSERT_TRUE(accepted.cpuFrameTiming.phases.IsAvailable());
        EXPECT_FALSE(accepted.cpuFrameTiming.phases.GetValue()->handoff.has_value());
        EXPECT_EQ(accepted.cpuFrameTiming.sourceFrameSequence, 8101U);
        EXPECT_EQ(accepted.cpuFrameTiming.requiredSceneRevision, 8101U);
        EXPECT_EQ(accepted.cpuFrameTiming.appliedSceneRevision, 8101U);
        EXPECT_TRUE(accepted.sceneValues.available);
        EXPECT_EQ(accepted.cpuFrameTiming.sourceFrameSequence,
                  accepted.lastPresentedFrameSequence);
        EXPECT_EQ(accepted.cpuFrameTiming.requiredSceneRevision,
                  accepted.sceneValues.requiredSceneRevision);
        EXPECT_EQ(accepted.cpuFrameTiming.appliedSceneRevision,
                  accepted.sceneValues.appliedSceneRevision);
        EXPECT_EQ(accepted.cpuFrameTiming.phases.GetValue()
                      ->frameApply,
                  0U);
        EXPECT_EQ(accepted.cpuFrameTiming.phases.GetValue()
                      ->frameBeginAcquire,
                  0U);
        EXPECT_EQ(accepted.cpuFrameTiming.phases.GetValue()
                      ->renderPrepare,
                  3U);
        EXPECT_TRUE(accepted.gpuFrameTiming
                        .terminalCriticalPathMilliseconds.IsAvailable());
        EXPECT_DOUBLE_EQ(*accepted.gpuFrameTiming
                              .terminalCriticalPathMilliseconds.GetValue(),
                         0.0);
        EXPECT_EQ(accepted.gpuFrameTiming.sourceFrameSequence, 8099U);
        EXPECT_EQ(accepted.gpuFrameTiming.completionValue, 42U);
        EXPECT_GT(consumerProbe->GetCompletionDiagnosticsCount(), 0U);

        consumerProbe->SetFrameResult(
            RenderRuntimeCode::RenderGraphValidationFailed);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(8102)).code,
                  RenderFramePublishCode::Accepted);
        const RenderDiagnosticsSnapshot rejected =
            runtime.GetDiagnosticsSnapshot();
        ASSERT_TRUE(rejected.cpuFrameTiming.phases.IsAvailable());
        EXPECT_EQ(rejected.cpuFrameTiming.sourceFrameSequence, 8101U);
        EXPECT_EQ(rejected.cpuFrameTiming.requiredSceneRevision, 8101U);
        EXPECT_EQ(rejected.cpuFrameTiming.appliedSceneRevision, 8101U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         CompletedFrameTimingRejectsStaleCpuProvenanceWithoutRelabeling)
    {
        auto consumer = std::make_unique<TimingDiagnosticsFrameConsumer>();
        TimingDiagnosticsFrameConsumer* consumerProbe = consumer.get();
        consumerProbe->SetCpuTiming(7999, 7001);

        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX12;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            std::move(consumer));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(8101)).code,
                  RenderFramePublishCode::Accepted);

        const RenderDiagnosticsSnapshot diagnostics =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_FALSE(diagnostics.cpuFrameTiming.phases.IsAvailable());
        EXPECT_FALSE(diagnostics.cpuFrameTiming.phases.GetReason().empty());
        EXPECT_EQ(diagnostics.cpuFrameTiming.sourceFrameSequence, 0U);
        EXPECT_EQ(diagnostics.cpuFrameTiming.requiredSceneRevision, 0U);
        EXPECT_EQ(diagnostics.cpuFrameTiming.appliedSceneRevision, 0U);
        EXPECT_TRUE(diagnostics.sceneValues.available);
        EXPECT_EQ(diagnostics.sceneValues.frameSequence, 8101U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         NormalShutdownPublishesLastCompletionOnlyGpuTiming)
    {
        auto consumer = std::make_unique<TimingDiagnosticsFrameConsumer>();
        TimingDiagnosticsFrameConsumer* consumerProbe = consumer.get();
        consumerProbe->SetGpuTimingOnShutdown(8123, 73);

        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX12;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            std::move(consumer));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        const RenderDiagnosticsSnapshot beforeShutdown =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_FALSE(beforeShutdown.gpuFrameTiming
                         .terminalCriticalPathMilliseconds.IsAvailable());

        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        const RenderDiagnosticsSnapshot afterShutdown =
            runtime.GetDiagnosticsSnapshot();
        ASSERT_TRUE(afterShutdown.gpuFrameTiming
                        .terminalCriticalPathMilliseconds.IsAvailable());
        EXPECT_EQ(afterShutdown.gpuFrameTiming.sourceFrameSequence, 8123U);
        EXPECT_EQ(afterShutdown.gpuFrameTiming.completionValue, 73U);
    }

    TEST(RenderThreadRuntimeValidation,
         NormalShutdownPublishesFinalNativeValidationCounters)
    {
        auto consumer = std::make_unique<TimingDiagnosticsFrameConsumer>();
        TimingDiagnosticsFrameConsumer* consumerProbe = consumer.get();
        consumerProbe->SetNativeValidationOnShutdown(2, 1);

        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::Vulkan;
        NativeSurfaceDesc surface = MakeSurface();
        surface.backendWindow = 1;
        RenderThreadRuntime runtime(
            config,
            surface,
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            std::move(consumer));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        EXPECT_FALSE(
            runtime.GetDiagnosticsSnapshot().nativeValidation.available);

        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        const RenderNativeValidationDiagnostics& finalNative =
            runtime.GetDiagnosticsSnapshot().nativeValidation;
        EXPECT_TRUE(finalNative.available);
        EXPECT_TRUE(finalNative.enabled);
        EXPECT_TRUE(finalNative.readComplete);
        EXPECT_EQ(finalNative.messageCount, 3U);
        EXPECT_EQ(finalNative.errorCount, 2U);
        EXPECT_EQ(finalNative.corruptionCount, 1U);
    }

    TEST(RenderThreadRuntimeValidation,
         FatalShutdownPublishesFinalNativeValidationCounters)
    {
        auto consumer = std::make_unique<TimingDiagnosticsFrameConsumer>();
        TimingDiagnosticsFrameConsumer* consumerProbe = consumer.get();
        consumerProbe->SetNativeValidationOnShutdown(4, 2);
        consumerProbe->SetFrameResult(RenderRuntimeCode::OwnershipViolation);

        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::Vulkan;
        NativeSurfaceDesc surface = MakeSurface();
        surface.backendWindow = 1;
        RenderThreadRuntime runtime(
            config,
            surface,
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            std::move(consumer));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        ASSERT_EQ(PublishFrame(runtime, MakePacket(8124)).code,
                  RenderFramePublishCode::Accepted);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::OwnershipViolation);
        EXPECT_EQ(runtime.GetLastRuntimeResult().lifecycle,
                  RenderLifecycleState::Failed);

        const RenderNativeValidationDiagnostics& finalNative =
            runtime.GetDiagnosticsSnapshot().nativeValidation;
        EXPECT_TRUE(finalNative.available);
        EXPECT_TRUE(finalNative.enabled);
        EXPECT_TRUE(finalNative.readComplete);
        EXPECT_EQ(finalNative.messageCount, 6U);
        EXPECT_EQ(finalNative.errorCount, 4U);
        EXPECT_EQ(finalNative.corruptionCount, 2U);
    }

    TEST(RenderThreadRuntimeValidation,
         SurfaceNotReadySkipsFrameWithoutPublishingOrSubmitting)
    {
        auto consumer = std::make_unique<TimingDiagnosticsFrameConsumer>();
        TimingDiagnosticsFrameConsumer* consumerProbe = consumer.get();
        consumerProbe->SetFrameResult(RenderRuntimeCode::SurfaceNotReady);

        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX12;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            std::move(consumer));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(8127)).code,
                  RenderFramePublishCode::Accepted);

        const RenderDiagnosticsSnapshot skipped =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(runtime.GetLastRuntimeResult().code, RenderRuntimeCode::Running);
        EXPECT_FALSE(skipped.lastFailure.available);
        EXPECT_EQ(skipped.lastAcquiredFrameSequence, 8127U);
        EXPECT_EQ(skipped.lastUnpresentedFrameSequence, 8127U);
        EXPECT_EQ(skipped.lastAppliedFrameSequence, 0U);
        EXPECT_EQ(skipped.lastSubmittedFrameSequence, 0U);
        EXPECT_EQ(skipped.lastPresentedFrameSequence, 0U);

        consumerProbe->SetFrameResult(RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(8128)).code,
                  RenderFramePublishCode::Accepted);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().lastPresentedFrameSequence,
                  8128U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         FailedPresentationRetainsSubmittedFrameInTerminalDiagnostics)
    {
        auto consumer = std::make_unique<TimingDiagnosticsFrameConsumer>();
        TimingDiagnosticsFrameConsumer* consumerProbe = consumer.get();

        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX12;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            std::move(consumer));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(8125)).code,
                  RenderFramePublishCode::Accepted);
        consumerProbe->SetFrameResult(RenderRuntimeCode::DeviceLost,
                                      /*submissionNotPresented=*/true);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(8126)).code,
                  RenderFramePublishCode::Accepted);

        const RenderRuntimeResult terminal = runtime.GetLastRuntimeResult();
        EXPECT_EQ(terminal.code, RenderRuntimeCode::DeviceLost);
        EXPECT_TRUE(terminal.submissionNotPresented);
        const RenderDiagnosticsSnapshot diagnostics =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(diagnostics.lastAppliedFrameSequence, 8126U);
        EXPECT_EQ(diagnostics.lastSubmittedFrameSequence, 8126U);
        EXPECT_EQ(diagnostics.lastUnpresentedFrameSequence, 8126U);
        EXPECT_EQ(diagnostics.lastPresentedFrameSequence, 8125U);
        EXPECT_EQ(diagnostics.sceneValues.frameSequence, 8125U);
    }

    TEST(RenderThreadRuntimeValidation,
         CompletionOnlyWakeRetiresDelayedFenceWithoutConsumingAnotherFrame)
    {
        auto consumer = std::make_unique<DelayedRetirementFrameConsumer>();
        DelayedRetirementFrameConsumer* consumerProbe = consumer.get();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            std::move(consumer));

        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(8127)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 8127));
        ASSERT_EQ(consumerProbe->GetConsumedFrameCount(), 1U);
        ASSERT_EQ(runtime.GetDiagnosticsSnapshot().retirement.entryCount, 1U);

        const uint32 pollsBefore = consumerProbe->GetCompletionPollCount();
        consumerProbe->ArmCompletion();
        ASSERT_TRUE(runtime.RequestCompletionPump());
        EXPECT_EQ(PublishFrame(runtime, MakePacket(8128)).code,
                  RenderFramePublishCode::ShuttingDown);
        const auto deadline =
            std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (std::chrono::steady_clock::now() < deadline &&
               runtime.GetDiagnosticsSnapshot().retirement.entryCount != 0)
        {
            std::this_thread::sleep_for(1ms);
        }

        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().retirement.entryCount, 0U);
        EXPECT_GT(consumerProbe->GetCompletionPollCount(), pollsBefore);
        EXPECT_EQ(consumerProbe->GetConsumedFrameCount(), 1U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         PendingCompletionProgressesWithoutRequestAndIdleWaitDoesNotSpin)
    {
        auto consumer = std::make_unique<DelayedRetirementFrameConsumer>();
        DelayedRetirementFrameConsumer* consumerProbe = consumer.get();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            std::move(consumer));

        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(8129)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 8129));
        ASSERT_EQ(runtime.GetDiagnosticsSnapshot().retirement.entryCount, 1U);

        const uint32 pollsBefore = consumerProbe->GetCompletionPollCount();
        consumerProbe->ArmCompletion();
        const auto deadline =
            std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (std::chrono::steady_clock::now() < deadline &&
               runtime.GetDiagnosticsSnapshot().retirement.entryCount != 0)
        {
            std::this_thread::sleep_for(1ms);
        }

        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().retirement.entryCount, 0U);
        EXPECT_GT(consumerProbe->GetCompletionPollCount(), pollsBefore);
        while (std::chrono::steady_clock::now() < deadline &&
               !consumerProbe->HasObservedNoPendingCompletionWait())
        {
            std::this_thread::sleep_for(1ms);
        }

        ASSERT_TRUE(consumerProbe->HasObservedNoPendingCompletionWait());
        const uint64 idleWaitsBefore =
            runtime.GetDiagnosticsSnapshot().idleWaitCount;
        EXPECT_GT(idleWaitsBefore, 0U);
        const uint64 pumpIterationsAtIdle =
            runtime.GetDiagnosticsSnapshot().pumpIterationCount;
        std::this_thread::sleep_for(20ms);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().pumpIterationCount,
                  pumpIterationsAtIdle);
        EXPECT_EQ(PublishFrame(runtime, MakePacket(8130)).code,
                  RenderFramePublishCode::Accepted);
        EXPECT_TRUE(WaitForPresentedFrame(runtime, 8130));
        EXPECT_EQ(consumerProbe->GetConsumedFrameCount(), 2U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         GPUSceneCullingQualificationRequestIsOneShotAndOwnerDelivered)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->gpuSceneCullingQualificationAccepted = true;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));

        EXPECT_FALSE(runtime.RequestGPUSceneCullingQualificationCapture());
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::GPUSceneCullingQualification),
                  0U);

        EXPECT_TRUE(runtime.RequestGPUSceneCullingQualificationCapture());
        EXPECT_FALSE(runtime.RequestGPUSceneCullingQualificationCapture());
        EXPECT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::GPUSceneCullingQualification,
            1U,
            RVX_TEST_TIMEOUT));
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::GPUSceneCullingQualification),
                  1U);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 0U);

        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        EXPECT_FALSE(runtime.RequestGPUSceneCullingQualificationCapture());
    }

    TEST(RenderThreadRuntimeValidation,
         QualificationBundleLatchRemainsClosedUntilTerminalCompletion)
    {
        auto consumer = std::make_unique<QualificationBundleLatchFrameConsumer>(
            true);
        QualificationBundleLatchFrameConsumer* const probe = consumer.get();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            std::move(consumer));

        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        EXPECT_TRUE(runtime.RequestQualificationCaptureBundle());
        EXPECT_FALSE(runtime.RequestQualificationCaptureBundle());
        const auto deadline = std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (std::chrono::steady_clock::now() < deadline &&
               probe->GetArmCount() != 1U)
        {
            std::this_thread::sleep_for(1ms);
        }
        ASSERT_EQ(probe->GetArmCount(), 1U);
        EXPECT_FALSE(runtime.RequestQualificationCaptureBundle());

        const uint32 pollsBefore = probe->GetCompletionPollCount();
        probe->SetTerminal();
        runtime.Wake();
        while (std::chrono::steady_clock::now() < deadline &&
               probe->GetCompletionPollCount() == pollsBefore)
        {
            std::this_thread::sleep_for(1ms);
        }

        bool secondRequestAccepted = false;
        while (std::chrono::steady_clock::now() < deadline &&
               !secondRequestAccepted)
        {
            secondRequestAccepted = runtime.RequestQualificationCaptureBundle();
            if (!secondRequestAccepted)
            {
                std::this_thread::sleep_for(1ms);
            }
        }
        EXPECT_TRUE(secondRequestAccepted);
        EXPECT_FALSE(runtime.RequestQualificationCaptureBundle());
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         QualificationBundleConsumerRejectionAllowsImmediateRetry)
    {
        auto consumer = std::make_unique<QualificationBundleLatchFrameConsumer>(
            false);
        QualificationBundleLatchFrameConsumer* const probe = consumer.get();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            std::move(consumer));

        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        EXPECT_TRUE(runtime.RequestQualificationCaptureBundle());
        const auto deadline = std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (std::chrono::steady_clock::now() < deadline &&
               probe->GetArmCount() != 1U)
        {
            std::this_thread::sleep_for(1ms);
        }
        ASSERT_EQ(probe->GetArmCount(), 1U);

        bool retryAccepted = false;
        while (std::chrono::steady_clock::now() < deadline && !retryAccepted)
        {
            retryAccepted = runtime.RequestQualificationCaptureBundle();
            if (!retryAccepted)
            {
                std::this_thread::sleep_for(1ms);
            }
        }
        EXPECT_TRUE(retryAccepted);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         ExposureQualificationProbeRequestIsOneShotAndOwnerDelivered)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->exposureQualificationProbeAccepted = true;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));

        EXPECT_FALSE(runtime.RequestExposureQualificationProbe());
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::ExposureQualificationProbe),
                  0U);

        EXPECT_TRUE(runtime.RequestExposureQualificationProbe());
        EXPECT_FALSE(runtime.RequestExposureQualificationProbe());
        EXPECT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::ExposureQualificationProbe,
            1U,
            RVX_TEST_TIMEOUT));
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::ExposureQualificationProbe),
                  1U);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 0U);

        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        EXPECT_FALSE(runtime.RequestExposureQualificationProbe());
    }

    TEST(RenderThreadRuntimeValidation,
         AmbientOcclusionQualificationProbeRequestIsOneShotAndOwnerDelivered)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->ambientOcclusionQualificationProbeAccepted = true;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));

        EXPECT_FALSE(runtime.RequestAmbientOcclusionQualificationProbe());
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::AmbientOcclusionQualificationProbe),
                  0U);

        EXPECT_TRUE(runtime.RequestAmbientOcclusionQualificationProbe());
        EXPECT_FALSE(runtime.RequestAmbientOcclusionQualificationProbe());
        EXPECT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::AmbientOcclusionQualificationProbe,
            1U,
            RVX_TEST_TIMEOUT));
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::AmbientOcclusionQualificationProbe),
                  1U);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 0U);

        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        EXPECT_FALSE(runtime.RequestAmbientOcclusionQualificationProbe());
    }

    TEST(RenderThreadRuntimeValidation,
         HiZReflectionQualificationProbeRequestIsOneShotAndOwnerDelivered)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->hiZReflectionQualificationProbeAccepted = true;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));

        EXPECT_FALSE(runtime.RequestHiZReflectionQualificationProbe());
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        EXPECT_EQ(runtime.GetHiZReflectionQualificationProbeRequestResult().state,
                  RenderHiZReflectionQualificationRequestState::NotRequested);
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::HiZReflectionQualificationProbe),
                  0U);

        EXPECT_TRUE(runtime.RequestHiZReflectionQualificationProbe());
        EXPECT_FALSE(runtime.RequestHiZReflectionQualificationProbe());
        const uint64 pumpIterationsAfterRequest =
            runtime.GetDiagnosticsSnapshot().pumpIterationCount;
        runtime.Wake();
        ASSERT_TRUE(WaitForPumpIterationCount(
            runtime, pumpIterationsAfterRequest + 1U));
        EXPECT_EQ(runtime.GetHiZReflectionQualificationProbeRequestResult().state,
                  RenderHiZReflectionQualificationRequestState::
                      PendingRenderOwnerAdmission);
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::HiZReflectionQualificationProbe),
                  0U);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 0U);

        ASSERT_EQ(PublishFrame(runtime, MakePacket(8140)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::HiZReflectionQualificationProbe,
            1U,
            RVX_TEST_TIMEOUT));
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::Frame, 1U, RVX_TEST_TIMEOUT));
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 8140));
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::HiZReflectionQualificationProbe),
                  1U);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 1U);
        const std::vector<RenderRuntimeTestEvent> events = probe->GetEvents();
        const auto qualification = std::find(
            events.begin(),
            events.end(),
            RenderRuntimeTestEvent::HiZReflectionQualificationProbe);
        const auto frame = std::find(
            events.begin(), events.end(), RenderRuntimeTestEvent::Frame);
        ASSERT_NE(events.end(), qualification);
        ASSERT_NE(events.end(), frame);
        EXPECT_LT(std::distance(events.begin(), qualification),
                  std::distance(events.begin(), frame));
        const RenderHiZReflectionQualificationRequestResult result =
            runtime.GetHiZReflectionQualificationProbeRequestResult();
        EXPECT_TRUE(result.IsTerminal());
        EXPECT_TRUE(result.IsAccepted());
        EXPECT_FALSE(result.IsRejected());
        EXPECT_EQ(result.state,
                  RenderHiZReflectionQualificationRequestState::Accepted);
        EXPECT_EQ(result.targetFrameSequence, 8140U);
        EXPECT_STREQ(
            result.diagnostic,
            "Hi-Z reflection qualification probe was accepted by the render owner");

        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        EXPECT_FALSE(runtime.RequestHiZReflectionQualificationProbe());
    }

    TEST(RenderThreadRuntimeValidation,
         HiZReflectionQualificationProbeConsumerRejectionIsTerminalAndDiagnostic)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));

        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_TRUE(runtime.RequestHiZReflectionQualificationProbe());
        ASSERT_EQ(PublishFrame(runtime, MakePacket(8141)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::HiZReflectionQualificationProbe,
            1U,
            RVX_TEST_TIMEOUT));
        ASSERT_TRUE(WaitForHiZReflectionQualificationRequestTerminal(runtime));
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::Frame, 1U, RVX_TEST_TIMEOUT));
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 8141));

        const RenderHiZReflectionQualificationRequestResult result =
            runtime.GetHiZReflectionQualificationProbeRequestResult();
        EXPECT_TRUE(result.IsTerminal());
        EXPECT_FALSE(result.IsAccepted());
        EXPECT_TRUE(result.IsRejected());
        EXPECT_EQ(result.state,
                  RenderHiZReflectionQualificationRequestState::
                      RejectedByRenderOwner);
        EXPECT_EQ(result.targetFrameSequence, 0U);
        EXPECT_STREQ(
            result.diagnostic,
            "Hi-Z reflection qualification probe was rejected by the render owner");
        EXPECT_FALSE(runtime.RequestHiZReflectionQualificationProbe());
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::HiZReflectionQualificationProbe),
                  1U);

        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         HiZReflectionQualificationProbeSkipsAlreadyPublishedFrameAndBindsNextFrame)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->hiZReflectionQualificationProbeAccepted = true;
        auto acquireHook = std::make_shared<BlockingFrameAcquireHook>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe),
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            acquireHook);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        acquireHook->Arm();
        runtime.Wake();
        const bool ownerReachedAcquire = acquireHook->WaitUntilEntered(
            RVX_TEST_TIMEOUT);
        if (!ownerReachedAcquire)
        {
            acquireHook->Release();
            EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
            FAIL() << "Render owner did not reach the frame acquire seam";
            return;
        }

        const RenderFramePublishResult oldFrame =
            PublishFrame(runtime, MakePacket(8142));
        const bool requestAccepted =
            runtime.RequestHiZReflectionQualificationProbe();
        acquireHook->Release();

        ASSERT_EQ(oldFrame.code, RenderFramePublishCode::Accepted);
        ASSERT_TRUE(requestAccepted);
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::Frame, 1U, RVX_TEST_TIMEOUT));
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 8142));
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::HiZReflectionQualificationProbe),
                  0U);
        const RenderHiZReflectionQualificationRequestResult pending =
            runtime.GetHiZReflectionQualificationProbeRequestResult();
        EXPECT_EQ(pending.state,
                  RenderHiZReflectionQualificationRequestState::
                      PendingRenderOwnerAdmission);
        EXPECT_EQ(pending.targetFrameSequence, 0U);

        ASSERT_EQ(PublishFrame(runtime, MakePacket(8143)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::HiZReflectionQualificationProbe,
            1U,
            RVX_TEST_TIMEOUT));
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::Frame, 2U, RVX_TEST_TIMEOUT));
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 8143));

        const std::vector<RenderRuntimeTestEvent> events = probe->GetEvents();
        const auto firstFrame = std::find(
            events.begin(), events.end(), RenderRuntimeTestEvent::Frame);
        ASSERT_NE(events.end(), firstFrame);
        const auto qualification = std::find(
            std::next(firstFrame),
            events.end(),
            RenderRuntimeTestEvent::HiZReflectionQualificationProbe);
        ASSERT_NE(events.end(), qualification);
        const auto secondFrame = std::find(
            std::next(qualification),
            events.end(),
            RenderRuntimeTestEvent::Frame);
        ASSERT_NE(events.end(), secondFrame);

        const RenderHiZReflectionQualificationRequestResult result =
            runtime.GetHiZReflectionQualificationProbeRequestResult();
        EXPECT_TRUE(result.IsAccepted());
        EXPECT_EQ(result.state,
                  RenderHiZReflectionQualificationRequestState::Accepted);
        EXPECT_EQ(result.targetFrameSequence, 8143U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         PendingHiZReflectionQualificationProbeIsRejectedByShutdownWithoutOwnerCallback)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->hiZReflectionQualificationProbeAccepted = true;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        const uint64 pumpIterationsBeforeRequest =
            runtime.GetDiagnosticsSnapshot().pumpIterationCount;
        ASSERT_TRUE(runtime.RequestHiZReflectionQualificationProbe());
        ASSERT_TRUE(WaitForPumpIterationCount(
            runtime, pumpIterationsBeforeRequest + 1U));
        EXPECT_EQ(runtime.GetHiZReflectionQualificationProbeRequestResult().state,
                  RenderHiZReflectionQualificationRequestState::
                      PendingRenderOwnerAdmission);
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::HiZReflectionQualificationProbe),
                  0U);

        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        const RenderHiZReflectionQualificationRequestResult result =
            runtime.GetHiZReflectionQualificationProbeRequestResult();
        EXPECT_TRUE(result.IsTerminal());
        EXPECT_TRUE(result.IsRejected());
        EXPECT_EQ(result.state,
                  RenderHiZReflectionQualificationRequestState::
                      RejectedByRuntimeShutdown);
        EXPECT_EQ(result.targetFrameSequence, 0U);
        EXPECT_STREQ(
            result.diagnostic,
            "Hi-Z reflection qualification probe was rejected because the render runtime sealed before admission");
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::HiZReflectionQualificationProbe),
                  0U);
    }

    TEST(RenderThreadRuntimeValidation,
         ToonOutlineQualificationProbeRequestIsOneShotAndOwnerDelivered)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->toonOutlineQualificationProbeAccepted = true;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));

        EXPECT_FALSE(runtime.RequestToonOutlineQualificationProbe());
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        EXPECT_EQ(runtime.GetToonOutlineQualificationProbeRequestResult().state,
                  RenderToonOutlineQualificationRequestState::NotRequested);
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::ToonOutlineQualificationProbe),
                  0U);

        EXPECT_TRUE(runtime.RequestToonOutlineQualificationProbe());
        EXPECT_FALSE(runtime.RequestToonOutlineQualificationProbe());
        const uint64 pumpIterationsAfterRequest =
            runtime.GetDiagnosticsSnapshot().pumpIterationCount;
        runtime.Wake();
        ASSERT_TRUE(WaitForPumpIterationCount(
            runtime, pumpIterationsAfterRequest + 1U));
        EXPECT_EQ(runtime.GetToonOutlineQualificationProbeRequestResult().state,
                  RenderToonOutlineQualificationRequestState::
                      PendingRenderOwnerAdmission);
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::ToonOutlineQualificationProbe),
                  0U);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 0U);

        ASSERT_EQ(PublishFrame(runtime, MakePacket(8135)).code,
                  RenderFramePublishCode::Accepted);
        EXPECT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::ToonOutlineQualificationProbe,
            1U,
            RVX_TEST_TIMEOUT));
        EXPECT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::Frame, 1U, RVX_TEST_TIMEOUT));
        EXPECT_TRUE(WaitForPresentedFrame(runtime, 8135));
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::ToonOutlineQualificationProbe),
                  1U);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 1U);
        const std::vector<RenderRuntimeTestEvent> events = probe->GetEvents();
        const auto qualification = std::find(
            events.begin(),
            events.end(),
            RenderRuntimeTestEvent::ToonOutlineQualificationProbe);
        const auto frame = std::find(
            events.begin(), events.end(), RenderRuntimeTestEvent::Frame);
        ASSERT_NE(events.end(), qualification);
        ASSERT_NE(events.end(), frame);
        EXPECT_LT(std::distance(events.begin(), qualification),
                  std::distance(events.begin(), frame));
        const RenderToonOutlineQualificationRequestResult result =
            runtime.GetToonOutlineQualificationProbeRequestResult();
        EXPECT_TRUE(result.IsTerminal());
        EXPECT_TRUE(result.IsAccepted());
        EXPECT_FALSE(result.IsRejected());
        EXPECT_EQ(result.state,
                  RenderToonOutlineQualificationRequestState::Accepted);
        EXPECT_STREQ(result.diagnostic,
                     "toon outline qualification probe was accepted by the render owner");

        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        EXPECT_FALSE(runtime.RequestToonOutlineQualificationProbe());
    }

    TEST(RenderThreadRuntimeValidation,
         ToonOutlineQualificationProbeConsumerRejectionIsTerminalAndDiagnostic)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));

        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_TRUE(runtime.RequestToonOutlineQualificationProbe());
        ASSERT_EQ(PublishFrame(runtime, MakePacket(8136)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::ToonOutlineQualificationProbe,
            1U,
            RVX_TEST_TIMEOUT));
        ASSERT_TRUE(WaitForToonOutlineQualificationRequestTerminal(runtime));
        EXPECT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::Frame, 1U, RVX_TEST_TIMEOUT));
        EXPECT_TRUE(WaitForPresentedFrame(runtime, 8136));

        const RenderToonOutlineQualificationRequestResult result =
            runtime.GetToonOutlineQualificationProbeRequestResult();
        EXPECT_TRUE(result.IsTerminal());
        EXPECT_FALSE(result.IsAccepted());
        EXPECT_TRUE(result.IsRejected());
        EXPECT_EQ(result.state,
                  RenderToonOutlineQualificationRequestState::RejectedByRenderOwner);
        EXPECT_STREQ(result.diagnostic,
                     "toon outline qualification probe was rejected by the render owner");
        EXPECT_FALSE(runtime.RequestToonOutlineQualificationProbe());
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::ToonOutlineQualificationProbe),
                  1U);

        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         ToonOutlineQualificationProbeSkipsAlreadyPublishedFrameAndBindsNextFrame)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->toonOutlineQualificationProbeAccepted = true;
        auto acquireHook = std::make_shared<BlockingFrameAcquireHook>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe),
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            acquireHook);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        acquireHook->Arm();
        runtime.Wake();
        const bool ownerReachedAcquire = acquireHook->WaitUntilEntered(
            RVX_TEST_TIMEOUT);
        if (!ownerReachedAcquire)
        {
            acquireHook->Release();
            EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
            FAIL() << "Render owner did not reach the frame acquire seam";
            return;
        }

        const RenderFramePublishResult oldFrame =
            PublishFrame(runtime, MakePacket(8137));
        const bool requestAccepted =
            runtime.RequestToonOutlineQualificationProbe();
        acquireHook->Release();

        ASSERT_EQ(oldFrame.code, RenderFramePublishCode::Accepted);
        ASSERT_TRUE(requestAccepted);
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::Frame, 1U, RVX_TEST_TIMEOUT));
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 8137));
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::ToonOutlineQualificationProbe),
                  0U);
        EXPECT_EQ(runtime.GetToonOutlineQualificationProbeRequestResult().state,
                  RenderToonOutlineQualificationRequestState::
                      PendingRenderOwnerAdmission);

        ASSERT_EQ(PublishFrame(runtime, MakePacket(8138)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::ToonOutlineQualificationProbe,
            1U,
            RVX_TEST_TIMEOUT));
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::Frame, 2U, RVX_TEST_TIMEOUT));
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 8138));

        const std::vector<RenderRuntimeTestEvent> events = probe->GetEvents();
        const auto firstFrame = std::find(
            events.begin(), events.end(), RenderRuntimeTestEvent::Frame);
        ASSERT_NE(events.end(), firstFrame);
        const auto qualification = std::find(
            std::next(firstFrame),
            events.end(),
            RenderRuntimeTestEvent::ToonOutlineQualificationProbe);
        ASSERT_NE(events.end(), qualification);
        const auto secondFrame = std::find(
            std::next(qualification),
            events.end(),
            RenderRuntimeTestEvent::Frame);
        ASSERT_NE(events.end(), secondFrame);

        const RenderToonOutlineQualificationRequestResult result =
            runtime.GetToonOutlineQualificationProbeRequestResult();
        EXPECT_TRUE(result.IsAccepted());
        EXPECT_EQ(result.state,
                  RenderToonOutlineQualificationRequestState::Accepted);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         PendingToonOutlineQualificationProbeIsRejectedByShutdownWithoutOwnerCallback)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->toonOutlineQualificationProbeAccepted = true;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        const uint64 pumpIterationsBeforeRequest =
            runtime.GetDiagnosticsSnapshot().pumpIterationCount;
        ASSERT_TRUE(runtime.RequestToonOutlineQualificationProbe());
        ASSERT_TRUE(WaitForPumpIterationCount(
            runtime, pumpIterationsBeforeRequest + 1U));
        EXPECT_EQ(runtime.GetToonOutlineQualificationProbeRequestResult().state,
                  RenderToonOutlineQualificationRequestState::
                      PendingRenderOwnerAdmission);
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::ToonOutlineQualificationProbe),
                  0U);

        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        const RenderToonOutlineQualificationRequestResult result =
            runtime.GetToonOutlineQualificationProbeRequestResult();
        EXPECT_TRUE(result.IsTerminal());
        EXPECT_TRUE(result.IsRejected());
        EXPECT_EQ(result.state,
                  RenderToonOutlineQualificationRequestState::
                      RejectedByRuntimeShutdown);
        EXPECT_STREQ(
            result.diagnostic,
            "toon outline qualification probe was rejected because the render runtime sealed before admission");
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::ToonOutlineQualificationProbe),
                  0U);
    }

    TEST(RenderThreadRuntimeValidation,
         QualificationRequestArrivingBeforeFrameAcquireArmsThatExactFrame)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->gpuSceneCullingQualificationAccepted = true;
        auto acquireHook = std::make_shared<BlockingFrameAcquireHook>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe),
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            acquireHook);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        // Force the owner through its pump-start request exchange and pause it
        // immediately before the publication-serialized frame acquire.
        acquireHook->Arm();
        runtime.Wake();
        const bool ownerReachedAcquire = acquireHook->WaitUntilEntered(
            RVX_TEST_TIMEOUT);
        if (!ownerReachedAcquire)
        {
            acquireHook->Release();
            EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
            FAIL() << "Render owner did not reach the frame acquire seam";
            return;
        }

        const bool requestAccepted =
            runtime.RequestGPUSceneCullingQualificationCapture();
        const RenderFramePublishResult publish =
            PublishFrame(runtime, MakePacket(8131));
        acquireHook->Release();

        ASSERT_TRUE(requestAccepted);
        ASSERT_EQ(publish.code, RenderFramePublishCode::Accepted);

        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::Frame, 1U, RVX_TEST_TIMEOUT));
        EXPECT_TRUE(WaitForPresentedFrame(runtime, 8131));
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::GPUSceneCullingQualification),
                  1U);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 1U);
        const std::vector<RenderRuntimeTestEvent> events = probe->GetEvents();
        const auto qualification = std::find(
            events.begin(),
            events.end(),
            RenderRuntimeTestEvent::GPUSceneCullingQualification);
        const auto frame = std::find(
            events.begin(), events.end(), RenderRuntimeTestEvent::Frame);
        ASSERT_NE(events.end(), qualification);
        ASSERT_NE(events.end(), frame);
        EXPECT_LT(std::distance(events.begin(), qualification),
                  std::distance(events.begin(), frame));
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         DirectRasterReadbackRequestArrivingBeforeFrameAcquireArmsThatExactFrame)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->directOpaqueRasterReadbackQualificationAccepted = true;
        auto acquireHook = std::make_shared<BlockingFrameAcquireHook>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe),
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            acquireHook);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        acquireHook->Arm();
        runtime.Wake();
        if (!acquireHook->WaitUntilEntered(RVX_TEST_TIMEOUT))
        {
            acquireHook->Release();
            EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
            FAIL() << "Render owner did not reach the frame acquire seam";
            return;
        }

        const bool requestAccepted =
            runtime.RequestDirectOpaqueRasterReadbackQualificationCapture();
        const RenderFramePublishResult publish =
            PublishFrame(runtime, MakePacket(8132));
        acquireHook->Release();

        ASSERT_TRUE(requestAccepted);
        ASSERT_EQ(publish.code, RenderFramePublishCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::Frame, 1U, RVX_TEST_TIMEOUT));
        EXPECT_TRUE(WaitForPresentedFrame(runtime, 8132));
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::DirectOpaqueRasterReadbackQualification),
                  1U);
        const std::vector<RenderRuntimeTestEvent> events = probe->GetEvents();
        const auto qualification = std::find(
            events.begin(),
            events.end(),
            RenderRuntimeTestEvent::DirectOpaqueRasterReadbackQualification);
        const auto frame = std::find(
            events.begin(), events.end(), RenderRuntimeTestEvent::Frame);
        ASSERT_NE(events.end(), qualification);
        ASSERT_NE(events.end(), frame);
        EXPECT_LT(std::distance(events.begin(), qualification),
                  std::distance(events.begin(), frame));
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         ExposureProbeRequestArrivingBeforeFrameAcquireArmsThatExactFrame)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->exposureQualificationProbeAccepted = true;
        auto acquireHook = std::make_shared<BlockingFrameAcquireHook>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe),
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            acquireHook);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        acquireHook->Arm();
        runtime.Wake();
        if (!acquireHook->WaitUntilEntered(RVX_TEST_TIMEOUT))
        {
            acquireHook->Release();
            EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
            FAIL() << "Render owner did not reach the frame acquire seam";
            return;
        }

        const bool requestAccepted = runtime.RequestExposureQualificationProbe();
        const RenderFramePublishResult publish =
            PublishFrame(runtime, MakePacket(8133));
        acquireHook->Release();

        ASSERT_TRUE(requestAccepted);
        ASSERT_EQ(publish.code, RenderFramePublishCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::Frame, 1U, RVX_TEST_TIMEOUT));
        EXPECT_TRUE(WaitForPresentedFrame(runtime, 8133));
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::ExposureQualificationProbe),
                  1U);
        const std::vector<RenderRuntimeTestEvent> events = probe->GetEvents();
        const auto qualification = std::find(
            events.begin(),
            events.end(),
            RenderRuntimeTestEvent::ExposureQualificationProbe);
        const auto frame = std::find(
            events.begin(), events.end(), RenderRuntimeTestEvent::Frame);
        ASSERT_NE(events.end(), qualification);
        ASSERT_NE(events.end(), frame);
        EXPECT_LT(std::distance(events.begin(), qualification),
                  std::distance(events.begin(), frame));
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         AmbientOcclusionProbeRequestArrivingBeforeFrameAcquireArmsThatExactFrame)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->ambientOcclusionQualificationProbeAccepted = true;
        auto acquireHook = std::make_shared<BlockingFrameAcquireHook>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe),
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            acquireHook);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        acquireHook->Arm();
        runtime.Wake();
        if (!acquireHook->WaitUntilEntered(RVX_TEST_TIMEOUT))
        {
            acquireHook->Release();
            EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
            FAIL() << "Render owner did not reach the frame acquire seam";
            return;
        }

        const bool requestAccepted =
            runtime.RequestAmbientOcclusionQualificationProbe();
        const RenderFramePublishResult publish =
            PublishFrame(runtime, MakePacket(8134));
        acquireHook->Release();

        ASSERT_TRUE(requestAccepted);
        ASSERT_EQ(publish.code, RenderFramePublishCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(
            RenderRuntimeTestEvent::Frame, 1U, RVX_TEST_TIMEOUT));
        EXPECT_TRUE(WaitForPresentedFrame(runtime, 8134));
        EXPECT_EQ(probe->GetEventCount(
                      RenderRuntimeTestEvent::AmbientOcclusionQualificationProbe),
                  1U);
        const std::vector<RenderRuntimeTestEvent> events = probe->GetEvents();
        const auto qualification = std::find(
            events.begin(),
            events.end(),
            RenderRuntimeTestEvent::AmbientOcclusionQualificationProbe);
        const auto frame = std::find(
            events.begin(), events.end(), RenderRuntimeTestEvent::Frame);
        ASSERT_NE(events.end(), qualification);
        ASSERT_NE(events.end(), frame);
        EXPECT_LT(std::distance(events.begin(), qualification),
                  std::distance(events.begin(), frame));
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         AuthoritativeTransportConsumesPersistentSceneWithoutV4Packet)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        RenderPrimitiveSnapshot primitive11;
        primitive11.objectId = 11;
        primitive11.source = {
            .sceneRuntimeId = 1,
            .entitySlot = 11,
            .entityGeneration = 0,
        };
        primitive11.mesh = RenderResourceHandle{1, 1};
        RenderPrimitiveSnapshot primitive22;
        primitive22.objectId = 22;
        primitive22.source = {
            .sceneRuntimeId = 1,
            .entitySlot = 22,
            .entityGeneration = 0,
        };
        primitive22.mesh = RenderResourceHandle{2, 1};

        RenderSceneMutationAccumulator accumulator;
        accumulator.Begin(0, true);
        ASSERT_TRUE(accumulator.UpsertPrimitive(primitive22, true));
        ASSERT_TRUE(accumulator.UpsertPrimitive(primitive11, true));
        accumulator.UpsertSky(RenderSkySnapshot{});
        accumulator.UpsertEnvironment(RenderEnvironmentSnapshot{});

        RenderFrameHeaderV5 headerV5;
        headerV5.sequence = 17;
        headerV5.requiredSceneRevision = 1;
        headerV5.worldRevision = 1;
        headerV5.temporalEpoch = 1;
        headerV5.viewFamilyId = 1;
        headerV5.surfaceGeneration = 1;
        headerV5.configurationRevision = 1;
        headerV5.formatRevision = 1;
        headerV5.simulationTick = 17;
        headerV5.deterministicSeed = 1;
        headerV5.outputWidth = 64;
        headerV5.outputHeight = 64;
        RenderViewSnapshot view;
        view.identity = {
            .sceneRuntimeId = 1,
            .cameraEntityPacked = 1,
        };
        view.cameraCutRevision = 1;
        view.viewportWidth = 64;
        view.viewportHeight = 64;
        view.deltaTime = 1.0F / 60.0F;
        RenderExtractionDiagnostics diagnostics;
        diagnostics.fullScanCount = 1;
        diagnostics.actorRebuildCount = 2;
        diagnostics.proxyVisitCount = 2;
        diagnostics.complete = true;
        auto frameV5 = RenderFramePacketV5::Create(
            headerV5,
            view,
            RenderFrameSettings{},
            RenderFrameCaptureRequest{},
            diagnostics);
        ASSERT_NE(frameV5, nullptr);

        auto update = std::make_unique<const RenderSceneUpdateBatch>(
            accumulator.Build(1));

        const RenderFramePublishResult publish = runtime.TryPublishFrameSet(
            std::move(update),
            std::move(frameV5));
        ASSERT_EQ(publish.code, RenderFramePublishCode::Accepted);
        EXPECT_EQ(probe->GetLastConsumedPrimitiveIds(),
                  (std::vector<uint64>{11, 22}));
        const RenderDiagnosticsSnapshot firstDiagnostics =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(firstDiagnostics.lastPresentedFrameSequence, 17U);
        EXPECT_TRUE(firstDiagnostics.sceneValues.available);
        EXPECT_EQ(firstDiagnostics.sceneValues.frameSequence, 17U);
        EXPECT_EQ(firstDiagnostics.sceneValues.appliedSceneRevision, 1U);
        EXPECT_EQ(firstDiagnostics.sceneValues.requiredSceneRevision, 1U);
        EXPECT_EQ(firstDiagnostics.sceneValues.objectCount, 2U);
        EXPECT_EQ(firstDiagnostics.sceneValues.lightCount, 0U);
        EXPECT_TRUE(firstDiagnostics.frameFeatures.extraction.complete);
        EXPECT_EQ(firstDiagnostics.frameFeatures.extraction.fullScanCount, 1U);
        EXPECT_EQ(
            firstDiagnostics.frameFeatures.extraction.actorRebuildCount, 2U);
        EXPECT_EQ(firstDiagnostics.frameFeatures.extraction.proxyVisitCount,
                  2U);

        headerV5.sequence = 18;
        headerV5.simulationTick = 18;
        auto staticFrameV5 = RenderFramePacketV5::Create(
            headerV5,
            view,
            RenderFrameSettings{},
            RenderFrameCaptureRequest{},
            diagnostics);
        ASSERT_NE(staticFrameV5, nullptr);
        const RenderFramePublishResult staticPublish = runtime.TryPublishFrameSet(
            nullptr,
            std::move(staticFrameV5));
        EXPECT_EQ(staticPublish.code, RenderFramePublishCode::Accepted);
        EXPECT_FALSE(staticPublish.sceneUpdateAccepted);
        EXPECT_EQ(staticPublish.sceneRevision, 1U);
        const RenderDiagnosticsSnapshot staticDiagnostics =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(staticDiagnostics.lastPresentedFrameSequence, 18U);
        EXPECT_TRUE(staticDiagnostics.sceneValues.available);
        EXPECT_EQ(staticDiagnostics.sceneValues.frameSequence, 18U);
        EXPECT_EQ(staticDiagnostics.sceneValues.appliedSceneRevision, 1U);
        EXPECT_EQ(staticDiagnostics.sceneValues.requiredSceneRevision, 1U);
        EXPECT_EQ(staticDiagnostics.sceneValues.objectCount, 2U);
        EXPECT_EQ(staticDiagnostics.sceneValues.lightCount, 0U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         SceneValueDiagnosticsDoNotAdvanceForRejectedConsumption)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->frameDiagnostics.available = true;
        probe->frameDiagnostics.frameSequence = 7301;
        probe->frameDiagnostics.rendered = true;
        probe->frameDiagnostics.visibleObjectCount = 31;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        RenderPrimitiveSnapshot primitive;
        primitive.objectId = 31;
        primitive.mesh = RenderResourceHandle{1, 1};
        ASSERT_EQ(PublishFrame(runtime, MakePacket(7301, {primitive})).code,
                  RenderFramePublishCode::Accepted);
        const RenderSceneValueDiagnostics accepted =
            runtime.GetDiagnosticsSnapshot().sceneValues;
        const RenderFrameFeatureDiagnostics acceptedFeatures =
            runtime.GetDiagnosticsSnapshot().frameFeatures;
        ASSERT_TRUE(accepted.available);
        EXPECT_EQ(accepted.frameSequence, 7301U);
        EXPECT_EQ(accepted.appliedSceneRevision, 7301U);
        EXPECT_EQ(accepted.requiredSceneRevision, 7301U);
        EXPECT_EQ(accepted.objectCount, 1U);
        EXPECT_EQ(accepted.lightCount, 0U);
        ASSERT_TRUE(acceptedFeatures.available);
        EXPECT_EQ(acceptedFeatures.frameSequence, 7301U);
        EXPECT_EQ(acceptedFeatures.visibleObjectCount, 31U);

        probe->frameCode = RenderRuntimeCode::RenderGraphValidationFailed;
        probe->frameDiagnostics.frameSequence = 7302;
        probe->frameDiagnostics.visibleObjectCount = 99;
        probe->frameDiagnostics.renderGraphTotalPasses = 999;
        RenderFrameHeaderV5 rejectedHeader;
        rejectedHeader.sequence = 7302;
        rejectedHeader.requiredSceneRevision = accepted.appliedSceneRevision;
        rejectedHeader.worldRevision = 1;
        rejectedHeader.temporalEpoch = 1;
        rejectedHeader.viewFamilyId = 1;
        rejectedHeader.surfaceGeneration = 1;
        rejectedHeader.configurationRevision = 1;
        rejectedHeader.formatRevision = 1;
        rejectedHeader.simulationTick = 7302;
        rejectedHeader.deterministicSeed = 1;
        rejectedHeader.outputWidth = 64;
        rejectedHeader.outputHeight = 64;
        RenderViewSnapshot view;
        view.identity = {
            .sceneRuntimeId = 1,
            .cameraEntityPacked = 1,
        };
        view.cameraCutRevision = 1;
        view.viewportWidth = 64;
        view.viewportHeight = 64;
        view.deltaTime = 1.0F / 60.0F;
        RenderExtractionDiagnostics extraction;
        extraction.complete = true;
        auto rejectedFrame = RenderFramePacketV5::Create(
            rejectedHeader,
            view,
            RenderFrameSettings{},
            RenderFrameCaptureRequest{},
            extraction);
        ASSERT_NE(rejectedFrame, nullptr);
        ASSERT_EQ(runtime.TryPublishFrameSet(nullptr, std::move(rejectedFrame))
                      .code,
                  RenderFramePublishCode::Accepted);

        const RenderDiagnosticsSnapshot rejected =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(rejected.lastAppliedFrameSequence, 7301U);
        EXPECT_TRUE(rejected.sceneValues.available);
        EXPECT_EQ(rejected.sceneValues.frameSequence, accepted.frameSequence);
        EXPECT_EQ(rejected.sceneValues.appliedSceneRevision,
                  accepted.appliedSceneRevision);
        EXPECT_EQ(rejected.sceneValues.requiredSceneRevision,
                  accepted.requiredSceneRevision);
        EXPECT_EQ(rejected.sceneValues.objectCount, accepted.objectCount);
        EXPECT_EQ(rejected.sceneValues.lightCount, accepted.lightCount);
        EXPECT_EQ(rejected.frameFeatures.frameSequence,
                  acceptedFeatures.frameSequence);
        EXPECT_EQ(rejected.frameFeatures.visibleObjectCount,
                  acceptedFeatures.visibleObjectCount);
        EXPECT_EQ(rejected.frameFeatures.renderGraphTotalPasses,
                  acceptedFeatures.renderGraphTotalPasses);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         FrameWithoutRequiredSceneRevisionFailsClosed)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        RenderFrameHeaderV5 header;
        header.sequence = 19;
        header.requiredSceneRevision = 2;
        header.worldRevision = 1;
        header.temporalEpoch = 1;
        header.viewFamilyId = 1;
        header.surfaceGeneration = 1;
        header.configurationRevision = 1;
        header.formatRevision = 1;
        header.simulationTick = 19;
        header.deterministicSeed = 1;
        header.outputWidth = 64;
        header.outputHeight = 64;
        RenderViewSnapshot view;
        view.identity = {
            .sceneRuntimeId = 1,
            .cameraEntityPacked = 1,
        };
        view.cameraCutRevision = 1;
        view.viewportWidth = 64;
        view.viewportHeight = 64;
        view.deltaTime = 1.0F / 60.0F;
        RenderExtractionDiagnostics diagnostics;
        diagnostics.complete = true;
        auto frame = RenderFramePacketV5::Create(
            header,
            view,
            RenderFrameSettings{},
            RenderFrameCaptureRequest{},
            diagnostics);

        RenderSceneMutationAccumulator accumulator;
        accumulator.Begin(0, true);
        accumulator.UpsertSky(RenderSkySnapshot{});
        accumulator.UpsertEnvironment(RenderEnvironmentSnapshot{});
        auto update = std::make_unique<const RenderSceneUpdateBatch>(
            accumulator.Build(1));
        const RenderFramePublishResult publish = runtime.TryPublishFrameSet(
            std::move(update),
            std::move(frame));
        EXPECT_EQ(publish.code, RenderFramePublishCode::InvalidSceneUpdate);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 0U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation, ExecutorStartFailurePreservesNativeError)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateFailingRenderExecutor(1234U),
            CreateRecordingRenderFrameConsumer(probe));
        const RenderRuntimeResult result = runtime.Start();
        EXPECT_EQ(result.code, RenderRuntimeCode::ExecutorStartFailed);
        EXPECT_EQ(result.nativeError, 1234U);
        EXPECT_EQ(result.resultClass, RenderResultClass::RuntimeFatal);
        EXPECT_EQ(result.terminalCause, RenderTerminalCause::StartupFailure);
    }

    TEST(RenderThreadRuntimeValidation,
         StartupFailurePublishesNormalizedOwnerCleanupResult)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->startupCode = RenderRuntimeCode::DeviceCreationFailed;
        probe->startupNativeError = 71U;
        probe->startupMessage = "device initialization failed";
        probe->shutdownCode = RenderShutdownCode::DeviceLost;
        probe->shutdownBackend = RHIBackendType::DX12;
        probe->shutdownNativeError = 812U;
        probe->shutdownMessage = "device lost during startup cleanup";
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));

        const RenderRuntimeResult startup = runtime.Start();
        const RenderShutdownResult cleanup =
            runtime.GetLastShutdownResult();

        EXPECT_EQ(startup.code,
                  RenderRuntimeCode::DeviceCreationFailed);
        EXPECT_EQ(startup.nativeError, 71U);
        EXPECT_EQ(cleanup.code, RenderShutdownCode::DeviceLost);
        EXPECT_EQ(cleanup.resultClass, RenderResultClass::RuntimeFatal);
        EXPECT_EQ(cleanup.lifecycle, RenderLifecycleState::Failed);
        EXPECT_EQ(cleanup.terminalCause,
                  RenderTerminalCause::DeviceLost);
        EXPECT_EQ(cleanup.teardownMode,
                  RenderTeardownMode::DeviceLostTeardown);
        EXPECT_EQ(cleanup.backend, RHIBackendType::DX12);
        EXPECT_EQ(cleanup.nativeError, 812U);
        EXPECT_EQ(cleanup.message,
                  "device lost during startup cleanup");
        const RenderFailureDiagnostics failure =
            runtime.GetDiagnosticsSnapshot().lastFailure;
        EXPECT_EQ(failure.runtime.code,
                  RenderRuntimeCode::DeviceCreationFailed);
        EXPECT_EQ(failure.shutdown.code, RenderShutdownCode::DeviceLost);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::DeviceCreationFailed);
    }

    TEST(RenderThreadRuntimeValidation,
         UnhandledCleanupFatalIsAtomicWithFailureDiagnostics)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->shutdownCode = RenderShutdownCode::DeviceLost;
        probe->shutdownNativeError = 901U;
        probe->shutdownMessage = "unhandled cleanup device lost";
        probe->throwOnFrame = true;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        ASSERT_EQ(PublishFrame(runtime, MakePacket(900)).code,
                  RenderFramePublishCode::Accepted);

        const RenderShutdownResult shutdown =
            runtime.GetLastShutdownResult();
        const RenderFailureDiagnostics failure =
            runtime.GetDiagnosticsSnapshot().lastFailure;
        EXPECT_EQ(shutdown.code, RenderShutdownCode::DeviceLost);
        EXPECT_EQ(failure.runtime.code,
                  RenderRuntimeCode::UnhandledException);
        EXPECT_EQ(failure.shutdown.code, shutdown.code);
        EXPECT_EQ(failure.shutdown.nativeError, shutdown.nativeError);
        EXPECT_NE(failure.context.find(
                      "Unhandled exception escaped the render pump"),
                  std::string::npos);
        EXPECT_EQ(CountOccurrences(failure.context,
                                   probe->shutdownMessage),
                  1U);
    }

    TEST(RenderThreadRuntimeValidation,
         StartupTimeoutCleanupFatalIsAtomicWithFailureDiagnostics)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->BlockStartup();
        probe->shutdownCode = RenderShutdownCode::TimedOut;
        probe->shutdownNativeError = 902U;
        probe->shutdownMessage = "startup timeout cleanup timed out";
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.startupWatchdog = 20ms;
        config.shutdownWatchdog = RVX_TEST_TIMEOUT;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));

        std::thread releaseStartup([&]() {
            (void)probe->WaitForEventCount(RenderRuntimeTestEvent::Started,
                                           1U,
                                           RVX_TEST_TIMEOUT);
            const auto deadline =
                std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
            while (std::chrono::steady_clock::now() < deadline &&
                   runtime.GetLastRuntimeResult().code !=
                       RenderRuntimeCode::StartupTimedOut)
            {
                std::this_thread::yield();
            }
            probe->ReleaseStartup();
        });
        const RenderRuntimeResult start = runtime.Start();
        releaseStartup.join();

        ASSERT_EQ(start.code, RenderRuntimeCode::StartupTimedOut);
        const RenderShutdownResult shutdown =
            runtime.GetLastShutdownResult();
        const RenderFailureDiagnostics failure =
            runtime.GetDiagnosticsSnapshot().lastFailure;
        EXPECT_EQ(shutdown.code, RenderShutdownCode::TimedOut);
        EXPECT_EQ(failure.runtime.code,
                  RenderRuntimeCode::StartupTimedOut);
        EXPECT_EQ(failure.shutdown.code, shutdown.code);
        EXPECT_EQ(failure.shutdown.nativeError, shutdown.nativeError);
        EXPECT_NE(failure.context.find(
                      "Render runtime startup watchdog expired"),
                  std::string::npos);
        EXPECT_EQ(CountOccurrences(failure.context,
                                   probe->shutdownMessage),
                  1U);
    }

    TEST(RenderThreadRuntimeValidation,
         RuntimeFatalCleanupIsAtomicWithFailureDiagnostics)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->frameCode = RenderRuntimeCode::DeviceLost;
        probe->frameMessage = "frame reported device lost";
        probe->shutdownCode = RenderShutdownCode::TimedOut;
        probe->shutdownNativeError = 903U;
        probe->shutdownMessage = "device-lost cleanup timed out";
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        ASSERT_EQ(PublishFrame(runtime, MakePacket(901)).code,
                  RenderFramePublishCode::Accepted);

        const RenderShutdownResult shutdown =
            runtime.GetLastShutdownResult();
        const RenderFailureDiagnostics failure =
            runtime.GetDiagnosticsSnapshot().lastFailure;
        EXPECT_EQ(shutdown.code, RenderShutdownCode::TimedOut);
        EXPECT_EQ(failure.runtime.code, RenderRuntimeCode::DeviceLost);
        EXPECT_EQ(failure.shutdown.code, shutdown.code);
        EXPECT_EQ(failure.shutdown.nativeError, shutdown.nativeError);
        EXPECT_EQ(CountOccurrences(failure.context,
                                   probe->frameMessage),
                  1U);
        EXPECT_EQ(CountOccurrences(failure.context,
                                   probe->shutdownMessage),
                  1U);
    }

    TEST(RenderThreadRuntimeValidation,
         OnlyNativeDeviceLossClassifiesAsDeviceLost)
    {
        using RenderRuntimeDetail::ClassifyFailedNativeDrain;
        using RenderRuntimeDetail::ClassifyNativeRuntimeStatus;
        EXPECT_EQ(ClassifyNativeRuntimeStatus(RHIDeviceRuntimeStatus::Ready),
                  RenderRuntimeCode::Running);
        EXPECT_EQ(ClassifyNativeRuntimeStatus(RHIDeviceRuntimeStatus::FatalError),
                  RenderRuntimeCode::OwnershipViolation);
        EXPECT_EQ(ClassifyNativeRuntimeStatus(RHIDeviceRuntimeStatus::DeviceLost),
                  RenderRuntimeCode::DeviceLost);
        EXPECT_EQ(ClassifyFailedNativeDrain(RHIDeviceRuntimeStatus::Ready),
                  RenderShutdownCode::ExecutorJoinFailed);
        EXPECT_EQ(ClassifyFailedNativeDrain(RHIDeviceRuntimeStatus::FatalError),
                  RenderShutdownCode::ExecutorJoinFailed);
        EXPECT_EQ(ClassifyFailedNativeDrain(RHIDeviceRuntimeStatus::DeviceLost),
                  RenderShutdownCode::DeviceLost);
    }

    TEST(RenderThreadRuntimeValidation,
         NativeLossDuringFatalFrameTeardownPreservesFirstRuntimeFailure)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->frameCode = RenderRuntimeCode::OwnershipViolation;
        probe->frameMessage = "Accepted frame failed to retire its acquired presentation image";
        probe->shutdownCode = RenderShutdownCode::DeviceLost;
        probe->shutdownNativeError = 0xfffffffcU;
        probe->shutdownMessage = "Vulkan device idle wait failed: VK_ERROR_DEVICE_LOST";
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::Vulkan;
        auto surface = MakeSurface();
        surface.backendWindow = surface.nativeWindow;
        probe->shutdownBackend = RHIBackendType::Vulkan;
        RenderThreadRuntime runtime(
            config,
            surface,
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(901)).code,
                  RenderFramePublishCode::Accepted);

        const RenderShutdownResult shutdown = runtime.Stop();
        EXPECT_EQ(shutdown.code, RenderShutdownCode::DeviceLost);
        EXPECT_EQ(shutdown.resultClass, RenderResultClass::RuntimeFatal);
        EXPECT_EQ(shutdown.lifecycle, RenderLifecycleState::Failed);
        EXPECT_EQ(shutdown.terminalCause, RenderTerminalCause::DeviceLost);
        EXPECT_EQ(shutdown.teardownMode, RenderTeardownMode::DeviceLostTeardown);
        EXPECT_EQ(shutdown.nativeError, probe->shutdownNativeError);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code, RenderRuntimeCode::OwnershipViolation);

        const auto diagnostics = runtime.GetDiagnosticsSnapshot();
        const auto& failure = diagnostics.lastFailure;
        ASSERT_TRUE(failure.available);
        EXPECT_EQ(failure.runtime.code, RenderRuntimeCode::OwnershipViolation);
        EXPECT_EQ(failure.runtime.message, probe->frameMessage);
        EXPECT_EQ(failure.shutdown.code, RenderShutdownCode::DeviceLost);
        EXPECT_EQ(failure.shutdown.message, probe->shutdownMessage);
        EXPECT_EQ(CountOccurrences(failure.context, probe->frameMessage), 1U);
        EXPECT_EQ(CountOccurrences(failure.context, probe->shutdownMessage), 1U);
        EXPECT_EQ(diagnostics.lastPresentedFrameSequence, 0U);
    }

    TEST(RenderThreadRuntimeValidation,
         DedicatedBootstrapIsCoveredByRuntimeStartupWatchdog)
    {
        auto consumerProbe =
            std::make_shared<RenderFrameConsumerTestProbe>();
        auto bootstrapHook =
            std::make_shared<BlockingRuntimeBootstrapHook>();
        auto joinProbe = std::make_shared<RenderExecutorJoinTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.startupWatchdog = 20ms;
        config.shutdownWatchdog = RVX_TEST_TIMEOUT;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateJoinRecordingDedicatedExecutor(joinProbe, bootstrapHook),
            CreateRecordingRenderFrameConsumer(consumerProbe));

        RenderRuntimeResult startResult;
        CompletionSignal startCompletion;
        std::thread starter([&]() {
            startResult = runtime.Start();
            startCompletion.Complete();
        });

        ASSERT_TRUE(bootstrapHook->WaitUntilEntered(RVX_TEST_TIMEOUT));
        const auto terminalDeadline =
            std::chrono::steady_clock::now() + 250ms;
        bool terminalPublished = false;
        while (std::chrono::steady_clock::now() < terminalDeadline)
        {
            if (runtime.GetLastRuntimeResult().code ==
                RenderRuntimeCode::StartupTimedOut)
            {
                terminalPublished = true;
                break;
            }
            std::this_thread::yield();
        }
        EXPECT_TRUE(terminalPublished);
        EXPECT_FALSE(startCompletion.Wait(1ms));

        bootstrapHook->Release();
        starter.join();
        EXPECT_EQ(startResult.code, RenderRuntimeCode::StartupTimedOut);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::StartupTimedOut);
        EXPECT_EQ(joinProbe->GetCallCount(), 1U);
        EXPECT_EQ(joinProbe->GetLastCode(), RenderExecutorJoinCode::Joined);
        EXPECT_EQ(consumerProbe->GetShutdownThread(),
                  consumerProbe->GetDestructionThread());
        EXPECT_NE(consumerProbe->GetShutdownThread(),
                  std::this_thread::get_id());
    }

    TEST(RenderThreadRuntimeValidation,
         WakeCannotBeLostBetweenPredicateAndWaitRegistration)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        auto waitHook = std::make_shared<BlockingWaitPredicateHook>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe),
            nullptr,
            nullptr,
            nullptr,
            waitHook);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        waitHook->Arm();
        // The render thread may already be inside the hook, holding the wait
        // lock. Waking from this thread would then block before the release.
        std::thread rearm([&runtime]() { runtime.Wake(); });

        const bool waitWindowEntered =
            waitHook->WaitUntilEntered(RVX_TEST_TIMEOUT);
        if (!waitWindowEntered)
        {
            waitHook->Release();
            rearm.join();
            EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
            FAIL() << "Render thread did not enter the guarded wait window";
            return;
        }
        const uint64 pumpIterationsBeforeWake =
            runtime.GetDiagnosticsSnapshot().pumpIterationCount;
        CompletionSignal wakeComplete;
        std::thread waker([&]() {
            runtime.Wake();
            wakeComplete.Complete();
        });
        const bool completedBeforeWaitRelease =
            wakeComplete.Wait(100ms);
        waitHook->Release();
        rearm.join();
        waker.join();

        EXPECT_FALSE(completedBeforeWaitRelease);
        const bool wakeObserved = WaitForPumpIterationCount(
            runtime, pumpIterationsBeforeWake + 1U);
        if (!wakeObserved)
        {
            EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
            FAIL() << "Render thread did not consume the guarded wake";
            return;
        }
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         TerminalSealWaitsForInFlightFramePublication)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        auto publicationHook = std::make_shared<BlockingPublicationHook>(
            RenderPublicationPath::Frame);
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe),
            nullptr,
            nullptr,
            publicationHook);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        RenderFramePublishResult publishResult;
        std::thread publisher([&]() {
            publishResult = PublishFrame(runtime, MakePacket(7001));
        });
        ASSERT_TRUE(publicationHook->WaitUntilEntered(RVX_TEST_TIMEOUT));

        RenderShutdownResult shutdown;
        CompletionSignal stopCompletion;
        std::thread stopper([&]() {
            shutdown = runtime.Stop();
            stopCompletion.Complete();
        });
        ASSERT_TRUE(publicationHook->WaitUntilSealEntered(RVX_TEST_TIMEOUT));
        EXPECT_FALSE(stopCompletion.Wait(100ms));

        publicationHook->Release();
        publisher.join();
        stopper.join();
        EXPECT_EQ(publishResult.code, RenderFramePublishCode::Accepted);
        EXPECT_EQ(shutdown.code, RenderShutdownCode::Completed);
        EXPECT_EQ(PublishFrame(runtime, MakePacket(7002)).code,
                  RenderFramePublishCode::ShuttingDown);
    }

    TEST(RenderThreadRuntimeValidation,
         TerminalSealWaitsForInFlightResizePublication)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        auto publicationHook = std::make_shared<BlockingPublicationHook>(
            RenderPublicationPath::Resize);
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe),
            nullptr,
            nullptr,
            publicationHook);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        RenderResizeResult resizeResult;
        std::thread publisher([&]() {
            resizeResult = runtime.RequestResize(MakeSurface(2, 80, 80));
        });
        ASSERT_TRUE(publicationHook->WaitUntilEntered(RVX_TEST_TIMEOUT));

        RenderShutdownResult shutdown;
        CompletionSignal stopCompletion;
        std::thread stopper([&]() {
            shutdown = runtime.Stop();
            stopCompletion.Complete();
        });
        ASSERT_TRUE(publicationHook->WaitUntilSealEntered(RVX_TEST_TIMEOUT));
        EXPECT_FALSE(stopCompletion.Wait(100ms));

        publicationHook->Release();
        publisher.join();
        stopper.join();
        EXPECT_EQ(resizeResult.code, RenderResizeCode::Accepted);
        EXPECT_EQ(shutdown.code, RenderShutdownCode::Completed);
        EXPECT_EQ(runtime.RequestResize(MakeSurface(3, 96, 96)).code,
                  RenderResizeCode::ShuttingDown);
    }

    TEST(RenderThreadRuntimeValidation,
         TerminalSealWaitsForInFlightUploadAndRetainsCpuPayload)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        auto publicationHook = std::make_shared<BlockingPublicationHook>(
            RenderPublicationPath::Upload);
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        auto runtime = std::make_unique<RenderThreadRuntime>(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe),
            nullptr,
            nullptr,
            publicationHook);
        ASSERT_EQ(runtime->Start().code, RenderRuntimeCode::Running);
        PendingGatewayWork work = PrepareGatewayWork(*runtime, 7201);
        std::weak_ptr<const ResourceUploadRequest> payload = work.request;

        RenderUploadEnqueueResult uploadResult;
        std::thread publisher([&]() {
            uploadResult = runtime->TryEnqueueUpload(work.request);
        });
        ASSERT_TRUE(publicationHook->WaitUntilEntered(RVX_TEST_TIMEOUT));

        RenderShutdownResult shutdown;
        CompletionSignal stopCompletion;
        std::thread stopper([&]() {
            shutdown = runtime->Stop();
            stopCompletion.Complete();
        });
        ASSERT_TRUE(publicationHook->WaitUntilSealEntered(RVX_TEST_TIMEOUT));
        EXPECT_FALSE(stopCompletion.Wait(100ms));

        publicationHook->Release();
        publisher.join();
        stopper.join();
        EXPECT_EQ(uploadResult.code, RenderUploadEnqueueCode::Accepted);
        EXPECT_EQ(shutdown.code, RenderShutdownCode::Completed);
        EXPECT_EQ(runtime->TryEnqueueUpload(work.request).code,
                  RenderUploadEnqueueCode::ShuttingDown);
        work.request.reset();
        EXPECT_TRUE(payload.expired());
        runtime.reset();
        EXPECT_TRUE(payload.expired());
    }

    TEST(RenderThreadRuntimeValidation,
         StartupTimeoutRejectsLateAcknowledgementAndJoinsExecutor)
    {
        auto consumerProbe =
            std::make_shared<RenderFrameConsumerTestProbe>();
        consumerProbe->BlockStartup();
        auto joinProbe = std::make_shared<RenderExecutorJoinTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.startupWatchdog = 20ms;
        config.shutdownWatchdog = RVX_TEST_TIMEOUT;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateJoinRecordingDedicatedExecutor(joinProbe),
            CreateRecordingRenderFrameConsumer(consumerProbe));
        const PendingGatewayWork work = PrepareGatewayWork(runtime, 5001);

        bool observedTimeout = false;
        std::thread lateAcknowledgement([&]() {
            const auto deadline =
                std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
            while (std::chrono::steady_clock::now() < deadline)
            {
                if (runtime.GetLastRuntimeResult().code ==
                    RenderRuntimeCode::StartupTimedOut)
                {
                    observedTimeout = true;
                    break;
                }
                std::this_thread::yield();
            }
            consumerProbe->ReleaseStartup();
        });

        const RenderRuntimeResult result = runtime.Start();
        lateAcknowledgement.join();
        ASSERT_TRUE(consumerProbe->WaitForEventCount(
            RenderRuntimeTestEvent::Shutdown, 1U, RVX_TEST_TIMEOUT));

        ASSERT_TRUE(observedTimeout);
        EXPECT_EQ(result.code, RenderRuntimeCode::StartupTimedOut);
        EXPECT_EQ(result.resultClass, RenderResultClass::RuntimeFatal);
        EXPECT_EQ(result.lifecycle, RenderLifecycleState::Failed);
        EXPECT_EQ(result.terminalCause,
                  RenderTerminalCause::WatchdogTimeout);
        EXPECT_EQ(result.teardownMode, RenderTeardownMode::FatalTimeout);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::StartupTimedOut);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().lifecycle,
                  RenderLifecycleState::Failed);
        EXPECT_EQ(joinProbe->GetCallCount(), 1U);
        EXPECT_EQ(joinProbe->GetLastCode(),
                  RenderExecutorJoinCode::Joined);
        EXPECT_EQ(consumerProbe->GetShutdownThread(),
                  consumerProbe->GetStartupThread());
        EXPECT_EQ(consumerProbe->GetDestructionThread(),
                  consumerProbe->GetStartupThread());
        ExpectTerminalPublicationSealed(runtime, work, 5002);
    }

    TEST(RenderThreadRuntimeValidation,
         StartupTimeoutWinsPreAcknowledgementPublicationWindow)
    {
        auto consumerProbe =
            std::make_shared<RenderFrameConsumerTestProbe>();
        auto lifecycleHook =
            std::make_shared<RenderRuntimeLifecycleTestHook>();
        auto joinProbe = std::make_shared<RenderExecutorJoinTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.startupWatchdog = 50ms;
        config.shutdownWatchdog = RVX_TEST_TIMEOUT;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateJoinRecordingDedicatedExecutor(joinProbe),
            CreateRecordingRenderFrameConsumer(consumerProbe),
            lifecycleHook);

        std::atomic<bool> hookEntered = false;
        std::atomic<bool> timeoutPublishedBeforeRelease = false;
        std::thread releasePublication([&]() {
            hookEntered.store(
                lifecycleHook->WaitUntilEntered(RVX_TEST_TIMEOUT),
                std::memory_order_release);
            const auto deadline =
                std::chrono::steady_clock::now() + 1s;
            while (std::chrono::steady_clock::now() < deadline)
            {
                if (runtime.GetLastRuntimeResult().code ==
                    RenderRuntimeCode::StartupTimedOut)
                {
                    timeoutPublishedBeforeRelease.store(
                        true, std::memory_order_release);
                    break;
                }
                std::this_thread::yield();
            }
            lifecycleHook->Release();
        });

        const auto startTime = std::chrono::steady_clock::now();
        const RenderRuntimeResult result = runtime.Start();
        const auto elapsed =
            std::chrono::steady_clock::now() - startTime;
        releasePublication.join();
        if (result.code == RenderRuntimeCode::Running)
        {
            (void)runtime.Stop();
        }

        EXPECT_TRUE(hookEntered.load(std::memory_order_acquire));
        EXPECT_TRUE(timeoutPublishedBeforeRelease.load(
            std::memory_order_acquire));
        EXPECT_LT(elapsed, 500ms);
        EXPECT_EQ(result.code, RenderRuntimeCode::StartupTimedOut);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::StartupTimedOut);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().lifecycle,
                  RenderLifecycleState::Failed);
        EXPECT_EQ(joinProbe->GetCallCount(), 1U);
        EXPECT_EQ(joinProbe->GetLastCode(),
                  RenderExecutorJoinCode::Joined);
        EXPECT_EQ(consumerProbe->GetShutdownThread(),
                  consumerProbe->GetStartupThread());
    }

    TEST(RenderThreadRuntimeValidation,
         StartupJoinFailureInvokesFatalPolicyAfterDiagnostics)
    {
        auto consumerProbe =
            std::make_shared<RenderFrameConsumerTestProbe>();
        consumerProbe->startupCode =
            RenderRuntimeCode::DeviceCreationFailed;
        auto joinProbe = std::make_shared<RenderExecutorJoinTestProbe>();
        auto fatalPolicy =
            std::make_shared<RenderFatalPolicyTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateSequencedJoinInlineRenderExecutor(
                {RenderExecutorJoinCode::TimedOut,
                 RenderExecutorJoinCode::Joined},
                joinProbe),
            CreateRecordingRenderFrameConsumer(consumerProbe),
            nullptr,
            fatalPolicy);

        bool intercepted = false;
        try
        {
            (void)runtime.Start();
        }
        catch (const RenderFatalPolicyIntercept&)
        {
            intercepted = true;
        }

        EXPECT_TRUE(intercepted);
        EXPECT_EQ(fatalPolicy->GetCallCount(), 1U);
        EXPECT_EQ(joinProbe->GetCallCount(), 1U);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::DeviceCreationFailed);
        EXPECT_EQ(runtime.GetLastShutdownResult().code,
                  RenderShutdownCode::TimedOut);
        const RenderDiagnosticsSnapshot fatalDiagnostics =
            fatalPolicy->GetDiagnostics();
        EXPECT_EQ(fatalDiagnostics.lastFailure.runtime.code,
                  RenderRuntimeCode::DeviceCreationFailed);
        EXPECT_EQ(fatalDiagnostics.lastFailure.shutdown.code,
                  RenderShutdownCode::TimedOut);

        const RenderShutdownResult retry = runtime.Stop();
        EXPECT_EQ(joinProbe->GetCallCount(), 2U);
        EXPECT_EQ(retry.code, RenderShutdownCode::TimedOut);
        EXPECT_EQ(runtime.GetLastShutdownResult().code,
                  RenderShutdownCode::TimedOut);
    }

    TEST(RenderThreadRuntimeValidation,
         StartupPublicationWindowUsesBoundedFatalPolicy)
    {
        auto consumerProbe =
            std::make_shared<RenderFrameConsumerTestProbe>();
        auto publicationHook =
            std::make_shared<RenderRuntimePublicationTestHook>();
        auto fatalPolicy =
            std::make_shared<RenderFatalPolicyTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.startupWatchdog = 20ms;
        config.shutdownWatchdog = 50ms;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(consumerProbe),
            publicationHook,
            fatalPolicy);

        bool intercepted = false;
        try
        {
            (void)runtime.Start();
        }
        catch (const RenderFatalPolicyIntercept&)
        {
            intercepted = true;
        }

        ASSERT_TRUE(publicationHook->WaitUntilEntered(RVX_TEST_TIMEOUT));
        EXPECT_TRUE(intercepted);
        EXPECT_EQ(fatalPolicy->GetCallCount(), 1U);
        const RenderDiagnosticsSnapshot fatalDiagnostics =
            fatalPolicy->GetDiagnostics();
        EXPECT_EQ(fatalDiagnostics.lastFailure.runtime.code,
                  RenderRuntimeCode::StartupTimedOut);
        EXPECT_EQ(fatalDiagnostics.lastFailure.shutdown.code,
                  RenderShutdownCode::TimedOut);

        publicationHook->Release();
        ASSERT_TRUE(consumerProbe->WaitForEventCount(
            RenderRuntimeTestEvent::Shutdown, 1U, RVX_TEST_TIMEOUT));
        const RenderShutdownResult retry = runtime.Stop();
        EXPECT_EQ(retry.code, RenderShutdownCode::TimedOut);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::StartupTimedOut);
        EXPECT_EQ(runtime.GetLastShutdownResult().code,
                  RenderShutdownCode::TimedOut);
    }

    TEST(RenderThreadRuntimeValidation,
         StartupJoinRejectionInvokesFatalPolicyAfterDiagnostics)
    {
        auto consumerProbe =
            std::make_shared<RenderFrameConsumerTestProbe>();
        consumerProbe->startupCode =
            RenderRuntimeCode::DeviceCreationFailed;
        auto joinProbe = std::make_shared<RenderExecutorJoinTestProbe>();
        auto fatalPolicy =
            std::make_shared<RenderFatalPolicyTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateSequencedJoinInlineRenderExecutor(
                {RenderExecutorJoinCode::NotStarted,
                 RenderExecutorJoinCode::Joined},
                joinProbe),
            CreateRecordingRenderFrameConsumer(consumerProbe),
            nullptr,
            fatalPolicy);

        bool intercepted = false;
        try
        {
            (void)runtime.Start();
        }
        catch (const RenderFatalPolicyIntercept&)
        {
            intercepted = true;
        }

        EXPECT_TRUE(intercepted);
        EXPECT_EQ(fatalPolicy->GetCallCount(), 1U);
        EXPECT_EQ(joinProbe->GetCallCount(), 1U);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::DeviceCreationFailed);
        EXPECT_EQ(runtime.GetLastShutdownResult().code,
                  RenderShutdownCode::ExecutorJoinFailed);
        const RenderDiagnosticsSnapshot fatalDiagnostics =
            fatalPolicy->GetDiagnostics();
        EXPECT_EQ(fatalDiagnostics.lastFailure.runtime.code,
                  RenderRuntimeCode::DeviceCreationFailed);
        EXPECT_EQ(fatalDiagnostics.lastFailure.shutdown.code,
                  RenderShutdownCode::ExecutorJoinFailed);

        const RenderShutdownResult retry = runtime.Stop();
        EXPECT_EQ(joinProbe->GetCallCount(), 2U);
        EXPECT_EQ(retry.code, RenderShutdownCode::ExecutorJoinFailed);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::DeviceCreationFailed);
    }

    TEST(RenderThreadRuntimeValidation,
         NormalShutdownTimeoutInvokesFatalPolicyAndRetryPreservesFailure)
    {
        auto consumerProbe =
            std::make_shared<RenderFrameConsumerTestProbe>();
        auto joinProbe = std::make_shared<RenderExecutorJoinTestProbe>();
        auto fatalPolicy =
            std::make_shared<RenderFatalPolicyTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateSequencedJoinInlineRenderExecutor(
                {RenderExecutorJoinCode::TimedOut,
                 RenderExecutorJoinCode::Joined},
                joinProbe),
            CreateRecordingRenderFrameConsumer(consumerProbe),
            nullptr,
            fatalPolicy);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        bool intercepted = false;
        try
        {
            (void)runtime.Stop();
        }
        catch (const RenderFatalPolicyIntercept&)
        {
            intercepted = true;
        }

        EXPECT_TRUE(intercepted);
        EXPECT_EQ(fatalPolicy->GetCallCount(), 1U);
        EXPECT_EQ(joinProbe->GetCallCount(), 1U);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::ShutdownTimedOut);
        EXPECT_EQ(runtime.GetLastShutdownResult().code,
                  RenderShutdownCode::TimedOut);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().lifecycle,
                  RenderLifecycleState::Failed);
        const RenderDiagnosticsSnapshot fatalDiagnostics =
            fatalPolicy->GetDiagnostics();
        EXPECT_EQ(fatalDiagnostics.lastFailure.runtime.code,
                  RenderRuntimeCode::ShutdownTimedOut);
        EXPECT_EQ(fatalDiagnostics.lastFailure.shutdown.code,
                  RenderShutdownCode::TimedOut);

        const RenderShutdownResult retry = runtime.Stop();
        EXPECT_EQ(joinProbe->GetCallCount(), 2U);
        EXPECT_EQ(retry.code, RenderShutdownCode::TimedOut);
        EXPECT_EQ(runtime.GetLastShutdownResult().code,
                  RenderShutdownCode::TimedOut);
    }

    TEST(RenderThreadRuntimeValidation,
         NormalJoinRejectionInvokesFatalPolicyAfterDiagnostics)
    {
        auto consumerProbe =
            std::make_shared<RenderFrameConsumerTestProbe>();
        auto joinProbe = std::make_shared<RenderExecutorJoinTestProbe>();
        auto fatalPolicy =
            std::make_shared<RenderFatalPolicyTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateSequencedJoinInlineRenderExecutor(
                {RenderExecutorJoinCode::NotStarted,
                 RenderExecutorJoinCode::Joined},
                joinProbe),
            CreateRecordingRenderFrameConsumer(consumerProbe),
            nullptr,
            fatalPolicy);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        bool intercepted = false;
        try
        {
            (void)runtime.Stop();
        }
        catch (const RenderFatalPolicyIntercept&)
        {
            intercepted = true;
        }

        EXPECT_TRUE(intercepted);
        EXPECT_EQ(fatalPolicy->GetCallCount(), 1U);
        EXPECT_EQ(joinProbe->GetCallCount(), 1U);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::OwnershipViolation);
        EXPECT_EQ(runtime.GetLastShutdownResult().code,
                  RenderShutdownCode::ExecutorJoinFailed);
        const RenderDiagnosticsSnapshot fatalDiagnostics =
            fatalPolicy->GetDiagnostics();
        EXPECT_EQ(fatalDiagnostics.lastFailure.runtime.code,
                  RenderRuntimeCode::OwnershipViolation);
        EXPECT_EQ(fatalDiagnostics.lastFailure.shutdown.code,
                  RenderShutdownCode::ExecutorJoinFailed);

        const RenderShutdownResult retry = runtime.Stop();
        EXPECT_EQ(joinProbe->GetCallCount(), 2U);
        EXPECT_EQ(retry.code, RenderShutdownCode::ExecutorJoinFailed);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::OwnershipViolation);
    }

    TEST(RenderThreadRuntimeValidation,
         StartupTimeoutIdentitySurvivesLateUnhandledException)
    {
        auto consumerProbe =
            std::make_shared<RenderFrameConsumerTestProbe>();
        auto lifecycleHook =
            std::make_shared<RenderRuntimeLifecycleTestHook>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.startupWatchdog = 50ms;
        config.shutdownWatchdog = RVX_TEST_TIMEOUT;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(consumerProbe),
            lifecycleHook);

        std::atomic<bool> timeoutObserved = false;
        std::atomic<bool> hookEntered = false;
        std::thread lateUnhandled([&]() {
            hookEntered.store(
                lifecycleHook->WaitUntilEntered(RVX_TEST_TIMEOUT),
                std::memory_order_release);
            const auto deadline =
                std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
            while (std::chrono::steady_clock::now() < deadline)
            {
                if (runtime.GetLastRuntimeResult().code ==
                    RenderRuntimeCode::StartupTimedOut)
                {
                    timeoutObserved.store(true, std::memory_order_release);
                    runtime.OnUnhandledExecutorException();
                    break;
                }
                std::this_thread::yield();
            }
            lifecycleHook->Release();
        });

        const RenderRuntimeResult result = runtime.Start();
        lateUnhandled.join();

        ASSERT_TRUE(hookEntered.load(std::memory_order_acquire));
        ASSERT_TRUE(timeoutObserved.load(std::memory_order_acquire));
        EXPECT_EQ(result.code, RenderRuntimeCode::StartupTimedOut);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::StartupTimedOut);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().lastFailure.runtime.code,
                  RenderRuntimeCode::StartupTimedOut);
    }

    TEST(RenderThreadRuntimeValidation,
         TransportFatalFailsOnOwnerAndSealsPublication)
    {
        auto consumerProbe =
            std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(consumerProbe));
        const PendingGatewayWork work = PrepareGatewayWork(runtime, 5101);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        RenderThreadRuntimeTestAccess::ReportTransportFatal(
            runtime, "forced transport invariant failure");
        ASSERT_TRUE(consumerProbe->WaitForEventCount(
            RenderRuntimeTestEvent::Shutdown, 1U, RVX_TEST_TIMEOUT));
        (void)runtime.Stop();

        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::OwnershipViolation);
        EXPECT_EQ(runtime.GetLastRuntimeResult().lifecycle,
                  RenderLifecycleState::Failed);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().lastFailure.runtime.code,
                  RenderRuntimeCode::OwnershipViolation);
        ExpectTerminalPublicationSealed(runtime, work, 5102);
    }

    TEST(RenderThreadRuntimeValidation,
         ReleaseInvariantFatalDoesNotReenterPublicationGate)
    {
        EXPECT_EXIT(
            {
                auto probe =
                    std::make_shared<RenderFrameConsumerTestProbe>();
                RenderRuntimeConfig config;
                config.backendType = RHIBackendType::DX11;
                RenderThreadRuntime runtime(
                    config,
                    MakeSurface(),
                    RenderExecutorKind::Dedicated,
                    CreateDedicatedRenderExecutor(),
                    CreateRecordingRenderFrameConsumer(probe));
                if (runtime.Start().code != RenderRuntimeCode::Running)
                {
                    std::_Exit(81);
                }
                const RenderResourceReserveResult reserve =
                    runtime.ReserveResource(
                        AssetId{5151}, RenderResourceKind::Texture);
                if (reserve.code != RenderResourceReserveCode::Reserved)
                {
                    std::_Exit(82);
                }
                RenderThreadRuntimeTestAccess::
                    ForceReleasePublicationInvariantFailure(runtime);

                std::thread watchdog([probe]() {
                    if (!probe->WaitForEventCount(
                            RenderRuntimeTestEvent::Shutdown,
                            1U,
                            RVX_TEST_TIMEOUT))
                    {
                        std::_Exit(89);
                    }
                });

                if (runtime.RequestRelease(reserve.handle).code !=
                    RenderReleaseCode::Accepted)
                {
                    std::_Exit(83);
                }
                watchdog.join();
                const RenderShutdownResult shutdown = runtime.Stop();
                if (shutdown.code != RenderShutdownCode::Completed ||
                    runtime.GetLastRuntimeResult().code !=
                        RenderRuntimeCode::OwnershipViolation ||
                    probe->GetShutdownThread() !=
                        probe->GetDestructionThread() ||
                    probe->GetShutdownThread() == std::this_thread::get_id())
                {
                    std::_Exit(84);
                }
                std::_Exit(0);
            },
            testing::ExitedWithCode(0),
            "");
    }

    TEST(RenderThreadRuntimeValidation,
         GatewayIsSealedAfterEveryTerminalStartupFailure)
    {
        {
            auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            config.frameBuffering = 1;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::InlineTest,
                CreateInlineRenderExecutor(),
                CreateRecordingRenderFrameConsumer(probe));
            const PendingGatewayWork work =
                PrepareGatewayWork(runtime, 5201);
            ASSERT_EQ(runtime.Start().code,
                      RenderRuntimeCode::InvalidConfiguration);
            ExpectTerminalPublicationSealed(runtime, work, 5202);
        }
        {
            auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            config.swapChain.format = RHIFormat::Unknown;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::InlineTest,
                CreateInlineRenderExecutor(),
                CreateRecordingRenderFrameConsumer(probe));
            const PendingGatewayWork work =
                PrepareGatewayWork(runtime, 5251);
            ASSERT_EQ(runtime.Start().code,
                      RenderRuntimeCode::InvalidConfiguration);
            ExpectTerminalPublicationSealed(runtime, work, 5252);
        }
        {
            auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            NativeSurfaceDesc invalidSurface = MakeSurface();
            invalidSurface.nativeWindow = 0;
            RenderThreadRuntime runtime(
                config,
                invalidSurface,
                RenderExecutorKind::InlineTest,
                CreateInlineRenderExecutor(),
                CreateRecordingRenderFrameConsumer(probe));
            const PendingGatewayWork work =
                PrepareGatewayWork(runtime, 5301);
            ASSERT_EQ(runtime.Start().code,
                      RenderRuntimeCode::InvalidSurface);
            ExpectTerminalPublicationSealed(runtime, work, 5302);
        }
        {
            auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::Dedicated,
                CreateFailingRenderExecutor(77U),
                CreateRecordingRenderFrameConsumer(probe));
            const PendingGatewayWork work =
                PrepareGatewayWork(runtime, 5401);
            ASSERT_EQ(runtime.Start().code,
                      RenderRuntimeCode::ExecutorStartFailed);
            ExpectTerminalPublicationSealed(runtime, work, 5402);
        }
        {
            auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
            probe->startupCode = RenderRuntimeCode::DeviceCreationFailed;
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::InlineTest,
                CreateInlineRenderExecutor(),
                CreateRecordingRenderFrameConsumer(probe));
            const PendingGatewayWork work =
                PrepareGatewayWork(runtime, 5501);
            ASSERT_EQ(runtime.Start().code,
                      RenderRuntimeCode::DeviceCreationFailed);
            ExpectTerminalPublicationSealed(runtime, work, 5502);
        }
    }

    TEST(RenderThreadRuntimeValidation,
         UnknownConsumerRuntimeCodeNormalizesToOwnershipViolation)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->startupCode = static_cast<RenderRuntimeCode>(255);
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));

        const RenderRuntimeResult result = runtime.Start();

        EXPECT_EQ(result.code, RenderRuntimeCode::OwnershipViolation);
        EXPECT_EQ(result.resultClass, RenderResultClass::RuntimeFatal);
        EXPECT_EQ(result.lifecycle, RenderLifecycleState::Failed);
        EXPECT_EQ(result.terminalCause,
                  RenderTerminalCause::OwnershipViolation);
        EXPECT_NE(result.message.find("undeclared"), std::string::npos);
        EXPECT_TRUE(IsDeclaredRenderRuntimeCode(result.code));
    }

    TEST(RenderThreadRuntimeValidation,
         UnknownConfiguredExecutorAndBackendAreInvalidConfiguration)
    {
        {
            auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                static_cast<RenderExecutorKind>(255),
                CreateInlineRenderExecutor(),
                CreateRecordingRenderFrameConsumer(probe));

            const RenderRuntimeResult result = runtime.Start();
            EXPECT_EQ(result.code,
                      RenderRuntimeCode::InvalidConfiguration);
            EXPECT_EQ(result.executor, RenderExecutorKind::None);
            EXPECT_EQ(result.backend, RHIBackendType::DX11);
            const RenderDiagnosticsSnapshot diagnostics =
                runtime.GetDiagnosticsSnapshot();
            EXPECT_EQ(diagnostics.executor, RenderExecutorKind::None);
            EXPECT_EQ(diagnostics.backend, RHIBackendType::DX11);
        }
        {
            auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
            RenderRuntimeConfig config;
            config.backendType = static_cast<RHIBackendType>(255);
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::InlineTest,
                CreateInlineRenderExecutor(),
                CreateRecordingRenderFrameConsumer(probe));

            const RenderRuntimeResult result = runtime.Start();
            EXPECT_EQ(result.code,
                      RenderRuntimeCode::InvalidConfiguration);
            EXPECT_EQ(result.executor, RenderExecutorKind::InlineTest);
            EXPECT_EQ(result.backend, RHIBackendType::None);
            const RenderDiagnosticsSnapshot diagnostics =
                runtime.GetDiagnosticsSnapshot();
            EXPECT_EQ(diagnostics.executor,
                      RenderExecutorKind::InlineTest);
            EXPECT_EQ(diagnostics.backend, RHIBackendType::None);
        }
    }

    TEST(RenderThreadRuntimeValidation,
         UnknownConsumerRuntimeBackendBecomesOwnershipViolation)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->startupBackend = static_cast<RHIBackendType>(255);
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));

        const RenderRuntimeResult result = runtime.Start();

        EXPECT_EQ(result.code, RenderRuntimeCode::OwnershipViolation);
        EXPECT_EQ(result.resultClass, RenderResultClass::RuntimeFatal);
        EXPECT_EQ(result.backend, RHIBackendType::None);
        EXPECT_NE(result.message.find("backend"), std::string::npos);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().backend,
                  RHIBackendType::DX11);
    }

    TEST(RenderThreadRuntimeValidation,
         UnknownConsumerShutdownCodeNormalizesToFatalShutdown)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->shutdownCode = static_cast<RenderShutdownCode>(255);
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        const RenderShutdownResult result = runtime.Stop();

        EXPECT_EQ(result.code, RenderShutdownCode::ExecutorJoinFailed);
        EXPECT_EQ(result.resultClass, RenderResultClass::RuntimeFatal);
        EXPECT_EQ(result.lifecycle, RenderLifecycleState::Failed);
        EXPECT_NE(result.message.find("undeclared"), std::string::npos);
        EXPECT_TRUE(IsDeclaredRenderShutdownCode(result.code));
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::OwnershipViolation);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().lastFailure.runtime.code,
                  RenderRuntimeCode::OwnershipViolation);
    }

    TEST(RenderThreadRuntimeValidation,
         UnknownConsumerShutdownBackendBecomesContractFatal)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->shutdownBackend = static_cast<RHIBackendType>(255);
        probe->shutdownNativeError = 919U;
        probe->shutdownMessage = "cleanup returned unknown backend";
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        const RenderShutdownResult result = runtime.Stop();

        EXPECT_EQ(result.code,
                  RenderShutdownCode::ExecutorJoinFailed);
        EXPECT_EQ(result.resultClass, RenderResultClass::RuntimeFatal);
        EXPECT_EQ(result.backend, RHIBackendType::None);
        EXPECT_EQ(result.nativeError, 919U);
        EXPECT_NE(result.message.find("backend"), std::string::npos);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::OwnershipViolation);
        EXPECT_EQ(runtime.GetLastRuntimeResult().backend,
                  RHIBackendType::None);
    }

    TEST(RenderThreadRuntimeValidation,
         ThrowingConsumerBecomesUnhandledAndTearsDownOnOwner)
    {
        EXPECT_EXIT(
            {
                auto probe =
                    std::make_shared<RenderFrameConsumerTestProbe>();
                probe->throwOnFrame = true;
                RenderRuntimeConfig config;
                config.backendType = RHIBackendType::DX11;
                RenderThreadRuntime runtime(
                    config,
                    MakeSurface(),
                    RenderExecutorKind::InlineTest,
                    CreateInlineRenderExecutor(),
                    CreateRecordingRenderFrameConsumer(probe));
                if (runtime.Start().code != RenderRuntimeCode::Running)
                {
                    std::_Exit(11);
                }
                if (PublishFrame(runtime, MakePacket(6001)).code !=
                    RenderFramePublishCode::Accepted)
                {
                    std::_Exit(12);
                }
                if (runtime.GetLastRuntimeResult().code !=
                    RenderRuntimeCode::UnhandledException)
                {
                    std::_Exit(13);
                }
                if (probe->GetEventCount(RenderRuntimeTestEvent::Shutdown) !=
                        1U ||
                    probe->GetShutdownThread() != probe->GetStartupThread() ||
                    probe->GetDestructionThread() !=
                        probe->GetStartupThread())
                {
                    std::_Exit(14);
                }
                if (runtime.ReserveResource(
                               AssetId{6002},
                               RenderResourceKind::Material)
                        .code != RenderResourceReserveCode::ShuttingDown)
                {
                    std::_Exit(15);
                }
                (void)runtime.Stop();
                std::_Exit(0);
            },
            testing::ExitedWithCode(0),
            "");
    }

    TEST(RenderThreadRuntimeValidation,
         ThrowingDedicatedConsumerSealsEveryPublicationPath)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->throwOnFrame = true;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        const PendingGatewayWork work = PrepareGatewayWork(runtime, 6003);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(6003)).code,
                  RenderFramePublishCode::Accepted);
        const bool shutdownObserved = probe->WaitForEventCount(
            RenderRuntimeTestEvent::Shutdown, 1U, RVX_TEST_TIMEOUT);
        const RenderDiagnosticsSnapshot timeoutDiagnostics =
            runtime.GetDiagnosticsSnapshot();
        ASSERT_TRUE(shutdownObserved)
            << "frame events="
            << probe->GetEventCount(RenderRuntimeTestEvent::Frame)
            << ", lifecycle="
            << static_cast<uint32>(timeoutDiagnostics.lifecycle)
            << ", runtimeCode="
            << static_cast<uint32>(
                   runtime.GetLastRuntimeResult().code)
            << ", pumpIterations="
            << timeoutDiagnostics.pumpIterationCount
            << ", lastAcquired="
            << timeoutDiagnostics.lastAcquiredFrameSequence;
        (void)runtime.Stop();

        EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                  RenderRuntimeCode::UnhandledException);
        EXPECT_EQ(probe->GetShutdownThread(), probe->GetStartupThread());
        EXPECT_EQ(probe->GetDestructionThread(), probe->GetStartupThread());
        ExpectTerminalPublicationSealed(runtime, work, 6004);
    }

    TEST(RenderThreadRuntimeValidation, DiagnosticsPublicationIsImmutableAndOwned)
    {
        RenderDiagnosticsPublisher publisher;
        RenderDiagnosticsSnapshot first;
        first.publicationSequence = 1;
        first.lastTransition.message = "starting";
        publisher.Publish(first);
        const auto retained = publisher.AcquireShared();

        RenderDiagnosticsSnapshot second;
        second.publicationSequence = 2;
        second.lastTransition.message = "running";
        publisher.Publish(second);

        ASSERT_NE(retained, nullptr);
        EXPECT_EQ(retained->publicationSequence, 1U);
        EXPECT_EQ(retained->lastTransition.message, "starting");
        EXPECT_EQ(publisher.GetSnapshot().publicationSequence, 2U);
        EXPECT_EQ(publisher.GetSnapshot().lastTransition.message, "running");
    }

    TEST(RenderThreadRuntimeValidation, DiagnosticsWaitChecksPublicationBeforeBlocking)
    {
        RenderDiagnosticsPublisher publisher;
        RenderDiagnosticsSnapshot update;
        update.publicationSequence = 1;
        update.lastPresentedFrameSequence = 31;
        publisher.Publish(update);

        const auto alreadyExpired = std::chrono::steady_clock::now();
        const auto publication = publisher.WaitForChange(0, alreadyExpired);
        ASSERT_NE(publication, nullptr);
        EXPECT_EQ(publication->publicationSequence, 1U);
        EXPECT_EQ(publication->lastPresentedFrameSequence, 31U);

        const auto timeout = std::chrono::steady_clock::now() + 5ms;
        EXPECT_EQ(publisher.WaitForChange(1, timeout), nullptr);
        EXPECT_EQ(publisher.AcquireShared(), publication);
    }

    TEST(RenderThreadRuntimeValidation, DiagnosticsWaitNotifiesEveryConcurrentReader)
    {
        RenderDiagnosticsPublisher publisher;
        std::latch entering{2};
        const auto observe = [&]() {
            entering.count_down();
            return publisher.WaitForChange(
                0, std::chrono::steady_clock::now() + 2 * RVX_TEST_TIMEOUT);
        };
        auto first = std::async(std::launch::async, observe);
        auto second = std::async(std::launch::async, observe);
        entering.wait();

        EXPECT_EQ(first.wait_for(5ms), std::future_status::timeout);
        EXPECT_EQ(second.wait_for(5ms), std::future_status::timeout);
        RenderDiagnosticsSnapshot update;
        update.publicationSequence = 1;
        update.lastUnpresentedFrameSequence = 31;
        publisher.Publish(update);

        EXPECT_EQ(first.wait_for(RVX_TEST_TIMEOUT), std::future_status::ready);
        EXPECT_EQ(second.wait_for(RVX_TEST_TIMEOUT), std::future_status::ready);
        const auto firstObserved = first.get();
        const auto secondObserved = second.get();
        ASSERT_NE(firstObserved, nullptr);
        EXPECT_EQ(firstObserved->lastUnpresentedFrameSequence, 31U);
        EXPECT_EQ(firstObserved, secondObserved);
    }

    TEST(RenderThreadRuntimeValidation, DiagnosticsWaitObservesCompletionAndShutdown)
    {
        auto consumer = std::make_unique<DelayedRetirementFrameConsumer>();
        auto* const probe = consumer.get();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config, MakeSurface(), RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(), std::move(consumer));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(31)).code, RenderFramePublishCode::Accepted);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 31));

        const auto pinned = runtime.AcquireDiagnosticsSnapshot();
        ASSERT_NE(pinned, nullptr);
        ASSERT_EQ(pinned->lastPresentedFrameSequence, 31U);
        ASSERT_EQ(pinned->retirement.entryCount, 1U);
        const auto before = runtime.GetDiagnosticsSnapshot();
        ASSERT_EQ(before.retirement.entryCount, 1U);
        probe->ArmCompletion();
        ASSERT_TRUE(runtime.RequestCompletionPoll());

        auto publication = runtime.WaitForDiagnosticsChange(
            before.publicationSequence, std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT);
        const auto completionDeadline = std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (publication != nullptr && publication->retirement.entryCount != 0 &&
               std::chrono::steady_clock::now() < completionDeadline)
        {
            publication = runtime.WaitForDiagnosticsChange(
                publication->publicationSequence, completionDeadline);
        }
        ASSERT_NE(publication, nullptr);
        EXPECT_EQ(publication->retirement.entryCount, 0U);
        EXPECT_EQ(publication->lastSubmittedFrameSequence, 31U);
        EXPECT_EQ(publication->lastPresentedFrameSequence, 31U);
        EXPECT_EQ(probe->GetConsumedFrameCount(), 1U);

        const auto observeStop = [&runtime, sequence = publication->publicationSequence]() mutable {
            const auto deadline = std::chrono::steady_clock::now() + 2 * RVX_TEST_TIMEOUT;
            while (std::chrono::steady_clock::now() < deadline)
            {
                const auto next = runtime.WaitForDiagnosticsChange(sequence, deadline);
                if (next == nullptr || next->lifecycle == RenderLifecycleState::Stopped)
                {
                    return next;
                }
                sequence = next->publicationSequence;
            }
            return std::shared_ptr<const RenderDiagnosticsSnapshot>{};
        };
        auto stopped = std::async(std::launch::async, observeStop);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        EXPECT_EQ(stopped.wait_for(RVX_TEST_TIMEOUT), std::future_status::ready);
        const auto terminal = stopped.get();
        ASSERT_NE(terminal, nullptr);
        EXPECT_EQ(terminal->lifecycle, RenderLifecycleState::Stopped);
        EXPECT_EQ(publication->lifecycle, RenderLifecycleState::Running);
        EXPECT_EQ(terminal->lastPresentedFrameSequence, 31U);
        EXPECT_EQ(pinned->retirement.entryCount, 1U);
        EXPECT_EQ(pinned->lifecycle, RenderLifecycleState::Running);
        const auto finalPublication = runtime.AcquireDiagnosticsSnapshot();
        ASSERT_NE(finalPublication, nullptr);
        EXPECT_EQ(finalPublication->lifecycle, RenderLifecycleState::Stopped);
        EXPECT_GT(finalPublication->publicationSequence, pinned->publicationSequence);
        EXPECT_EQ(finalPublication->retirement.entryCount, 0U);
    }

    TEST(RenderThreadRuntimeValidation, FutureDiagnosticsAreExplicitlyUnavailable)
    {
        const RenderDiagnosticsSnapshot snapshot;
        for (const RenderQueueTimelineDiagnostics& queue : snapshot.queues)
        {
            EXPECT_FALSE(queue.available);
            EXPECT_EQ(queue.logicalQueue, RVX_RENDER_DIAGNOSTICS_UNAVAILABLE_INDEX);
            EXPECT_EQ(queue.physicalDomain, RVX_RENDER_DIAGNOSTICS_UNAVAILABLE_INDEX);
            EXPECT_EQ(queue.completionMode, RVX_RENDER_DIAGNOSTICS_UNAVAILABLE_INDEX);
            EXPECT_EQ(queue.timelineState, RVX_RENDER_DIAGNOSTICS_UNAVAILABLE_INDEX);
            EXPECT_EQ(queue.lastSubmittedValue, 0U);
            EXPECT_EQ(queue.lastCompletedValue, 0U);
        }
        EXPECT_EQ(snapshot.resources.stateCounts,
                  (std::array<uint64, 7>{}));
        EXPECT_EQ(snapshot.retirement.entryCount, 0U);
        EXPECT_EQ(snapshot.retirement.estimatedBytes, 0U);
        EXPECT_EQ(snapshot.retirement.oldestPendingCompletionValues,
                  (std::array<uint64, 3>{}));
        EXPECT_FALSE(snapshot.lastFailure.available);
    }

    TEST(RenderThreadRuntimeValidation,
         ReleaseDiagnosticsTolerateConsumerObservationAheadOfProducerStats)
    {
        const auto caughtUp =
            RenderRuntimeDetail::ObserveReleaseDiagnostics(
                0U, 1U, RenderReleaseQueueSnapshot{});
        EXPECT_EQ(caughtUp.currentUsage, 0U);
        EXPECT_EQ(caughtUp.oldestPendingGeneration, 0U);

        const auto pending =
            RenderRuntimeDetail::ObserveReleaseDiagnostics(
                2U, 1U, RenderReleaseQueueSnapshot{1U, 91U});
        EXPECT_EQ(pending.currentUsage, 1U);
        EXPECT_EQ(pending.oldestPendingGeneration, 91U);
    }

    TEST(RenderThreadRuntimeValidation, InvalidConfiguredStartupIsStructuredAndTerminal)
    {
        RenderSubsystem subsystem;
        RenderRuntimeConfig config;
        config.frameBuffering = 1;
        subsystem.Configure(
            config, MakeSurface(), MakeDeterministicShaderProviderFactory());

        EXPECT_THROW(subsystem.Initialize(), RenderSubsystemInitializationError);
        const RenderRuntimeResult result = subsystem.GetLastRuntimeResult();
        EXPECT_EQ(result.code, RenderRuntimeCode::InvalidConfiguration);
        EXPECT_EQ(result.resultClass, RenderResultClass::RuntimeFatal);
        EXPECT_EQ(result.lifecycle, RenderLifecycleState::Failed);
        EXPECT_EQ(result.terminalCause, RenderTerminalCause::StartupFailure);
        EXPECT_EQ(result.teardownMode, RenderTeardownMode::NormalDrain);
        EXPECT_THROW(subsystem.Configure(
                         RenderRuntimeConfig{},
                         MakeSurface(),
                         MakeDeterministicShaderProviderFactory()),
                     std::logic_error);
        EXPECT_FALSE(subsystem.IsReady());
    }

    TEST(RenderThreadRuntimeValidation,
         ConfigureAfterUnconfiguredInitializeAttemptIsRejected)
    {
        RenderSubsystem subsystem;
        EXPECT_THROW(subsystem.Initialize(), std::logic_error);
        EXPECT_THROW(
            subsystem.Configure(
                RenderRuntimeConfig{},
                MakeSurface(),
                MakeDeterministicShaderProviderFactory()),
            std::logic_error);
        EXPECT_FALSE(subsystem.IsReady());
    }

    TEST(RenderThreadRuntimeValidation, SubsystemDelegatesItsResourceGatewayCore)
    {
        RenderSubsystem subsystem;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        subsystem.Configure(
            config, MakeSurface(), MakeDeterministicShaderProviderFactory());
        IRenderResourceGateway& gateway = subsystem;
        const RenderResourceReserveResult reserve =
            gateway.ReserveResource(AssetId{17}, RenderResourceKind::Material);
        ASSERT_EQ(reserve.code, RenderResourceReserveCode::Reserved);
        ASSERT_TRUE(reserve.handle.IsValid());
        const RenderResourceStatus status =
            gateway.QueryResourceStatus(reserve.handle);
        EXPECT_EQ(status.code, RenderResourceStatusCode::Current);
        EXPECT_EQ(status.state, RenderResourcePublicState::Reserved);
    }

    TEST(RenderThreadRuntimeValidation,
         RuntimeReadinessUsesAcknowledgedRunningValueState)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_TRUE(runtime.IsReady());

        probe->frameCode =
            RenderRuntimeCode::RenderGraphValidationFailed;
        ASSERT_EQ(PublishFrame(runtime, MakePacket(7301)).code,
                  RenderFramePublishCode::Accepted);
        const RenderRuntimeResult frameResult =
            runtime.GetLastRuntimeResult();
        ASSERT_EQ(frameResult.code,
                  RenderRuntimeCode::RenderGraphValidationFailed);
        ASSERT_EQ(frameResult.lifecycle,
                  RenderLifecycleState::Running);
        EXPECT_TRUE(runtime.IsReady());
        const RenderDiagnosticsSnapshot rejectedDiagnostics =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(rejectedDiagnostics.lastAppliedFrameSequence, 0U);
        EXPECT_EQ(rejectedDiagnostics.lastSubmittedFrameSequence, 0U);
        EXPECT_EQ(rejectedDiagnostics.lastPresentedFrameSequence, 0U);

        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        EXPECT_FALSE(runtime.IsReady());
    }

    struct RuntimeCase
    {
        const char* name = nullptr;
        std::unique_ptr<IRenderExecutor> (*createExecutor)() = nullptr;
        RenderExecutorKind kind = RenderExecutorKind::None;
        bool dedicated = false;
    };

    void PrintTo(const RuntimeCase& value, std::ostream* stream)
    {
        *stream << value.name;
    }

    class RuntimeConformanceTest : public testing::TestWithParam<RuntimeCase>
    {
    };

    TEST_P(RuntimeConformanceTest, StartupFrameWakeIdleAndStopAreAcknowledged)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(config,
                                    MakeSurface(),
                                    GetParam().kind,
                                    GetParam().createExecutor(),
                                    CreateRecordingRenderFrameConsumer(probe));

        EXPECT_EQ(runtime.GetLastRuntimeResult().lifecycle,
                  RenderLifecycleState::Stopped);
        EXPECT_EQ(PublishFrame(runtime, MakePacket(1)).code,
                  RenderFramePublishCode::NotRunning);

        const RenderRuntimeResult start = runtime.Start();
        ASSERT_EQ(start.code, RenderRuntimeCode::Running);
        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Started,
                                             1,
                                             RVX_TEST_TIMEOUT));
        RenderDiagnosticsSnapshot running = runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(running.executor, GetParam().kind);
        EXPECT_EQ(running.lifecycle, RenderLifecycleState::Running);
        ASSERT_GE(running.transitionCount, 2U);
        EXPECT_EQ(running.transitions[0].from, RenderLifecycleState::Stopped);
        EXPECT_EQ(running.transitions[0].to, RenderLifecycleState::Starting);
        EXPECT_EQ(running.transitions[1].from, RenderLifecycleState::Starting);
        EXPECT_EQ(running.transitions[1].to, RenderLifecycleState::Running);

        EXPECT_EQ(runtime.TryPublishFrameSet(nullptr, nullptr).code,
                  RenderFramePublishCode::InvalidPacket);

        const uint32 framePollCount =
            probe->GetEventCount(RenderRuntimeTestEvent::Poll);
        const RenderFramePublishResult publish =
            PublishFrame(runtime, MakePacket(2));
        EXPECT_EQ(publish.code, RenderFramePublishCode::Accepted);
        EXPECT_EQ(publish.resultClass, RenderResultClass::Success);
        EXPECT_EQ(publish.sequence, 2U);
        EXPECT_EQ(PublishFrame(runtime, MakePacket(1)).code,
                  RenderFramePublishCode::OutOfOrder);
        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Frame,
                                             1,
                                             RVX_TEST_TIMEOUT));

        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Poll,
                                             framePollCount + 1U,
                                             RVX_TEST_TIMEOUT));
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 2U));

        const uint64 presented = runtime.GetDiagnosticsSnapshot().lastPresentedFrameSequence;
        std::this_thread::sleep_for(25ms);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().lastPresentedFrameSequence,
                  presented);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 1U);

        const RenderShutdownResult shutdown = runtime.Stop();
        EXPECT_EQ(shutdown.code, RenderShutdownCode::Completed);
        EXPECT_EQ(shutdown.lifecycle, RenderLifecycleState::Stopped);
        EXPECT_EQ(shutdown.terminalCause, RenderTerminalCause::NormalStop);
        EXPECT_EQ(shutdown.teardownMode, RenderTeardownMode::NormalDrain);
        EXPECT_EQ(shutdown.lastSubmittedFrameSequence, 2U);
        EXPECT_EQ(probe->GetStartupThread(), probe->GetShutdownThread());
        EXPECT_EQ(probe->GetStartupThread(), probe->GetDestructionThread());
        if (GetParam().dedicated)
        {
            EXPECT_NE(probe->GetStartupThread(), std::this_thread::get_id());
            EXPECT_GT(runtime.GetDiagnosticsSnapshot().idleWaitCount, 0U);
        }
        else
        {
            EXPECT_EQ(probe->GetStartupThread(), std::this_thread::get_id());
        }
    }

    struct RetryingSurfaceProbe
    {
        std::atomic<bool> allowSecondGeneration{false};
        std::atomic<uint32> attempts{0};
        std::atomic<uint32> fourthGenerationAttempts{0};
        std::atomic<uint32> consumedFrames{0};
        std::atomic<uint32> releases{0};
        std::atomic<uint32> polls{0};
        std::atomic<uint32> retirements{0};
        std::atomic<uint64> sceneRevision{0};
    };

    class RetryingSurfaceConsumer final : public IRenderFrameConsumer
    {
    public:
        explicit RetryingSurfaceConsumer(std::shared_ptr<RetryingSurfaceProbe> probe)
            : m_probe(std::move(probe))
        {
        }

        RenderRuntimeResult Initialize(const RenderRuntimeConfig& config,
                                       const NativeSurfaceDesc& surface,
                                       RenderResourceStatusTable&) override
        {
            m_backend = config.backendType;
            m_generation = surface.generation;
            return Running();
        }

        RenderRuntimeResult ApplySurface(const NativeSurfaceDesc& surface) override
        {
            if (surface.generation == 2)
            {
                auto attempt = Running();
                attempt.surfaceGeneration = surface.generation;
                m_probe->attempts.fetch_add(1);
                if (!m_probe->allowSecondGeneration.load())
                {
                    attempt.code = RenderRuntimeCode::SurfaceNotReady;
                    return attempt;
                }
            }
            if (surface.generation == 4)
            {
                auto attempt = Running();
                attempt.surfaceGeneration = surface.generation;
                m_probe->fourthGenerationAttempts.fetch_add(1);
                attempt.code = RenderRuntimeCode::SurfaceNotReady;
                return attempt;
            }
            m_generation = surface.generation;
            return Running();
        }

        void ProcessRelease(RenderResourceHandle) override { m_probe->releases.fetch_add(1); }
        void ProcessUpload(ResourceUploadRequestRef) override {}
        void PollCompletion() override { m_probe->polls.fetch_add(1); }
        void RetireCompleted() override { m_probe->retirements.fetch_add(1); }

        RenderRuntimeResult ConsumeFrameV5(const RenderFramePacketV5& packet,
                                           const RenderSceneDatabase& database) override
        {
            EXPECT_EQ(packet.GetHeader().surfaceGeneration, m_generation);
            m_probe->consumedFrames.fetch_add(1);
            m_probe->sceneRevision.store(database.GetRevision());
            auto result = Running();
            result.frameSequence = packet.GetHeader().sequence;
            return result;
        }

        RenderShutdownResult Shutdown(RenderTeardownMode) noexcept override
        {
            RenderShutdownResult result;
            result.code = RenderShutdownCode::Completed;
            result.backend = m_backend;
            result.surfaceGeneration = m_generation;
            return result;
        }

    private:
        [[nodiscard]] RenderRuntimeResult Running() const
        {
            RenderRuntimeResult result;
            result.code = RenderRuntimeCode::Running;
            result.backend = m_backend;
            result.surfaceGeneration = m_generation;
            return result;
        }

        std::shared_ptr<RetryingSurfaceProbe> m_probe;
        RHIBackendType m_backend = RHIBackendType::None;
        uint64 m_generation = 0;
    };

    template<typename Predicate>
    bool WaitForRetryCondition(const RenderThreadRuntime& runtime,
                               Predicate predicate)
    {
        const auto deadline = std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (predicate())
            {
                return true;
            }
            if (runtime.GetLastRuntimeResult().lifecycle == RenderLifecycleState::Failed)
            {
                return false;
            }
            std::this_thread::sleep_for(1ms);
        }
        return false;
    }

    TEST(RenderThreadRuntimeValidation, RepairSurfaceDefersCarriedAndNewestViewsUntilApplied)
    {
        class BeforeAcquireSteps final : public IRenderFrameAcquireHook
        {
        public:
            void BeforeFrameAcquire() noexcept override
            {
                if (!armed.load())
                {
                    return;
                }
                if (iteration++ == 0)
                {
                    first.BeforeFrameAcquire();
                }
                else
                {
                    second.BeforeFrameAcquire();
                }
            }
            std::atomic<bool> armed{false};
            uint32 iteration = 0;
            BlockingFrameAcquireHook first;
            BlockingFrameAcquireHook second;
        };

        auto steps = std::make_shared<BeforeAcquireSteps>();
        auto observed = std::make_shared<RetryingSurfaceProbe>();
        auto consumer = std::make_unique<RetryingSurfaceConsumer>(observed);
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(config, MakeSurface(), RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(), std::move(consumer),
            nullptr, nullptr, nullptr, nullptr, nullptr, steps);
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        steps->first.Arm();
        steps->second.Arm();
        steps->armed.store(true);
        runtime.Wake();
        if (!steps->first.WaitUntilEntered(RVX_TEST_TIMEOUT))
        {
            steps->first.Release();
            steps->second.Release();
            FAIL() << "Render owner did not reach first acquisition";
        }

        // The reliable FIFO was already drained. The acquired old view has to
        // carry over to the next pump, where its scene update is applied.
        const auto oldView = PublishFrame(runtime, MakePacket(1));
        steps->first.Release();
        if (!steps->second.WaitUntilEntered(RVX_TEST_TIMEOUT))
        {
            steps->second.Release();
            FAIL() << "Render owner did not carry the old view";
        }

        const auto next = MakeSurface(2, 96, 80);
        const auto resize = runtime.RequestResize(next);
        const auto staleView = PublishFrame(runtime, MakeSkyDelta(2, 2, next));
        const auto latestView = PublishFrame(runtime, MakeSkyDelta(3, 3, next));
        steps->second.Release();
        ASSERT_EQ(oldView.code, RenderFramePublishCode::Accepted);
        ASSERT_EQ(resize.code, RenderResizeCode::Accepted);
        ASSERT_TRUE(staleView.sceneUpdateAccepted);
        ASSERT_TRUE(latestView.sceneUpdateAccepted);
        ASSERT_TRUE(WaitForRetryCondition(runtime, [&] { return observed->attempts.load() >= 2; }));
        EXPECT_EQ(observed->consumedFrames.load(), 0u);
        const auto pending = runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(pending.surfaceGeneration, 1u);
        EXPECT_EQ(pending.lastSubmittedFrameSequence, 0u);
        EXPECT_EQ(pending.lastPresentedFrameSequence, 0u);

        observed->allowSecondGeneration.store(true);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 3));
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().surfaceGeneration, 2u);
        EXPECT_EQ(observed->consumedFrames.load(), 1u);
        EXPECT_EQ(observed->sceneRevision.load(), 3u);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation, RepairSurfaceRetryWaitsAndCoalescesWithoutStoppingOtherWork)
    {
        auto observed = std::make_shared<RetryingSurfaceProbe>();
        auto consumer = std::make_unique<RetryingSurfaceConsumer>(observed);
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(config, MakeSurface(), RenderExecutorKind::Dedicated,
                                    CreateDedicatedRenderExecutor(), std::move(consumer));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        const auto initial = runtime.GetDiagnosticsSnapshot();
        ASSERT_EQ(runtime.RequestResize(MakeSurface(2, 80, 80)).code,
                  RenderResizeCode::Accepted);
        ASSERT_TRUE(WaitForRetryCondition(runtime, [&] { return observed->attempts.load() >= 1; }));
        const auto resource =
            runtime.ReserveResource(AssetId{17}, RenderResourceKind::Material);
        ASSERT_EQ(resource.code, RenderResourceReserveCode::Reserved);
        ASSERT_EQ(runtime.RequestRelease(resource.handle).code, RenderReleaseCode::Accepted);
        ASSERT_TRUE(WaitForRetryCondition(runtime, [&] {
            const auto progress = runtime.GetDiagnosticsSnapshot();
            return observed->attempts.load() >= 3 && observed->releases.load() == 1u &&
                   observed->polls.load() >= 3 && observed->retirements.load() >= 3 &&
                   progress.idleWaitCount >= initial.idleWaitCount + 2;
        }));
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().surfaceGeneration, 1u);

        const auto replacement = runtime.RequestResize(MakeSurface(3, 96, 80));
        ASSERT_EQ(replacement.code, RenderResizeCode::CoalescedOlder);
        EXPECT_EQ(replacement.replacedGeneration, 2u);
        ASSERT_TRUE(WaitForSurfaceGeneration(runtime, 3));
        const auto attemptsBefore = observed->attempts.load();
        ASSERT_EQ(runtime.RequestResize(MakeSurface(4, 96, 96)).code,
                  RenderResizeCode::Accepted);
        ASSERT_TRUE(WaitForRetryCondition(runtime, [&] {
            return observed->fourthGenerationAttempts.load() >= 2;
        }));
        EXPECT_EQ(observed->attempts.load(), attemptsBefore);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().surfaceGeneration, 3u);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().surfaceGeneration, 3u);
    }

    TEST(RenderThreadRuntimeValidation, RepairSurfaceIncompatibleViewsCannotReplacePendingGeneration)
    {
        auto observed = std::make_shared<RetryingSurfaceProbe>();
        auto consumer = std::make_unique<RetryingSurfaceConsumer>(observed);
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.transports.sceneUpdateCapacity = 8;
        RenderThreadRuntime runtime(config, MakeSurface(), RenderExecutorKind::Dedicated,
                                    CreateDedicatedRenderExecutor(), std::move(consumer));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(1)).code, RenderFramePublishCode::Accepted);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 1));

        const auto pending = MakeSurface(2, 96, 80);
        ASSERT_EQ(runtime.RequestResize(pending).code, RenderResizeCode::Accepted);
        ASSERT_TRUE(WaitForRetryCondition(runtime, [&] { return observed->attempts.load() >= 1; }));
        ASSERT_EQ(PublishFrame(runtime, MakeSkyDelta(2, 2, pending)).code,
                  RenderFramePublishCode::Accepted);

        uint64 sequence = 2;
        for (const auto& surface : {MakeSurface(1), MakeSurface(3, 96, 80),
                                    MakeSurface(2, 96, 96)})
        {
            ++sequence;
            const auto result = PublishFrame(runtime, MakeSkyDelta(sequence, sequence, surface));
            ASSERT_TRUE(result.sceneUpdateAccepted);
            EXPECT_EQ(result.code, RenderFramePublishCode::Accepted);
            EXPECT_EQ(result.replacedSequence, 0u);
            EXPECT_TRUE(result.viewDiscardedForSurface);
        }
        ASSERT_TRUE(WaitForRetryCondition(runtime, [&] { return observed->attempts.load() >= 3; }));
        const auto waiting = runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(waiting.surfaceGeneration, 1u);
        EXPECT_EQ(waiting.lastAcquiredFrameSequence, 1u);
        EXPECT_EQ(waiting.lastSubmittedFrameSequence, 1u);
        EXPECT_EQ(waiting.lastPresentedFrameSequence, 1u);
        EXPECT_EQ(waiting.lastUnpresentedFrameSequence, 5u);
        EXPECT_EQ(waiting.frameTransport.surfaceIncompatibleDrops, 3u);
        EXPECT_EQ(waiting.frameTransport.currentUsage, 1u);

        observed->allowSecondGeneration.store(true);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 2));
        const auto recovered = runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(recovered.surfaceGeneration, 2u);
        EXPECT_EQ(recovered.lastAcquiredFrameSequence, 5u);
        EXPECT_EQ(recovered.lastSubmittedFrameSequence, 2u);
        EXPECT_EQ(recovered.lastUnpresentedFrameSequence, 5u);
        EXPECT_EQ(observed->consumedFrames.load(), 2u);
        EXPECT_EQ(observed->sceneRevision.load(), 5u);

        // Skipped views still advance producer sequence admission. A fresh
        // exact view can render the scene after all reliable deltas applied.
        EXPECT_EQ(PublishFrame(runtime, MakeViewOnlyPacket(4, 5, pending)).code,
                  RenderFramePublishCode::OutOfOrder);
        ASSERT_EQ(PublishFrame(runtime, MakeViewOnlyPacket(6, 5, pending)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 6));
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation, ResizeValidationAndCoalescingAreExplicit)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->BlockFrames();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(config,
                                    MakeSurface(),
                                    RenderExecutorKind::Dedicated,
                                    CreateDedicatedRenderExecutor(),
                                    CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(1)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Frame,
                                             1,
                                             RVX_TEST_TIMEOUT));

        EXPECT_EQ(PublishFrame(runtime, MakePacket(2)).code,
                  RenderFramePublishCode::Accepted);
        EXPECT_EQ(PublishFrame(runtime, MakePacket(3)).code,
                  RenderFramePublishCode::Accepted);
        EXPECT_EQ(PublishFrame(runtime, MakePacket(4)).code,
                  RenderFramePublishCode::Accepted);
        const RenderFramePublishResult replacement =
            PublishFrame(runtime, MakePacket(5));
        EXPECT_EQ(replacement.code, RenderFramePublishCode::ReplacedOlder);
        EXPECT_EQ(replacement.resultClass, RenderResultClass::ExpectedPressure);
        EXPECT_EQ(replacement.replacedSequence, 2U);
        EXPECT_EQ(PublishFrame(runtime, MakePacket(4)).code,
                  RenderFramePublishCode::OutOfOrder);

        const RenderResizeResult accepted = runtime.RequestResize(MakeSurface(2, 80, 80));
        EXPECT_EQ(accepted.code, RenderResizeCode::Accepted);
        const RenderResizeResult coalesced = runtime.RequestResize(MakeSurface(3, 96, 96));
        EXPECT_EQ(coalesced.code, RenderResizeCode::CoalescedOlder);
        EXPECT_EQ(coalesced.replacedGeneration, 2U);
        EXPECT_EQ(runtime.RequestResize(MakeSurface(2, 80, 80)).code,
                  RenderResizeCode::StaleGeneration);
        NativeSurfaceDesc invalid = MakeSurface(4);
        invalid.nativeWindow = 0;
        EXPECT_EQ(runtime.RequestResize(invalid).code,
                  RenderResizeCode::InvalidSurface);

        probe->ReleaseFrames();
        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Surface,
                                             1,
                                             RVX_TEST_TIMEOUT));
        ASSERT_TRUE(WaitForSurfaceGeneration(runtime, 3U));
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 1U);
        EXPECT_EQ(
            runtime.GetDiagnosticsSnapshot()
                .frameTransport.surfaceIncompatibleDrops,
            1U);

        ASSERT_EQ(PublishFrame(runtime, MakePacket(6, {}, MakeSurface(3, 96, 96))).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 6U));
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 2U);
        EXPECT_GE(probe->GetEventCount(RenderRuntimeTestEvent::Poll), 2U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         ResizeAcceptedBetweenControlDrainAndFrameAcquirePrecedesItsView)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        auto hook = std::make_shared<BlockingFrameAcquireHook>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config, MakeSurface(), RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(), CreateRecordingRenderFrameConsumer(probe),
            nullptr, nullptr, nullptr, nullptr, nullptr, hook);
        ASSERT_EQ(RenderRuntimeCode::Running, runtime.Start().code);
        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakePacket(1)).code);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 1));
        probe->ClearEvents();
        hook->Arm();
        runtime.Wake();
        if (!hook->WaitUntilEntered(RVX_TEST_TIMEOUT))
        {
            hook->Release();
            FAIL() << "Render owner did not reach the frame acquire seam";
        }

        // No scene update can incidentally postpone this view until the next pump.
        const auto next = MakeSurface(2, 96, 80);
        const auto resize = runtime.RequestResize(next);
        const auto publish = PublishFrame(runtime, MakeViewOnlyPacket(2, 1, next));
        hook->Release();
        ASSERT_EQ(RenderResizeCode::Accepted, resize.code);
        ASSERT_EQ(RenderFramePublishCode::Accepted, publish.code);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 2));
        ASSERT_TRUE(WaitForSurfaceGeneration(runtime, 2));
        const auto events = probe->GetEvents();
        const auto applied = std::find(events.begin(), events.end(),
                                       RenderRuntimeTestEvent::Surface);
        const auto consumed = std::find(events.begin(), events.end(),
                                        RenderRuntimeTestEvent::Frame);
        EXPECT_NE(events.end(), consumed);
        EXPECT_LT(applied, consumed);
        EXPECT_EQ(0U, runtime.GetDiagnosticsSnapshot()
                          .frameTransport.surfaceIncompatibleDrops);
        EXPECT_EQ(RenderShutdownCode::Completed, runtime.Stop().code);
    }

    class AcquireSteps final : public IRenderFrameAcquireHook
    {
    public:
        void BeforeFrameAcquire() noexcept override
        {
            if (!armed.load())
                return;
            if (iteration++ == 0)
                first.BeforeFrameAcquire();
            else
                second.BeforeFrameAcquire();
        }
        std::atomic<bool> armed{false};
        uint32 iteration = 0;
        BlockingFrameAcquireHook first;
        BlockingFrameAcquireHook second;
    };

    TEST(RenderThreadRuntimeValidation, RepairSurfaceLateViewAfterApplyKeepsCompatibleMailbox)
    {
        auto steps = std::make_shared<AcquireSteps>();
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config, MakeSurface(), RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(), CreateRecordingRenderFrameConsumer(probe),
            nullptr, nullptr, nullptr, nullptr, nullptr, steps);
        ASSERT_EQ(RenderRuntimeCode::Running, runtime.Start().code);
        ASSERT_EQ(RenderFramePublishCode::Accepted, PublishFrame(runtime, MakePacket(1)).code);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 1));
        steps->first.Arm();
        steps->second.Arm();
        steps->armed.store(true);
        runtime.Wake();
        if (!steps->first.WaitUntilEntered(RVX_TEST_TIMEOUT))
        {
            steps->first.Release();
            steps->second.Release();
            FAIL() << "Missed acquisition before resize";
        }
        const auto next = MakeSurface(2, 96, 80);
        const auto resize = runtime.RequestResize(next);
        const auto good = PublishFrame(runtime, MakeViewOnlyPacket(2, 1, next));
        steps->first.Release();
        if (!steps->second.WaitUntilEntered(RVX_TEST_TIMEOUT))
        {
            steps->second.Release();
            FAIL() << "Missed acquisition after applying resize";
        }
        // Generation 2 is now applied, but its valid view has not yet been
        // acquired. A later sequence with the old extent must not displace it.
        const auto late = PublishFrame(runtime, MakeViewOnlyPacket(3, 1, MakeSurface(1)));
        steps->second.Release();
        EXPECT_EQ(RenderResizeCode::Accepted, resize.code);
        EXPECT_EQ(RenderFramePublishCode::Accepted, good.code);
        EXPECT_EQ(late.replacedSequence, 0U);
        EXPECT_TRUE(late.viewDiscardedForSurface);
        EXPECT_FALSE(late.sceneUpdateAccepted);
        EXPECT_FALSE(good.viewDiscardedForSurface);
        EXPECT_TRUE(WaitForPresentedFrame(runtime, 2));
        const auto diag = runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(diag.lastPresentedFrameSequence, 2U);
        EXPECT_EQ(diag.lastUnpresentedFrameSequence, 3U);
        EXPECT_EQ(diag.frameTransport.surfaceIncompatibleDrops, 1u);
        EXPECT_EQ(RenderShutdownCode::Completed, runtime.Stop().code);
    }

    TEST(RenderThreadRuntimeValidation,
         DroppedNewerViewStaysTerminalWhenTheCarriedFrameAlsoMissesPresent)
    {
        auto steps = std::make_shared<AcquireSteps>();
        auto consumer = std::make_unique<TimingDiagnosticsFrameConsumer>();
        consumer->SetFrameResult(RenderRuntimeCode::Running, true);
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config, MakeSurface(), RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(), std::move(consumer),
            nullptr, nullptr, nullptr, nullptr, nullptr, steps);
        ASSERT_EQ(RenderRuntimeCode::Running, runtime.Start().code);
        steps->first.Arm();
        steps->second.Arm();
        steps->armed.store(true);
        runtime.Wake();
        if (!steps->first.WaitUntilEntered(RVX_TEST_TIMEOUT))
        {
            steps->first.Release();
            steps->second.Release();
            FAIL() << "Missed first acquisition";
        }
        // Arrive after the reliable FIFO drain. This packet has to carry.
        const auto first = PublishFrame(runtime, MakePacket(1));
        steps->first.Release();
        if (!steps->second.WaitUntilEntered(RVX_TEST_TIMEOUT))
        {
            steps->second.Release();
            FAIL() << "Missed second acquisition";
        }
        const auto second = PublishFrame(
            runtime, MakeViewOnlyPacket(2, 1, MakeSurface(1, 80, 64)));
        steps->second.Release();
        ASSERT_EQ(RenderFramePublishCode::Accepted, first.code);
        ASSERT_EQ(RenderFramePublishCode::Accepted, second.code);
        const auto until = std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (runtime.GetDiagnosticsSnapshot().lastSubmittedFrameSequence < 1 &&
               std::chrono::steady_clock::now() < until)
            std::this_thread::sleep_for(1ms);

        const auto result = runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(RenderShutdownCode::Completed, runtime.Stop().code);
        ASSERT_EQ(1U, result.lastSubmittedFrameSequence);
        EXPECT_EQ(0U, result.lastPresentedFrameSequence);
        EXPECT_EQ(1U, result.frameTransport.surfaceIncompatibleDrops);
        EXPECT_EQ(2U, result.lastUnpresentedFrameSequence);
        EXPECT_EQ(2U, result.lastAcquiredFrameSequence);
    }

    TEST(RenderThreadRuntimeValidation,
         IncompatibleViewsAreSkippedWithoutLosingReliableSceneUpdates)
    {
        auto consumer = std::make_unique<PresentingSceneConsumer>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config, MakeSurface(), RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(), std::move(consumer));
        ASSERT_EQ(RenderRuntimeCode::Running, runtime.Start().code);
        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakePacket(1)).code);
        EXPECT_EQ(RenderResizeCode::InvalidSurface,
                  runtime.RequestResize(MakeSurface(2, 0, 0)).code);
        const auto restored = MakeSurface(3, 96, 80);
        ASSERT_EQ(RenderResizeCode::Accepted, runtime.RequestResize(restored).code);

        // All three views arrive after the sequence cutoff. Their independent
        // scene updates must still be applied in order, including the old view.
        const NativeSurfaceDesc incompatible[] = {
            MakeSurface(1), MakeSurface(3, 96, 64), MakeSurface(4, 96, 80)};
        uint64 revision = 1;
        for (const auto& surface : incompatible)
        {
            ++revision;
            const auto result = PublishFrame(
                runtime, MakeSkyDelta(revision, revision, surface));
            ASSERT_TRUE(result.sceneUpdateAccepted);
            const auto skipped = runtime.GetDiagnosticsSnapshot();
            EXPECT_EQ(1U, skipped.lastPresentedFrameSequence);
            EXPECT_EQ(1U, skipped.lastSubmittedFrameSequence);
            EXPECT_EQ(revision, skipped.lastUnpresentedFrameSequence);
            EXPECT_EQ(revision - 1, skipped.frameTransport.surfaceIncompatibleDrops);
        }
        ASSERT_EQ(RenderFramePublishCode::Accepted,
                  PublishFrame(runtime, MakeViewOnlyPacket(5, 4, restored)).code);
        const auto receipt =
            runtime.GetDiagnosticsSnapshot().mutationEvidence.presentedScene;
        EXPECT_EQ(RenderShutdownCode::Completed, runtime.Stop().code);
        ASSERT_TRUE(receipt.IsValid());
        EXPECT_EQ(1U, receipt.baseSceneRevision);
        EXPECT_EQ(4U, receipt.appliedSceneRevision);
        EXPECT_EQ(3U, receipt.mutations.sky.upsertCount);
    }

    TEST(RenderThreadRuntimeValidation,
         ResizeBeforeApplicationFrameDoesNotAdvanceFrameSequences)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(config,
                                    MakeSurface(),
                                    RenderExecutorKind::Dedicated,
                                    CreateDedicatedRenderExecutor(),
                                    CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(runtime.RequestResize(MakeSurface(2, 80, 80)).code,
                  RenderResizeCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Surface,
                                             1U,
                                             RVX_TEST_TIMEOUT));
        ASSERT_TRUE(WaitForSurfaceGeneration(runtime, 2U));

        const RenderDiagnosticsSnapshot resized =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(resized.lastSubmittedFrameSequence, 0U);
        EXPECT_EQ(resized.lastPresentedFrameSequence, 0U);

        ASSERT_EQ(PublishFrame(runtime, MakePacket(73, {}, MakeSurface(2, 80, 80))).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 73U));
        const RenderDiagnosticsSnapshot rendered =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(rendered.lastSubmittedFrameSequence, 73U);
        EXPECT_EQ(rendered.lastPresentedFrameSequence, 73U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         SurfaceClearTraceDoesNotConsumeApplicationFrameMilestones)
    {
        const std::filesystem::path sourcePath{RVX_SOURCE_DIR};
        const std::string source =
            ReadSourceFile(sourcePath / "Source" / "Runtime" / "Render" / "Private" /
                           "RenderSubsystem.cpp");
        ASSERT_FALSE(source.empty());

        const size_t clearBegin = source.find(
            "RenderRuntimeResult PresentDeterministicClear(");
        const size_t clearEnd = source.find("void RecordFirstSubmitted(",
                                            clearBegin);
        ASSERT_NE(clearBegin, std::string::npos);
        ASSERT_NE(clearEnd, std::string::npos);
        const std::string clear =
            source.substr(clearBegin, clearEnd - clearBegin);
        EXPECT_NE(clear.find("RecordFirstSurfaceClear(surfaceGeneration"),
                  std::string::npos);
        EXPECT_EQ(clear.find("RecordFirstSubmitted("), std::string::npos);
        EXPECT_EQ(clear.find("RecordFirstPresent("), std::string::npos);
        EXPECT_NE(source.find("FirstSurfaceClearPresentAccepted"),
                  std::string::npos);

        const size_t acceptedBegin = source.find(
            "RenderRuntimeResult PresentAcceptedFrame(");
        ASSERT_NE(acceptedBegin, std::string::npos);
        const std::string accepted =
            source.substr(acceptedBegin, clearBegin - acceptedBegin);
        EXPECT_NE(accepted.find("RecordFirstSubmitted(frameSequence"),
                  std::string::npos);
        EXPECT_NE(accepted.find("RecordFirstPresent(frameSequence"),
                  std::string::npos);
    }

    TEST(RenderThreadRuntimeValidation,
         SubmittedTimingBindsBeforeCaptureCanDrainTheFrameSlot)
    {
        const std::filesystem::path sourcePath{RVX_SOURCE_DIR};
        const std::string source =
            ReadSourceFile(sourcePath / "Source" / "Runtime" / "Render" / "Private" /
                           "RenderSubsystem.cpp");
        ASSERT_FALSE(source.empty());

        const size_t acceptedBegin = source.find(
            "RenderRuntimeResult PresentAcceptedFrame(");
        const size_t clearBegin = source.find(
            "RenderRuntimeResult PresentDeterministicClear(", acceptedBegin);
        ASSERT_NE(acceptedBegin, std::string::npos);
        ASSERT_NE(clearBegin, std::string::npos);
        const std::string accepted =
            source.substr(acceptedBegin, clearBegin - acceptedBegin);
        const size_t completionToken = accepted.find(
            "const bool completionTokenRepresented");
        const size_t semanticQualification = accepted.find(
            "IsPendingSubmissionSemanticallyQualified()");
        const size_t semanticFailureCode = accepted.find(
            "result.code = RenderRuntimeCode::RenderGraphValidationFailed",
            semanticQualification);
        const size_t semanticFailureMessage = accepted.find(
            "Submitted frame failed exact semantic qualification",
            semanticQualification);
        const size_t present = accepted.find("m_context->PresentForFrame(frameSequence)");
        const size_t health = accepted.find("RenderRuntimeResult health", present);
        const size_t acceptance = accepted.find("IsRHIPresentAccepted(", present);
        const size_t rejected = accepted.find("if (!presentAccepted", acceptance);
        const size_t discard = accepted.find("DiscardUnpresentedFrame()", rejected);
        const size_t healthFailure = accepted.find(
            "if (health.code != RenderRuntimeCode::Running)", health);
        const size_t healthFailureReturn = accepted.find("return health;", healthFailure);
        const size_t bind = accepted.find("BindSubmittedFrameTiming(");
        const size_t capture = accepted.find("CompleteCapture(capture)");
        const size_t watermark = accepted.find(
            "m_sceneRenderer->MarkAcceptedFramePresented(");
        const size_t firstPresent = accepted.find("RecordFirstPresent(frameSequence");
        ASSERT_NE(completionToken, std::string::npos);
        ASSERT_NE(semanticQualification, std::string::npos);
        ASSERT_NE(semanticFailureCode, std::string::npos);
        ASSERT_NE(semanticFailureMessage, std::string::npos);
        ASSERT_NE(present, std::string::npos);
        ASSERT_NE(health, std::string::npos);
        ASSERT_NE(acceptance, std::string::npos);
        ASSERT_NE(rejected, std::string::npos);
        ASSERT_NE(discard, std::string::npos);
        ASSERT_NE(healthFailure, std::string::npos);
        ASSERT_NE(healthFailureReturn, std::string::npos);
        ASSERT_NE(bind, std::string::npos);
        ASSERT_NE(capture, std::string::npos);
        ASSERT_NE(watermark, std::string::npos);
        ASSERT_NE(firstPresent, std::string::npos);
        EXPECT_LT(completionToken, semanticQualification);
        EXPECT_LT(semanticQualification, semanticFailureCode);
        EXPECT_LT(semanticFailureCode, semanticFailureMessage);
        EXPECT_LT(semanticFailureMessage, present);
        EXPECT_LT(completionToken, present);
        EXPECT_LT(present, health);
        EXPECT_LT(present, acceptance);
        EXPECT_LT(acceptance, rejected);
        EXPECT_LT(rejected, discard);
        EXPECT_LT(discard, capture);
        EXPECT_LT(healthFailure, watermark);
        EXPECT_LT(healthFailureReturn, watermark);
        EXPECT_LT(health, bind);
        EXPECT_LT(bind, capture);
        EXPECT_LT(capture, watermark);
        EXPECT_LT(watermark, firstPresent);
    }

    TEST(RenderThreadRuntimeValidation,
         CompletionOnlyDiagnosticsProjectOnlyTheMatchingPresentedReceipt)
    {
        const std::filesystem::path sourcePath{RVX_SOURCE_DIR};
        const std::string source =
            ReadSourceFile(sourcePath / "Source" / "Runtime" / "Render" /
                           "Private" / "RenderSubsystem.cpp");
        ASSERT_FALSE(source.empty());

        const size_t completionBegin = source.find(
            "void PopulateCompletionDiagnostics(");
        const size_t completionEnd = source.find(
            "RenderRuntimeResult QueryRuntimeStatus() const override",
            completionBegin);
        ASSERT_NE(completionBegin, std::string::npos);
        ASSERT_NE(completionEnd, std::string::npos);
        const std::string completion = source.substr(
            completionBegin, completionEnd - completionBegin);

        // Positive: a frozen, structurally valid receipt for the exact
        // public frame/view is copied after its post-fence probe completes.
        const size_t sourceReceipt = completion.find(
            "const RenderExecutionReceipt& completedReceipt =");
        const size_t publishedReceipt = completion.find(
            "const RenderExecutionReceipt& publishedReceipt =");
        const size_t validSource = completion.find(
            "completedReceipt.IsStructurallyValid()");
        const size_t sameFrame = completion.find(
            "completedReceipt.frameIdentity ==\n"
            "                        publishedReceipt.frameIdentity");
        const size_t sameView = completion.find(
            "completedReceipt.viewIdentity ==\n"
            "                        publishedReceipt.viewIdentity");
        const size_t samePublicSequence = completion.find(
            "completedReceipt.frameIdentity.frameSequence ==\n"
            "                        outDiagnostics.frameFeatures.frameSequence");
        const size_t projection = completion.find(
            "outDiagnostics.frameFeatures.executionReceipt =\n"
            "                        completedReceipt;");
        ASSERT_NE(sourceReceipt, std::string::npos);
        ASSERT_NE(publishedReceipt, std::string::npos);
        ASSERT_NE(validSource, std::string::npos);
        ASSERT_NE(sameFrame, std::string::npos);
        ASSERT_NE(sameView, std::string::npos);
        ASSERT_NE(samePublicSequence, std::string::npos);
        ASSERT_NE(projection, std::string::npos);
        EXPECT_LT(sourceReceipt, validSource);
        EXPECT_LT(publishedReceipt, validSource);
        EXPECT_LT(validSource, projection);
        EXPECT_LT(sameFrame, projection);
        EXPECT_LT(sameView, projection);
        EXPECT_LT(samePublicSequence, projection);

        // Negative: a malformed source, a different frame, or a different
        // view cannot overwrite a newer public receipt.  Completion polling
        // must also remain narrow and never run PopulateDiagnostics().
        EXPECT_NE(completion.find(
                      "publishedReceipt.IsStructurallyValid()"),
                  std::string::npos);
        EXPECT_NE(completion.find("publishedReceipt.presented"),
                  std::string::npos);
        EXPECT_EQ(completion.find("PopulateDiagnostics(outDiagnostics)"),
                  std::string::npos);
    }

    struct UploadProbe
    {
        std::atomic<RenderBudgetResult> reply{RenderBudgetResult::Busy};
        std::atomic<uint32> attempts{0};
        bool failFirstRetirement = false;
        std::atomic<uint32> consumed{0};
        // Only read on the owner thread or after the dedicated owner joins.
        std::vector<uint64> prepared;
        std::vector<uint64> processed;
        std::vector<RenderBudgetResult> outcomes;
        std::vector<long> owners;
        uint32 releases = 0;
        uint32 polls = 0;
        uint32 retirements = 0;
    };

    class UploadProbeConsumer final : public IRenderFrameConsumer
    {
    public:
        explicit UploadProbeConsumer(UploadProbe& probe) : m_probe(probe) {}

        RenderRuntimeResult Initialize(const RenderRuntimeConfig& config,
                                       const NativeSurfaceDesc& surface,
                                       RenderResourceStatusTable&) override
        {
            m_result.code = RenderRuntimeCode::Running;
            m_result.backend = config.backendType;
            return ApplySurface(surface);
        }

        RenderRuntimeResult ApplySurface(const NativeSurfaceDesc& surface) override
        {
            m_result.surfaceGeneration = surface.generation;
            return m_result;
        }

        RenderRuntimeResult ConsumeFrameV5(const RenderFramePacketV5& packet,
                                           const RenderSceneDatabase&) override
        {
            auto result = m_result;
            result.frameSequence = packet.GetHeader().sequence;
            return result;
        }

        RenderUploadAdmission PrepareUpload(const ResourceUploadRequest& head) override
        {
            m_probe.prepared.push_back(head.GetSequence());
            RenderUploadAdmission admission(head, m_probe.reply.load());
            ++m_probe.attempts;
            return admission;
        }

        void ProcessBudgetedUpload(ResourceUploadRequestRef request,
                                   RenderUploadAdmission admission) override
        {
            if (admission.result != RenderBudgetResult::Stale)
            {
                EXPECT_TRUE(admission.Matches(*request));
            }
            m_probe.outcomes.push_back(admission.result);
            ProcessUpload(std::move(request));
        }

        void ProcessUpload(ResourceUploadRequestRef request) override
        {
            m_probe.processed.push_back(request->GetSequence());
            m_probe.owners.push_back(request.use_count());
            ++m_probe.consumed;
        }

        void ProcessRelease(RenderResourceHandle) override { ++m_probe.releases; }
        bool HasRetirementFailure() const noexcept override
        {
            return m_probe.failFirstRetirement && m_probe.consumed.load() != 0;
        }
        RenderRuntimeResult QueryRuntimeStatus() const override
        {
            auto result = m_result;
            if (HasRetirementFailure())
                result.code = RenderRuntimeCode::OwnershipViolation;
            return result;
        }
        void PollCompletion() override { ++m_probe.polls; }
        void RetireCompleted() override { ++m_probe.retirements; }

        RenderShutdownResult Shutdown(RenderTeardownMode) noexcept override
        {
            RenderShutdownResult result;
            result.code = RenderShutdownCode::Completed;
            return result;
        }

    private:
        UploadProbe& m_probe;
        RenderRuntimeResult m_result;
    };

    ResourceUploadRequestRef MakeTransportRequest(RenderThreadRuntime& runtime,
                                                   uint64 sequence,
                                                   uint32 bytes)
    {
        // A single synthetic element has no subresource or dependency metadata
        // charge. This probe exercises the transport only, with no RHI upload.
        MeshUploadPayload payload;
        payload.createInfo.vertexCount = 1;
        payload.bytes.resize(bytes);
        payload.positionRange = UploadByteRange{0, bytes, bytes};
        ResourceUploadRequestCreateInfo info;
        info.sequence = sequence;
        info.assetId = AssetId{7000U + sequence};
        info.kind = RenderResourceKind::Mesh;
        info.handle = runtime.ReserveResource(info.assetId, info.kind).handle;
        info.declaredPayloadBytes = bytes;
        info.payload = std::move(payload);
        auto result = ResourceUploadRequest::Create(std::move(info));
        EXPECT_EQ(result.code, ResourceUploadRequestCreateCode::Created);
        return result.request;
    }

    TEST(RenderThreadRuntimeValidation, UploadIterationChecksRemainingBytesBeforePreparingHead)
    {
        UploadProbe probe;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.workBudget.emplace();
        config.iterationBudgets.uploadBytes = 8;
        config.iterationBudgets.uploadTime = 1s;
        RenderThreadRuntime runtime(config, MakeSurface(), RenderExecutorKind::InlineTest,
                                    CreateInlineRenderExecutor(),
                                    std::make_unique<UploadProbeConsumer>(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        // Hold the head while the inline executor receives all enqueue wakes.
        uint64 sequence = 0;
        for (uint32 size : {6U, 6U, 2U, 12U, 1U})
        {
            ASSERT_EQ(runtime.TryEnqueueUpload(MakeTransportRequest(runtime, ++sequence, size)).code,
                      RenderUploadEnqueueCode::Accepted);
        }
        EXPECT_TRUE(probe.processed.empty());
        EXPECT_EQ(probe.prepared, std::vector<uint64>(5, 1));
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().uploadTransport.currentByteUsage, 27U);
        probe.prepared.clear();
        probe.reply = RenderBudgetResult::Accepted;
        for (uint32 total : {1U, 3U, 4U, 5U})
        {
            ASSERT_EQ(runtime.PumpOnce(), RenderPumpDecision::Progressed);
            EXPECT_EQ(probe.processed.size(), total);
            EXPECT_EQ(probe.prepared, probe.processed);
        }
        EXPECT_EQ(probe.processed, (std::vector<uint64>{1, 2, 3, 4, 5}));
        EXPECT_EQ(probe.owners, std::vector<long>(5, 1));
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().uploadTransport.currentByteUsage, 0U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation, RetirementFailureStopsBeforeTheNextQueuedUpload)
    {
        UploadProbe probe;
        probe.failFirstRetirement = true;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.workBudget.emplace();
        config.iterationBudgets.uploadTime = 1s;
        RenderThreadRuntime runtime(config, MakeSurface(), RenderExecutorKind::InlineTest,
                                    CreateInlineRenderExecutor(),
                                    std::make_unique<UploadProbeConsumer>(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        for (uint64 sequence : {1u, 2u})
            ASSERT_EQ(runtime.TryEnqueueUpload(MakeTransportRequest(runtime, sequence, 6)).code,
                      RenderUploadEnqueueCode::Accepted);
        probe.prepared.clear();
        probe.reply = RenderBudgetResult::Accepted;
        // Let the executor observe Stop and publish its exit. Calling PumpOnce
        // directly would bypass that notification on the terminal iteration.
        ASSERT_EQ(runtime.TryEnqueueUpload(MakeTransportRequest(runtime, 3, 6)).code,
                  RenderUploadEnqueueCode::Accepted);
        EXPECT_EQ(runtime.GetLastRuntimeResult().code, RenderRuntimeCode::OwnershipViolation);
        EXPECT_EQ(probe.prepared, std::vector<uint64>{1});
        EXPECT_EQ(probe.processed, std::vector<uint64>{1});
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation, UploadBusyRetriesAfterIdleWithoutProducerWake)
    {
        UploadProbe probe;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.workBudget.emplace();
        RenderThreadRuntime runtime(config, MakeSurface(), RenderExecutorKind::Dedicated,
                                    CreateDedicatedRenderExecutor(),
                                    std::make_unique<UploadProbeConsumer>(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        const auto start = runtime.GetDiagnosticsSnapshot();
        ASSERT_EQ(runtime.TryEnqueueUpload(MakeTransportRequest(runtime, 1, 6)).code,
                  RenderUploadEnqueueCode::Accepted);
        const auto deadline = std::chrono::steady_clock::now() + RVX_TEST_TIMEOUT;
        while (probe.attempts.load() < 3U && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        ASSERT_GE(probe.attempts.load(), 3U);
        const auto blocked = runtime.GetDiagnosticsSnapshot();
        EXPECT_GE(blocked.idleWaitCount, start.idleWaitCount + 2U);
        EXPECT_EQ(blocked.uploadTransport.currentRequestUsage, 1U);
        EXPECT_EQ(blocked.uploadTransport.currentByteUsage, 6U);
        EXPECT_EQ(probe.consumed.load(), 0U);
        probe.reply = RenderBudgetResult::Accepted;
        while (probe.consumed.load() == 0U && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        EXPECT_EQ(probe.consumed.load(), 1U);
        ASSERT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        EXPECT_EQ(probe.owners, std::vector<long>(1, 1));
    }

    TEST(RenderThreadRuntimeValidation, BusyUploadAllowsFrameReleaseRetirementAndShutdown)
    {
        UploadProbe probe;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.workBudget.emplace();
        RenderThreadRuntime runtime(config, MakeSurface(), RenderExecutorKind::InlineTest,
                                    CreateInlineRenderExecutor(),
                                    std::make_unique<UploadProbeConsumer>(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        auto first = MakeTransportRequest(runtime, 1, 6);
        auto next = MakeTransportRequest(runtime, 2, 6);
        ASSERT_TRUE(first && next);
        const auto handle = first->GetHandle();
        const auto pending = next->GetHandle();
        std::weak_ptr<const ResourceUploadRequest> payload = next;
        ASSERT_EQ(runtime.TryEnqueueUpload(first).code, RenderUploadEnqueueCode::Accepted);
        ASSERT_EQ(runtime.TryEnqueueUpload(next).code, RenderUploadEnqueueCode::Accepted);
        first.reset();
        next.reset();
        const auto polls = probe.polls;
        ASSERT_EQ(PublishFrame(runtime, MakePacket(1)).code, RenderFramePublishCode::Accepted);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().lastPresentedFrameSequence, 1U);
        EXPECT_GT(probe.polls, polls);
        EXPECT_EQ(probe.retirements, probe.polls);
        EXPECT_TRUE(probe.processed.empty());
        ASSERT_EQ(runtime.RequestRelease(handle).code, RenderReleaseCode::Accepted);
        EXPECT_EQ(probe.releases, 1U);
        EXPECT_EQ(probe.outcomes, std::vector<RenderBudgetResult>{RenderBudgetResult::Stale});
        EXPECT_EQ(probe.owners, std::vector<long>{1});
        EXPECT_EQ(payload.use_count(), 1);
        EXPECT_EQ(runtime.QueryResourceStatus(pending).state, RenderResourcePublicState::UploadQueued);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        EXPECT_TRUE(payload.expired());
        EXPECT_EQ(runtime.QueryResourceStatus(pending).failure, RenderResourceFailureCode::Cancelled);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().uploadTransport.currentRequestUsage, 0U);
    }

    TEST(RenderThreadRuntimeValidation, UploadPreparationIsOptInAndOnlyBusyDefers)
    {
        for (bool enabled : {false, true})
        {
            UploadProbe probe;
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            if (enabled)
                config.workBudget.emplace();
            RenderThreadRuntime runtime(config, MakeSurface(), RenderExecutorKind::InlineTest,
                                        CreateInlineRenderExecutor(),
                                        std::make_unique<UploadProbeConsumer>(probe));
            ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
            uint64 sequence = 0;
            for (auto result : {RenderBudgetResult::TooLarge, RenderBudgetResult::Invalid,
                                RenderBudgetResult::Stale, RenderBudgetResult::Accepted})
            {
                probe.reply = result;
                ASSERT_EQ(runtime.TryEnqueueUpload(MakeTransportRequest(runtime, ++sequence, 2)).code,
                          RenderUploadEnqueueCode::Accepted);
                ASSERT_EQ(probe.processed.size(), sequence);
                if (enabled)
                {
                    ASSERT_EQ(probe.outcomes.size(), sequence);
                    EXPECT_EQ(probe.outcomes.back(), result);
                }
            }
            EXPECT_EQ(probe.prepared.size(), enabled ? 4U : 0U);
            EXPECT_EQ(probe.outcomes.size(), enabled ? 4U : 0U);
            EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        }
    }

    TEST(RenderThreadRuntimeValidation, PumpProcessesReleaseBeforeUpload)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->BlockFrames();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(config,
                                    MakeSurface(),
                                    RenderExecutorKind::Dedicated,
                                    CreateDedicatedRenderExecutor(),
                                    CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(1)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Frame,
                                             1,
                                             RVX_TEST_TIMEOUT));
        probe->ClearEvents();

        const RenderResourceReserveResult uploadReserve =
            runtime.ReserveResource(AssetId{31}, RenderResourceKind::Material);
        ASSERT_EQ(uploadReserve.code, RenderResourceReserveCode::Reserved);
        ResourceUploadRequestCreateInfo requestInfo;
        requestInfo.sequence = 1;
        requestInfo.assetId = AssetId{31};
        requestInfo.handle = uploadReserve.handle;
        requestInfo.kind = RenderResourceKind::Material;
        requestInfo.payload = MaterialUploadPayload{};
        requestInfo.declaredPayloadBytes = 0;
        const ResourceUploadRequestCreateResult request =
            ResourceUploadRequest::Create(std::move(requestInfo));
        ASSERT_EQ(request.code, ResourceUploadRequestCreateCode::Created);
        ASSERT_EQ(runtime.TryEnqueueUpload(request.request).code,
                  RenderUploadEnqueueCode::Accepted);

        const RenderResourceReserveResult releaseReserve =
            runtime.ReserveResource(AssetId{32}, RenderResourceKind::Texture);
        ASSERT_EQ(releaseReserve.code, RenderResourceReserveCode::Reserved);
        ASSERT_EQ(runtime.RequestRelease(releaseReserve.handle).code,
                  RenderReleaseCode::Accepted);

        probe->ReleaseFrames();
        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Release,
                                             1,
                                             RVX_TEST_TIMEOUT));
        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Upload,
                                             1,
                                             RVX_TEST_TIMEOUT));
        const std::vector<RenderRuntimeTestEvent> events = probe->GetEvents();
        const auto release = std::find(events.begin(),
                                       events.end(),
                                       RenderRuntimeTestEvent::Release);
        const auto upload = std::find(events.begin(),
                                      events.end(),
                                      RenderRuntimeTestEvent::Upload);
        ASSERT_NE(release, events.end());
        ASSERT_NE(upload, events.end());
        EXPECT_LT(release, upload);
        ASSERT_TRUE(WaitForReleaseDiagnostics(runtime, 1U, 0U));
        const RenderReleaseTransportDiagnostics releaseDiagnostics =
            runtime.GetDiagnosticsSnapshot().releaseTransport;
        EXPECT_EQ(releaseDiagnostics.acceptedCount, 1U);
        EXPECT_EQ(releaseDiagnostics.completedCount, 0U);
        EXPECT_EQ(releaseDiagnostics.currentUsage, 0U);
        EXPECT_EQ(releaseDiagnostics.oldestPendingGeneration, 0U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation, UploadOnlyPumpNeverConsumesOrPresentsFrame)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::InlineTest,
            CreateInlineRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        const PendingGatewayWork upload = PrepareGatewayWork(runtime, 5101);
        ASSERT_EQ(runtime.TryEnqueueUpload(upload.request).code,
                  RenderUploadEnqueueCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Upload,
                                             1U,
                                             RVX_TEST_TIMEOUT));

        const RenderDiagnosticsSnapshot diagnostics =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 0U);
        EXPECT_EQ(diagnostics.lastAppliedFrameSequence, 0U);
        EXPECT_EQ(diagnostics.lastSubmittedFrameSequence, 0U);
        EXPECT_EQ(diagnostics.lastPresentedFrameSequence, 0U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         DedicatedFastDrainPreservesTransportHighWaterDiagnostics)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(config,
                                    MakeSurface(),
                                    RenderExecutorKind::Dedicated,
                                    CreateDedicatedRenderExecutor(),
                                    CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        const PendingGatewayWork upload = PrepareGatewayWork(runtime, 6101);
        const RenderResourceReserveResult release =
            runtime.ReserveResource(AssetId{6102},
                                    RenderResourceKind::Texture);
        ASSERT_EQ(release.code, RenderResourceReserveCode::Reserved);

        ASSERT_EQ(PublishFrame(runtime, MakePacket(6101)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_EQ(runtime.TryEnqueueUpload(upload.request).code,
                  RenderUploadEnqueueCode::Accepted);
        ASSERT_EQ(runtime.RequestRelease(release.handle).code,
                  RenderReleaseCode::Accepted);

        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Frame,
                                             1U,
                                             RVX_TEST_TIMEOUT));
        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Upload,
                                             1U,
                                             RVX_TEST_TIMEOUT));
        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Release,
                                             1U,
                                             RVX_TEST_TIMEOUT));
        ASSERT_TRUE(WaitForTransportHighWaterAndDrain(runtime));

        const RenderDiagnosticsSnapshot diagnostics =
            runtime.GetDiagnosticsSnapshot();
        EXPECT_GE(diagnostics.frameTransport.highWaterMark, 1U);
        EXPECT_GE(diagnostics.uploadTransport.requestHighWaterMark, 1U);
        EXPECT_GE(diagnostics.releaseTransport.highWaterMark, 1U);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation,
         StopJoinsBeforeQueuedCpuPayloadDestruction)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->BlockFrames();
        auto joinProbe = std::make_shared<RenderExecutorJoinTestProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        auto runtime = std::make_shared<RenderThreadRuntime>(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateJoinRecordingDedicatedExecutor(joinProbe),
            CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime->Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(*runtime, MakePacket(6201)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Frame,
                                             1U,
                                             RVX_TEST_TIMEOUT));

        PendingGatewayWork upload = PrepareGatewayWork(*runtime, 6201);
        std::weak_ptr<const ResourceUploadRequest> queuedPayload =
            upload.request;
        ASSERT_EQ(runtime->TryEnqueueUpload(upload.request).code,
                  RenderUploadEnqueueCode::Accepted);
        upload.request.reset();
        const RenderResourceReserveResult release =
            runtime->ReserveResource(AssetId{6202},
                                     RenderResourceKind::Texture);
        ASSERT_EQ(release.code, RenderResourceReserveCode::Reserved);
        ASSERT_EQ(runtime->RequestRelease(release.handle).code,
                  RenderReleaseCode::Accepted);
        ASSERT_EQ(PublishFrame(*runtime, MakePacket(6202)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_FALSE(queuedPayload.expired());

        RenderShutdownResult shutdown;
        bool retainedAfterJoin = false;
        std::thread stopper(
            [heldRuntime = runtime,
             &shutdown,
             &retainedAfterJoin,
             queuedPayload]() mutable {
                shutdown = heldRuntime->Stop();
                retainedAfterJoin = !queuedPayload.expired();
            });
        ASSERT_TRUE(WaitForRuntimeLifecycle(
            *runtime,
            RenderLifecycleState::StopRequested));
        runtime.reset();
        probe->ReleaseFrames();
        stopper.join();

        EXPECT_EQ(shutdown.code, RenderShutdownCode::Completed);
        EXPECT_FALSE(retainedAfterJoin);
        EXPECT_TRUE(queuedPayload.expired());
        EXPECT_EQ(joinProbe->GetCallCount(), 1U);
        EXPECT_EQ(joinProbe->GetLastCode(),
                  RenderExecutorJoinCode::Joined);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Upload), 0U);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Release), 1U);
    }

    TEST(RenderThreadRuntimeValidation, StopPreemptsQueuedFrameAndSurfaceWork)
    {
        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->BlockFrames();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(config,
                                    MakeSurface(),
                                    RenderExecutorKind::Dedicated,
                                    CreateDedicatedRenderExecutor(),
                                    CreateRecordingRenderFrameConsumer(probe));
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_EQ(PublishFrame(runtime, MakePacket(1)).code,
                  RenderFramePublishCode::Accepted);
        ASSERT_TRUE(probe->WaitForEventCount(RenderRuntimeTestEvent::Frame,
                                             1,
                                             RVX_TEST_TIMEOUT));

        RenderShutdownResult shutdown;
        std::thread stopper([&runtime, &shutdown]() {
            shutdown = runtime.Stop();
        });
        ASSERT_TRUE(WaitForRuntimeLifecycle(
            runtime, RenderLifecycleState::StopRequested));
        EXPECT_EQ(PublishFrame(runtime, MakePacket(2)).code,
                  RenderFramePublishCode::ShuttingDown);
        EXPECT_EQ(runtime.RequestResize(MakeSurface(2, 80, 80)).code,
                  RenderResizeCode::ShuttingDown);
        probe->ReleaseFrames();
        stopper.join();

        EXPECT_EQ(shutdown.code, RenderShutdownCode::Completed);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Frame), 1U);
        EXPECT_EQ(probe->GetEventCount(RenderRuntimeTestEvent::Surface), 0U);
    }

    TEST(RenderThreadRuntimeValidation,
         WatchdogDefaultsAndInjectedMonotonicClockAreStable)
    {
        const RenderRuntimeConfig defaults;
        EXPECT_EQ(defaults.startupWatchdog, 60s);
        EXPECT_EQ(defaults.shutdownWatchdog, 30s);

        auto clock = std::make_shared<FakeRenderMonotonicClock>();
        const IRenderMonotonicClock::TimePoint before = clock->Now();
        clock->Advance(125ms);
        EXPECT_EQ(clock->Now() - before, 125ms);

        auto probe = std::make_shared<RenderFrameConsumerTestProbe>();
        probe->BlockStartup();
        auto timeoutClock = std::make_shared<FakeRenderMonotonicClock>();
        timeoutClock->Advance(-10ms);
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.startupWatchdog = 1ms;
        config.shutdownWatchdog = 2s;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateRecordingRenderFrameConsumer(probe),
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            timeoutClock);
        std::thread startupRelease([probe, &runtime]() {
            if (WaitForRuntimeLifecycle(runtime,
                                        RenderLifecycleState::Failed))
            {
                probe->ReleaseStartup();
            }
        });
        EXPECT_EQ(runtime.Start().code, RenderRuntimeCode::StartupTimedOut);
        startupRelease.join();
    }

    TEST(RenderThreadRuntimeValidation,
         FatalDiagnosticsArtifactIsWrittenBeforeTerminationBoundary)
    {
        RenderDiagnosticsSnapshot snapshot;
        snapshot.publicationSequence = 41U;
        snapshot.lifecycle = RenderLifecycleState::Failed;
        snapshot.backend = RHIBackendType::Vulkan;
        snapshot.lastFailure.available = true;
        snapshot.lastFailure.runtime.code = RenderRuntimeCode::DeviceLost;
        snapshot.lastFailure.runtime.nativeError = 77U;
        snapshot.lastFailure.context =
            "device lost\nbefore \"join\"\\cleanup\t";

        const std::filesystem::path path =
            std::filesystem::temp_directory_path() /
            "rvx_render_runtime_fatal_diagnostics_test.json";
        ASSERT_TRUE(RenderDiagnosticsPublisher::SaveArtifact(
            snapshot, path.string()));
        std::ifstream file(path);
        const std::string content((std::istreambuf_iterator<char>(file)),
                                  std::istreambuf_iterator<char>());
        EXPECT_NE(content.find("RenderRuntimeFatalDiagnostics"),
                  std::string::npos);
        EXPECT_NE(content.find(
                      "device lost\\nbefore \\\"join\\\"\\\\cleanup\\t"),
                  std::string::npos);
        EXPECT_NE(content.find("\"runtimeNativeError\": 77"),
                  std::string::npos);
        std::error_code removeError;
        std::filesystem::remove(path, removeError);
    }

    TEST(RenderThreadRuntimeValidation,
         RuntimeFactoryConstructsAndDestroysConsumerOnOwnerThread)
    {
        auto probe = std::make_shared<RenderRuntimeFaultProbe>();
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        RenderThreadRuntime runtime(
            config,
            MakeSurface(),
            RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(),
            CreateFaultPlanRuntimeFactory({}, probe));

        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        EXPECT_EQ(probe->GetLiveObjectCount(), 0U);
        EXPECT_EQ(probe->GetConstructionThread(),
                  probe->GetDestructionThread());
        EXPECT_NE(probe->GetConstructionThread(), std::this_thread::get_id());
    }

    TEST(RenderThreadRuntimeValidation,
         StartupFaultMatrixIsTerminalSealedAndOwnerCleaned)
    {
        const std::array startupFaults = {
            RenderRuntimeFaultPoint::FactoryCreation,
            RenderRuntimeFaultPoint::DeviceCreation,
            RenderRuntimeFaultPoint::SurfaceCreation,
            RenderRuntimeFaultPoint::ContextCreation,
            RenderRuntimeFaultPoint::RendererCreation,
            RenderRuntimeFaultPoint::ResourceCreation,
        };

        for (RenderRuntimeFaultPoint point : startupFaults)
        {
            SCOPED_TRACE(static_cast<uint32>(point));
            auto probe = std::make_shared<RenderRuntimeFaultProbe>();
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::Dedicated,
                CreateDedicatedRenderExecutor(),
                CreateFaultPlanRuntimeFactory(
                    RenderRuntimeFaultPlan{point, 1U, 0x15000000U +
                                                         static_cast<uint32>(point)},
                    probe));

            const RenderRuntimeResult start = runtime.Start();
            EXPECT_EQ(start.lifecycle, RenderLifecycleState::Failed);
            EXPECT_EQ(start.resultClass, RenderResultClass::RuntimeFatal);
            EXPECT_EQ(PublishFrame(runtime, MakePacket(8800)).code,
                      RenderFramePublishCode::ShuttingDown);
            EXPECT_EQ(probe->GetLiveObjectCount(), 0U);
            if (point != RenderRuntimeFaultPoint::FactoryCreation)
            {
                EXPECT_EQ(probe->GetConstructionThread(),
                          probe->GetDestructionThread());
            }
        }
    }

    TEST(RenderThreadRuntimeValidation,
         DeviceLossFaultMatrixUsesDistinctTeardownAndSealsPublication)
    {
        const std::array frameFaults = {
            RenderRuntimeFaultPoint::Present,
            RenderRuntimeFaultPoint::DeviceLossBeforeSubmission,
            RenderRuntimeFaultPoint::DeviceLossInFlight,
        };

        for (RenderRuntimeFaultPoint point : frameFaults)
        {
            SCOPED_TRACE(static_cast<uint32>(point));
            auto probe = std::make_shared<RenderRuntimeFaultProbe>();
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::Dedicated,
                CreateDedicatedRenderExecutor(),
                CreateFaultPlanRuntimeFactory(
                    RenderRuntimeFaultPlan{point, 1U, 0xD1500000U +
                                                         static_cast<uint32>(point)},
                    probe));
            ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
            ASSERT_EQ(PublishFrame(runtime, MakePacket(8900)).code,
                      RenderFramePublishCode::Accepted);
            ASSERT_TRUE(WaitForRuntimeLifecycle(
                runtime, RenderLifecycleState::Failed));
            EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                      RenderRuntimeCode::DeviceLost);
            EXPECT_EQ(runtime.GetLastRuntimeResult().terminalCause,
                      RenderTerminalCause::DeviceLost);
            EXPECT_EQ(PublishFrame(runtime, MakePacket(8901)).code,
                      RenderFramePublishCode::ShuttingDown);
            // The render thread reports Failed before it tears down. Stop joins it.
            static_cast<void>(runtime.Stop());
            EXPECT_EQ(probe->GetShutdownMode(),
                      RenderTeardownMode::DeviceLostTeardown);
            EXPECT_EQ(probe->GetLiveObjectCount(), 0U);
        }
    }

    TEST(RenderThreadRuntimeValidation,
         FrameExceptionAndShutdownDeviceLossDoNotEscapeOwnerThread)
    {
        {
            auto probe = std::make_shared<RenderRuntimeFaultProbe>();
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::Dedicated,
                CreateDedicatedRenderExecutor(),
                CreateFaultPlanRuntimeFactory(
                    RenderRuntimeFaultPlan{
                        RenderRuntimeFaultPoint::FrameException},
                    probe));
            ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
            ASSERT_EQ(PublishFrame(runtime, MakePacket(9000)).code,
                      RenderFramePublishCode::Accepted);
            ASSERT_TRUE(WaitForRuntimeLifecycle(
                runtime, RenderLifecycleState::Failed));
            EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                      RenderRuntimeCode::UnhandledException);
            static_cast<void>(runtime.Stop());
            EXPECT_EQ(probe->GetLiveObjectCount(), 0U);
        }

        {
            auto probe = std::make_shared<RenderRuntimeFaultProbe>();
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::Dedicated,
                CreateDedicatedRenderExecutor(),
                CreateFaultPlanRuntimeFactory(
                    RenderRuntimeFaultPlan{
                        RenderRuntimeFaultPoint::DeviceLossDuringShutdown},
                    probe));
            ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
            EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::DeviceLost);
            EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                      RenderRuntimeCode::DeviceLost);
            EXPECT_EQ(probe->GetLiveObjectCount(), 0U);
        }
    }

    TEST(RenderThreadRuntimeValidation,
         ResizeUploadAndCompletionFaultsConvergeToDeviceLoss)
    {
        {
            auto probe = std::make_shared<RenderRuntimeFaultProbe>();
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::Dedicated,
                CreateDedicatedRenderExecutor(),
                CreateFaultPlanRuntimeFactory(
                    RenderRuntimeFaultPlan{RenderRuntimeFaultPoint::Resize},
                    probe));
            ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
            ASSERT_EQ(runtime.RequestResize(MakeSurface(2, 96, 96)).code,
                      RenderResizeCode::Accepted);
            ASSERT_TRUE(WaitForRuntimeLifecycle(
                runtime, RenderLifecycleState::Failed));
            EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                      RenderRuntimeCode::DeviceLost);
            static_cast<void>(runtime.Stop());
            EXPECT_EQ(probe->GetLiveObjectCount(), 0U);
        }

        {
            auto probe = std::make_shared<RenderRuntimeFaultProbe>();
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::Dedicated,
                CreateDedicatedRenderExecutor(),
                CreateFaultPlanRuntimeFactory(
                    RenderRuntimeFaultPlan{
                        RenderRuntimeFaultPoint::UploadSubmission},
                    probe));
            ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
            PendingGatewayWork work = PrepareGatewayWork(runtime, 9100);
            ASSERT_EQ(runtime.TryEnqueueUpload(work.request).code,
                      RenderUploadEnqueueCode::Accepted);
            work.request.reset();
            ASSERT_TRUE(WaitForRuntimeLifecycle(
                runtime, RenderLifecycleState::Failed));
            EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                      RenderRuntimeCode::DeviceLost);
            static_cast<void>(runtime.Stop());
            EXPECT_EQ(probe->GetLiveObjectCount(), 0U);
        }

        for (RenderRuntimeFaultPoint point : {
                 RenderRuntimeFaultPoint::FencePoll,
                 RenderRuntimeFaultPoint::FenceWait})
        {
            SCOPED_TRACE(static_cast<uint32>(point));
            auto probe = std::make_shared<RenderRuntimeFaultProbe>();
            RenderRuntimeConfig config;
            config.backendType = RHIBackendType::DX11;
            RenderThreadRuntime runtime(
                config,
                MakeSurface(),
                RenderExecutorKind::Dedicated,
                CreateDedicatedRenderExecutor(),
                CreateFaultPlanRuntimeFactory(
                    RenderRuntimeFaultPlan{point}, probe));
            const RenderRuntimeResult start = runtime.Start();
            EXPECT_TRUE(start.code == RenderRuntimeCode::Running ||
                        start.code == RenderRuntimeCode::DeviceLost);
            ASSERT_TRUE(WaitForRuntimeLifecycle(
                runtime, RenderLifecycleState::Failed));
            EXPECT_EQ(runtime.GetLastRuntimeResult().code,
                      RenderRuntimeCode::DeviceLost);
            static_cast<void>(runtime.Stop());
            EXPECT_EQ(probe->GetLiveObjectCount(), 0U);
        }
    }

    INSTANTIATE_TEST_SUITE_P(
        RenderThreadRuntimeValidationShared,
        RuntimeConformanceTest,
        testing::Values(
            RuntimeCase{"Inline", &CreateInlineRenderExecutor, RenderExecutorKind::InlineTest, false},
            RuntimeCase{"Dedicated", &CreateDedicatedRenderExecutor, RenderExecutorKind::Dedicated, true}),
        [](const testing::TestParamInfo<RuntimeCase>& info) {
            return info.param.name;
        });
} // namespace
} // namespace RVX

namespace RVX
{
namespace
{
    // Gate individual successful dequeues without holding either runtime lock.
    // The owner alone assigns pump indices. The fixture observes the indices
    // under the gate lock before allowing the owner to resume.
    class SceneDrainGate final : public IRenderFrameAcquireHook
    {
    public:
        explicit SceneDrainGate(uint64 lastGatedRevision)
            : m_lastGatedRevision(lastGatedRevision) {}

        void AfterSceneUpdateAcquired(uint64 revision) noexcept override
        {
            if (revision >= m_dequeuePump.size())
                return;
            std::unique_lock lock(m_mutex);
            m_dequeuePump[revision] = m_pump;
            m_changed.notify_all();
            if (revision >= 2 && revision <= m_lastGatedRevision)
            {
                if (!m_changed.wait_for(lock, RVX_TEST_TIMEOUT * 2, [&] {
                        return m_allReleased || m_released[revision];
                    }))
                    m_gateTimedOut = true;
            }
        }

        void AfterSceneUpdateApplied(uint64 revision) noexcept override
        {
            std::lock_guard lock(m_mutex);
            if (m_applicationCount < m_applied.size())
                m_applied[m_applicationCount++] = revision;
            else
                m_applicationOverflow = true;
        }

        void BeforeFrameAcquire() noexcept override
        {
            std::lock_guard lock(m_mutex);
            ++m_pump;
        }

        bool WaitForDequeue(uint64 revision)
        {
            std::unique_lock lock(m_mutex);
            return m_changed.wait_for(lock, RVX_TEST_TIMEOUT, [&] {
                return m_dequeuePump[revision] != 0;
            });
        }

        uint64 DequeuePump(uint64 revision)
        {
            std::lock_guard lock(m_mutex);
            return m_dequeuePump[revision];
        }

        void Release(uint64 revision)
        {
            {
                std::lock_guard lock(m_mutex);
                m_released[revision] = true;
            }
            m_changed.notify_all();
        }

        void ReleaseAll()
        {
            {
                std::lock_guard lock(m_mutex);
                m_allReleased = true;
            }
            m_changed.notify_all();
        }

        std::vector<uint64> AppliedRevisions()
        {
            std::lock_guard lock(m_mutex);
            return {m_applied.begin(), m_applied.begin() + m_applicationCount};
        }

        bool ObservationComplete()
        {
            std::lock_guard lock(m_mutex);
            return !m_applicationOverflow && !m_gateTimedOut;
        }

    private:
        static constexpr std::size_t RevisionCapacity = 8;
        std::mutex m_mutex;
        std::condition_variable m_changed;
        const uint64 m_lastGatedRevision;
        std::array<uint64, RevisionCapacity> m_dequeuePump{};
        std::array<uint64, RevisionCapacity> m_applied{};
        std::array<bool, RevisionCapacity> m_released{};
        std::size_t m_applicationCount = 0;
        uint64 m_pump = 1;
        bool m_allReleased = false;
        bool m_applicationOverflow = false;
        bool m_gateTimedOut = false;
    };

    struct UnblockSceneDrainOnExit
    {
        SceneDrainGate& gate;
        ~UnblockSceneDrainOnExit() { gate.ReleaseAll(); }
    };

    struct SceneDrainObservations
    {
        std::atomic<uint64> lastResizeGeneration{0};
        std::atomic<uint64> lastConsumedRevision{0};
        std::atomic<uint64> viewCount{0};
        std::atomic<uint64> uploadCount{0};
        std::atomic<uint64> releaseCount{0};
        std::atomic<uint64> wrongViewCount{0};
        std::atomic<uint64> normalShutdownCount{0};
    };

    class SceneDrainConsumer final : public IRenderFrameConsumer
    {
    public:
        explicit SceneDrainConsumer(SceneDrainObservations& observed) : m_observed(observed) {}

        RenderRuntimeResult Initialize(const RenderRuntimeConfig& config,
                                       const NativeSurfaceDesc& surface,
                                       RenderResourceStatusTable& status) override
        {
            m_generation = surface.generation;
            return m_presenting.Initialize(config, surface, status);
        }

        RenderRuntimeResult ApplySurface(const NativeSurfaceDesc& surface) override
        {
            m_generation = surface.generation;
            m_observed.lastResizeGeneration.store(surface.generation);
            return m_presenting.ApplySurface(surface);
        }

        RenderRuntimeResult ConsumeFrameV5(const RenderFramePacketV5& packet,
                                           const RenderSceneDatabase& database) override
        {
            const auto& header = packet.GetHeader();
            if (header.requiredSceneRevision > database.GetRevision() ||
                header.surfaceGeneration != m_generation)
                ++m_observed.wrongViewCount;
            auto result = m_presenting.ConsumeFrameV5(packet, database);
            m_observed.lastConsumedRevision.store(database.GetRevision());
            ++m_observed.viewCount;
            return result;
        }

        void ProcessUpload(ResourceUploadRequestRef) override { ++m_observed.uploadCount; }
        void ProcessRelease(RenderResourceHandle) override { ++m_observed.releaseCount; }
        void PollCompletion() override {}
        void RetireCompleted() override {}

        void PopulateDiagnostics(RenderDiagnosticsSnapshot& diagnostics) const override
        {
            m_presenting.PopulateDiagnostics(diagnostics);
        }

        RenderShutdownResult Shutdown(RenderTeardownMode mode) noexcept override
        {
            if (mode == RenderTeardownMode::NormalDrain)
                ++m_observed.normalShutdownCount;
            return m_presenting.Shutdown(mode);
        }

    private:
        SceneDrainObservations& m_observed;
        PresentingSceneConsumer m_presenting;
        uint64 m_generation = 0;
    };

    TEST(RenderThreadRuntimeValidation, ReliableUpdatesYieldWithoutDroppingRevisions)
    {
        auto gate = std::make_shared<SceneDrainGate>(5);
        SceneDrainObservations observed;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.transports.sceneUpdateCapacity = 2u;
        RenderThreadRuntime runtime(config, MakeSurface(), RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(), std::make_unique<SceneDrainConsumer>(observed),
            nullptr, nullptr, nullptr, nullptr, nullptr, gate);
        const UnblockSceneDrainOnExit cleanup{*gate};
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        auto upload = MakeTransportRequest(runtime, 1, 8);
        ASSERT_TRUE(upload);
        const auto release = runtime.ReserveResource(AssetId{8100u}, RenderResourceKind::Material);
        ASSERT_EQ(release.code, RenderResourceReserveCode::Reserved);
        ASSERT_TRUE(PublishFrame(runtime, MakePacket(1)).sceneUpdateAccepted);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 1));

        ASSERT_TRUE(PublishFrame(runtime, MakeSkyDelta(2, 2)).sceneUpdateAccepted);
        ASSERT_TRUE(gate->WaitForDequeue(2));
        ASSERT_TRUE(PublishFrame(runtime, MakeSkyDelta(3, 3)).sceneUpdateAccepted);
        ASSERT_TRUE(PublishFrame(runtime, MakeSkyDelta(4, 4)).sceneUpdateAccepted);
        // Capacity two is now full. Rejected offer changes neither revision
        // nor producer sequence, and the same logical update can be retried.
        EXPECT_EQ(PublishFrame(runtime, MakeSkyDelta(5, 5)).code,
                  RenderFramePublishCode::SceneUpdateBackpressure);
        ASSERT_EQ(runtime.TryEnqueueUpload(std::move(upload)).code, RenderUploadEnqueueCode::Accepted);
        ASSERT_EQ(runtime.RequestRelease(release.handle).code, RenderReleaseCode::Accepted);
        gate->Release(2);
        ASSERT_TRUE(gate->WaitForDequeue(3));
        ASSERT_TRUE(PublishFrame(runtime, MakeSkyDelta(5, 5)).sceneUpdateAccepted);
        gate->Release(3);
        ASSERT_TRUE(gate->WaitForDequeue(4));

        // Even though the producer kept the queue nonempty, revision 4 must
        // belong to the next pump, after the release and upload stages ran.
        EXPECT_EQ(gate->DequeuePump(2), gate->DequeuePump(3));
        EXPECT_GT(gate->DequeuePump(4), gate->DequeuePump(3));
        EXPECT_EQ(observed.uploadCount.load(), 1u);
        EXPECT_EQ(observed.releaseCount.load(), 1u);
        // Mailbox still had the revision-5 view. The owner cannot consume it
        // while only revisions 1 through 3 have applied.
        EXPECT_EQ(observed.viewCount.load(), 1u);
        EXPECT_EQ(gate->AppliedRevisions(), (std::vector<uint64>{1, 2, 3}));

        // Request resize while the owner is inside the scene stage. The new
        // generation view requires the last accepted reliable mutation.
        const auto resized = MakeSurface(2, 96, 80);
        ASSERT_EQ(runtime.RequestResize(resized).code, RenderResizeCode::Accepted);
        const auto view = PublishFrame(runtime, MakeViewOnlyPacket(6, 5, resized));
        ASSERT_TRUE(view.code == RenderFramePublishCode::Accepted ||
                    view.code == RenderFramePublishCode::ReplacedOlder);
        ASSERT_FALSE(view.viewDiscardedForSurface);
        gate->Release(4);
        ASSERT_TRUE(gate->WaitForDequeue(5));
        gate->Release(5);

        ASSERT_TRUE(WaitForSurfaceGeneration(runtime, 2));
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 6));
        const auto diagnostics = runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(observed.lastResizeGeneration.load(), 2u);
        EXPECT_EQ(observed.lastConsumedRevision.load(), 5u);
        EXPECT_EQ(observed.viewCount.load(), 2u);
        EXPECT_EQ(observed.wrongViewCount.load(), 0u);
        EXPECT_EQ(diagnostics.sceneValues.appliedSceneRevision, 5u);
        EXPECT_TRUE(diagnostics.mutationEvidence.presentedScene.IsValid());
        EXPECT_EQ(gate->AppliedRevisions(), (std::vector<uint64>{1, 2, 3, 4, 5}));
        EXPECT_TRUE(gate->ObservationComplete());
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
        EXPECT_EQ(observed.normalShutdownCount.load(), 1u);
    }

    TEST(RenderThreadRuntimeValidation, StopDiscardsReliableBacklogAfterTheOwnerSlice)
    {
        auto gate = std::make_shared<SceneDrainGate>(3);
        SceneDrainObservations observed;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.transports.sceneUpdateCapacity = 2u;
        RenderThreadRuntime runtime(config, MakeSurface(), RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(), std::make_unique<SceneDrainConsumer>(observed),
            nullptr, nullptr, nullptr, nullptr, nullptr, gate);
        const UnblockSceneDrainOnExit cleanup{*gate};
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_TRUE(PublishFrame(runtime, MakePacket(1)).sceneUpdateAccepted);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 1));

        ASSERT_TRUE(PublishFrame(runtime, MakeSkyDelta(2, 2)).sceneUpdateAccepted);
        ASSERT_TRUE(gate->WaitForDequeue(2));
        ASSERT_TRUE(PublishFrame(runtime, MakeSkyDelta(3, 3)).sceneUpdateAccepted);
        ASSERT_TRUE(PublishFrame(runtime, MakeSkyDelta(4, 4)).sceneUpdateAccepted);
        gate->Release(2);
        ASSERT_TRUE(gate->WaitForDequeue(3));
        ASSERT_TRUE(PublishFrame(runtime, MakeSkyDelta(5, 5)).sceneUpdateAccepted);

        RenderShutdownResult shutdown;
        std::jthread stopper([&] { shutdown = runtime.Stop(); });
        const UnblockSceneDrainOnExit unblockStop{*gate};
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        bool stopPublished = false;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (runtime.GetLastRuntimeResult().code == RenderRuntimeCode::StopRequested)
            {
                stopPublished = true;
                break;
            }
            std::this_thread::yield();
        }
        if (stopPublished)
        {
            const auto late = PublishFrame(runtime, MakeSkyDelta(6, 6));
            EXPECT_EQ(late.code, RenderFramePublishCode::ShuttingDown);
            EXPECT_FALSE(late.sceneUpdateAccepted);
        }
        // Release before joining even if Stop publication timed out. Keep
        // fatal test assertions outside this blocked-join window.
        gate->ReleaseAll();
        stopper.join();

        ASSERT_TRUE(stopPublished);
        EXPECT_EQ(shutdown.code, RenderShutdownCode::Completed);
        EXPECT_EQ(observed.normalShutdownCount.load(), 1u);
        EXPECT_EQ(observed.viewCount.load(), 1u);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().lastPresentedFrameSequence, 1u);
        EXPECT_EQ(runtime.GetDiagnosticsSnapshot().lastSubmittedFrameSequence, 1u);
        EXPECT_EQ(gate->DequeuePump(4), 0u);
        EXPECT_EQ(gate->DequeuePump(5), 0u);
        // Revision 3 was already owner-owned at Stop. Keeping or abandoning
        // that popped item is allowed; queued revisions 4 and 5 must never apply.
        const auto applied = gate->AppliedRevisions();
        EXPECT_TRUE(applied == (std::vector<uint64>{1, 2}) ||
                    applied == (std::vector<uint64>{1, 2, 3}));
        EXPECT_TRUE(gate->ObservationComplete());
    }

    TEST(RenderThreadRuntimeValidation, RejectedResetNeedsCheckpointAcrossSceneSlices)
    {
        auto gate = std::make_shared<SceneDrainGate>(6);
        SceneDrainObservations observed;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.transports.sceneUpdateCapacity = 2u;
        RenderThreadRuntime runtime(config, MakeSurface(), RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(), std::make_unique<SceneDrainConsumer>(observed),
            nullptr, nullptr, nullptr, nullptr, nullptr, gate);
        const UnblockSceneDrainOnExit cleanup{*gate};
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);

        // A light exercises the retained source identity check without
        // introducing an unrelated dependency on a registered mesh.
        const auto fullScene = [](uint64 revision, uint32 entitySlot)
        {
            RenderLightSnapshot light;
            light.lightId = 11;
            light.source = {.sceneRuntimeId = 1, .entitySlot = entitySlot, .entityGeneration = 0};
            light.type = RenderLightType::Point;
            light.intensityUnit = RenderLightIntensityUnit::Lumen;
            light.intensity = 12.0F;
            RenderSceneMutationAccumulator update;
            update.Begin(0, true);
            EXPECT_TRUE(update.UpsertLight(light, true));
            update.UpsertSky({});
            update.UpsertEnvironment({});
            auto packet = MakeViewOnlyPacket(revision, revision);
            packet.sceneUpdate =
                std::make_unique<const RenderSceneUpdateBatch>(update.Build(revision));
            return packet;
        };
        ASSERT_TRUE(PublishFrame(runtime, fullScene(1, 11)).sceneUpdateAccepted);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 1));

        // Admission succeeds, but changing the source behind a live ID is
        // rejected by the database. Deltas straddle the end of this slice.
        ASSERT_TRUE(PublishFrame(runtime, fullScene(2, 12)).sceneUpdateAccepted);
        ASSERT_TRUE(gate->WaitForDequeue(2));
        ASSERT_TRUE(PublishFrame(runtime, MakeSkyDelta(3, 3)).sceneUpdateAccepted);
        ASSERT_TRUE(PublishFrame(runtime, MakeSkyDelta(4, 4)).sceneUpdateAccepted);
        gate->Release(2);
        ASSERT_TRUE(gate->WaitForDequeue(3));
        EXPECT_TRUE(PublishFrame(runtime, MakeViewOnlyPacket(5, 4)).sceneCheckpointRequested);
        gate->Release(3);
        ASSERT_TRUE(gate->WaitForDequeue(4));
        EXPECT_GT(gate->DequeuePump(4), gate->DequeuePump(3));
        EXPECT_EQ(observed.viewCount.load(), 1u);

        const auto retry = PublishFrame(runtime, fullScene(6, 11));
        ASSERT_TRUE(retry.sceneUpdateAccepted);
        EXPECT_FALSE(retry.sceneCheckpointRequested);
        gate->Release(4);
        ASSERT_TRUE(gate->WaitForDequeue(6));
        EXPECT_EQ(gate->AppliedRevisions(), (std::vector<uint64>{1}));
        EXPECT_EQ(observed.viewCount.load(), 1u);
        gate->Release(6);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 6));
        const auto restored = runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(restored.mutationEvidence.presentedScene.databaseTransition,
                  RenderSceneDatabaseTransition::FullReset);
        EXPECT_EQ(observed.lastConsumedRevision.load(), 6u);
        EXPECT_EQ(observed.viewCount.load(), 2u);
        const auto subsequent = PublishFrame(runtime, MakeSkyDelta(7, 7));
        ASSERT_TRUE(subsequent.sceneUpdateAccepted);
        EXPECT_FALSE(subsequent.sceneCheckpointRequested);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 7));
        EXPECT_EQ(gate->AppliedRevisions(), (std::vector<uint64>{1, 6, 7}));
        EXPECT_EQ(observed.wrongViewCount.load(), 0u);
        EXPECT_TRUE(gate->ObservationComplete());
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }

    TEST(RenderThreadRuntimeValidation, LatestViewWaitsForAllReliableSlices)
    {
        auto gate = std::make_shared<SceneDrainGate>(7);
        SceneDrainObservations observed;
        RenderRuntimeConfig config;
        config.backendType = RHIBackendType::DX11;
        config.transports.sceneUpdateCapacity = 2u;
        RenderThreadRuntime runtime(config, MakeSurface(), RenderExecutorKind::Dedicated,
            CreateDedicatedRenderExecutor(), std::make_unique<SceneDrainConsumer>(observed),
            nullptr, nullptr, nullptr, nullptr, nullptr, gate);
        const UnblockSceneDrainOnExit cleanup{*gate};
        ASSERT_EQ(runtime.Start().code, RenderRuntimeCode::Running);
        ASSERT_TRUE(PublishFrame(runtime, MakePacket(1)).sceneUpdateAccepted);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 1));

        // As soon as one revision is dequeued, keep the FIFO full again.
        // Only the view may be replaced. Its backing mutations must survive.
        ASSERT_TRUE(PublishFrame(runtime, MakeSkyDelta(2, 2)).sceneUpdateAccepted);
        ASSERT_TRUE(gate->WaitForDequeue(2));
        ASSERT_TRUE(PublishFrame(runtime, MakeSkyDelta(3, 3)).sceneUpdateAccepted);
        for (uint64 revision = 2; revision <= 5; ++revision)
        {
            ASSERT_TRUE(gate->WaitForDequeue(revision));
            ASSERT_TRUE(PublishFrame(runtime, MakeSkyDelta(revision + 2, revision + 2))
                            .sceneUpdateAccepted);
            gate->Release(revision);
        }
        ASSERT_TRUE(gate->WaitForDequeue(6));
        EXPECT_GT(gate->DequeuePump(4), gate->DequeuePump(3));
        EXPECT_GT(gate->DequeuePump(6), gate->DequeuePump(5));
        const auto waiting = runtime.GetDiagnosticsSnapshot();
        EXPECT_EQ(waiting.lastAcquiredFrameSequence, 7u);
        EXPECT_EQ(waiting.lastPresentedFrameSequence, 1u);
        EXPECT_EQ(observed.viewCount.load(), 1u);
        gate->Release(6);
        ASSERT_TRUE(gate->WaitForDequeue(7));
        EXPECT_EQ(observed.viewCount.load(), 1u);
        gate->Release(7);
        ASSERT_TRUE(WaitForPresentedFrame(runtime, 7));
        EXPECT_EQ(observed.viewCount.load(), 2u);
        EXPECT_EQ(observed.lastConsumedRevision.load(), 7u);
        EXPECT_EQ(observed.wrongViewCount.load(), 0u);
        EXPECT_EQ(gate->AppliedRevisions(), (std::vector<uint64>{1, 2, 3, 4, 5, 6, 7}));
        EXPECT_TRUE(gate->ObservationComplete());
        EXPECT_EQ(runtime.Stop().code, RenderShutdownCode::Completed);
    }
}
}
