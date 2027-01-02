#include "Core/Job/JobSystem.h"
#include "RenderContracts/RenderWorkBudget.h"
#include "Resource/ResourceManager.h"
#include "Resource/Types/ModelResource.h"
#include "Resource/Types/TextureResource.h"
#include "ResourceRuntime/TextureSourceDecode.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <utility>

namespace
{
    using namespace RVX;
    using namespace RVX::Resource;
    using Stage = ModelTextureStreamingStage;

    class LoadedTexture final : public TextureResource
    {
    public:
        explicit LoadedTexture(ResourceId id)
        {
            SetId(id);
            SetData({0, 0, 0, 255}, {.width = 1, .height = 1});
            MarkStreamingPlaceholder(true);
            CommitLoadedState();
        }
    };

    class LoadedModel final : public ModelResource
    {
    public:
        LoadedModel(ResourceId id, ResourceHandle<TextureResource> texture, uint64 estimated, size_t input)
        {
            SetId(id);
            ModelTextureStreamingSource source;
            source.texture = std::move(texture);
            source.estimatedDecodedBytes = estimated;
            source.reference.sourceType = TextureSourceType::Embedded;
            source.reference.capturedPayload = std::make_shared<const std::vector<uint8_t>>(input, 42);
            SetTextureStreamingSources({std::move(source)});
            CommitLoadedState();
        }
    };

    struct DecodeControl
    {
        std::atomic_uint calls{0};
        std::atomic_bool worker{false};
        std::atomic_bool block{false};
        std::atomic_bool fail{false};
        std::atomic_bool observedCancellation{false};
        std::promise<void> entered;
        std::promise<void> release;
    };

    class ControlledDecoder final : public ITextureSourceDecoder
    {
    public:
        explicit ControlledDecoder(std::shared_ptr<DecodeControl> control)
            : m_control(std::move(control)) {}

        bool Decode(const TextureReference&, const std::string&, const Diagnostics::TraceContext&,
                    DecodedTextureData& data, std::string& error,
                    const std::function<bool()>& cancelled) override
        {
            m_control->worker = JobSystem::Get().IsCurrentThreadWorker();
            if (++m_control->calls == 1 && m_control->block)
            {
                m_control->entered.set_value();
                auto release = m_control->release.get_future();
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
                while (release.wait_for(std::chrono::milliseconds(1)) != std::future_status::ready)
                {
                    if (cancelled())
                    {
                        m_control->observedCancellation = true;
                        return false;
                    }
                    if (std::chrono::steady_clock::now() >= deadline)
                        return false;
                }
            }
            if (m_control->fail)
            {
                error = "Injected decoder failure";
                return false;
            }
            data.bytes = std::make_shared<const std::vector<uint8_t>>(16, 255);
            data.metadata.width = 2;
            data.metadata.height = 2;
            return true;
        }

    private:
        std::shared_ptr<DecodeControl> m_control;
    };

    class TextureWorkBudgetValidation : public testing::Test
    {
    protected:
        void Initialize(uint64 localLimit = 64)
        {
            ResourceManagerConfig config;
            config.asyncThreadCount = 2;
            config.modelTextureDecodedByteBudget = localLimit;
            config.modelTextureMaxConcurrentDecodes = 2;
            ResourceManagerDependencies dependencies;
            dependencies.textureSourceDecoder = std::make_unique<ControlledDecoder>(control);
            manager.Initialize(config, std::move(dependencies));
            ASSERT_TRUE(manager.IsInitialized());
            manager.SetLifecycleEventCallback([this](const ResourceLifecycleEvent& event)
            {
                if (event.type == ResourceLifecycleEventType::Reloaded)
                    ++reloads;
            });
        }

        void TearDown() override { manager.Shutdown(); }

        bool Drain()
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            do
            {
                manager.ProcessCompletedLoads();
                const auto stats = manager.GetModelTextureStreamingStats();
                if (!stats.activeDecodes && !stats.queuedDecodes)
                    return true;
                std::this_thread::yield();
            } while (std::chrono::steady_clock::now() < deadline);
            return false;
        }

        bool Entered()
        {
            return control->entered.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        }

        void ShutdownWithWatchdog()
        {
            // Never put the escape signal on the shared pool under test.
            std::promise<void> stopped;
            auto watchdog = std::async(std::launch::async, [state = control, done = stopped.get_future()]() mutable
            {
                if (done.wait_for(std::chrono::seconds(2)) == std::future_status::ready)
                    return true;
                state->release.set_value();
                return false;
            });
            manager.Shutdown();
            stopped.set_value();
            EXPECT_TRUE(watchdog.get());
            EXPECT_TRUE(control->observedCancellation.load());
            EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
        }

        void CheckSiblingFailure(bool publicationFailure, bool shared)
        {
            Initialize();
            ASSERT_EQ(JobSystem::Get().GetWorkerCount(), 2u);
            if (shared)
                ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
            control->block = true;
            control->fail = !publicationFailure;
            ModelTextureStreamingSource first;
            first.texture = texture;
            first.estimatedDecodedBytes = 32;
            first.reference.sourceType = TextureSourceType::Embedded;
            first.reference.embeddedData.assign(6, 42);
            auto second = first;
            second.texture = ResourceHandle<TextureResource>(new LoadedTexture(502));
            model->SetTextureStreamingSources({first, second});
            ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
            ASSERT_TRUE(Entered());
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (std::chrono::steady_clock::now() < deadline &&
                   model->GetTextureStreamingSnapshot().stage != Stage::Failed)
            {
                manager.ProcessCompletedLoads();
                const auto pending = manager.GetPendingModelTexturePublicationTickets();
                if (publicationFailure && !pending.empty())
                {
                    ASSERT_EQ(pending.size(), 1u);
                    EXPECT_EQ(pending[0].epoch, shared ? budget->GetSnapshot().epoch : 0u);
                    ASSERT_TRUE(manager.CompleteModelTexturePublication(pending[0], false));
                }
                std::this_thread::yield();
            }
            ASSERT_EQ(model->GetTextureStreamingSnapshot().stage, Stage::Failed);
            ASSERT_EQ(control->calls.load(), 2u);
            EXPECT_EQ(reloads, publicationFailure ? 1u : 0u);
            // Failure must cancel its sibling even before Stop. The owner has
            // now pruned the failed model; only the job carries its live token.
            const auto cancelDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (!control->observedCancellation && std::chrono::steady_clock::now() < cancelDeadline)
                std::this_thread::yield();
            EXPECT_TRUE(control->observedCancellation.load());
            ShutdownWithWatchdog();
            EXPECT_EQ(model->GetTextureStreamingSnapshot().stage, Stage::Failed);
        }

        std::shared_ptr<DecodeControl> control = std::make_shared<DecodeControl>();
        std::shared_ptr<RenderWorkBudget> budget = std::make_shared<RenderWorkBudget>(
            RenderWorkBudgetLimits{.io = 12, .decoded = 64});
        ResourceHandle<TextureResource> texture{new LoadedTexture(501)};
        ResourceHandle<ModelResource> model{new LoadedModel(401, texture, 64, 12)};
        uint32 reloads = 0;
        ResourceManager manager;
    };

    class OccupiedExternalPool
    {
    public:
        bool Start()
        {
            if (JobSystem::Get().IsInitialized())
                return false;
            JobSystem::Get().Initialize(1);
            m_ownsPool = true;
            std::promise<void> started;
            auto ready = started.get_future();
            m_otherJob = JobSystem::Get().SubmitWithResult(
                [entered = std::move(started), signal = m_release.get_future()]() mutable
                {
                    entered.set_value();
                    return signal.wait_for(std::chrono::seconds(5));
                });
            return ready.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
        }

        void Release()
        {
            if (m_otherJob.valid())
            {
                m_release.set_value();
                EXPECT_EQ(m_otherJob.get(), std::future_status::ready);
            }
        }

        ~OccupiedExternalPool()
        {
            Release();
            if (m_ownsPool)
                JobSystem::Get().Shutdown();
        }

    private:
        bool m_ownsPool = false;
        std::promise<void> m_release;
        std::future<std::future_status> m_otherJob;
    };

    TEST_F(TextureWorkBudgetValidation, SharedPressureKeepsRequestAndChargesActualPublication)
    {
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        Initialize();
        RenderWorkLease other;
        ASSERT_EQ(budget->TryAcquire(RenderWorkClass::Geometry, {.decoded = 1}, other),
                  RenderBudgetResult::Accepted);
        control->block = true;
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        manager.ProcessCompletedLoads();
        EXPECT_EQ(manager.GetModelTextureStreamingStats().queuedDecodes, 1u);
        EXPECT_EQ(manager.GetModelTextureStreamingStats().reservedDecodedBytes, 0u);
        EXPECT_EQ(control->calls.load(), 0u);
        EXPECT_TRUE(manager.SetRenderWorkBudget(budget));
        EXPECT_FALSE(manager.SetRenderWorkBudget({}));
        EXPECT_FALSE(manager.SetRenderWorkBudget(std::make_shared<RenderWorkBudget>()));
        other.Reset();
        manager.ProcessCompletedLoads();
        ASSERT_TRUE(Entered());
        EXPECT_TRUE(control->worker.load());
        const auto decoding = budget->GetSnapshot();
        const auto index = static_cast<size_t>(RenderWorkClass::Texture);
        EXPECT_EQ(decoding.byClass[index].io, 12u);
        EXPECT_EQ(decoding.byClass[index].decoded, 64u);
        EXPECT_EQ(decoding.activeLeases, 1u);
        control->release.set_value();
        ASSERT_TRUE(Drain());
        ASSERT_EQ(reloads, 1u);
        ASSERT_EQ(manager.GetPendingModelTexturePublications().size(), 1u);
        EXPECT_EQ(model->GetTextureStreamingSnapshot().stage, Stage::Uploading);
        EXPECT_TRUE(texture->IsStreamingPlaceholder());
        EXPECT_EQ(texture->GetData().size(), 16u);
        EXPECT_EQ(manager.GetModelTextureStreamingStats().reservedDecodedBytes, 16u);
        EXPECT_EQ(budget->GetSnapshot().used.io, 0u);
        EXPECT_EQ(budget->GetSnapshot().used.decoded, 16u);
        const auto tickets = manager.GetPendingModelTexturePublicationTickets();
        ASSERT_EQ(tickets.size(), 1u);
        EXPECT_EQ(tickets[0].texture, texture);
        EXPECT_EQ(tickets[0].epoch, budget->GetSnapshot().epoch);
        EXPECT_NE(tickets[0].requestId, 0u);
        EXPECT_FALSE(manager.CompleteModelTexturePublication(texture.GetId(), true));
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 1u);
        EXPECT_TRUE(manager.CompleteModelTexturePublication(tickets[0], true));
        EXPECT_EQ(model->GetTextureStreamingSnapshot().stage, Stage::FullyResident);
        EXPECT_FALSE(texture->IsStreamingPlaceholder());
        EXPECT_TRUE(texture->GetData().empty());
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
        EXPECT_FALSE(manager.CompleteModelTexturePublication(tickets[0], true));
    }

    TEST_F(TextureWorkBudgetValidation, OversizeFailsBeforeDecodeAndLocalLimitRemainsIndependent)
    {
        Initialize(64);
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        budget->SetLimits({.io = 11});
        EXPECT_FALSE(manager.BeginModelTextureStreaming(model));
        EXPECT_EQ(model->GetTextureStreamingSnapshot().stage, Stage::Failed);
        EXPECT_NE(model->GetTextureStreamingSnapshot().error.find("shared"), std::string::npos);
        ResourceHandle<ModelResource> second{new LoadedModel(402, texture, 64, 12)};
        budget->SetLimits({.decoded = 63});
        EXPECT_FALSE(manager.BeginModelTextureStreaming(second));
        EXPECT_EQ(second->GetTextureStreamingSnapshot().stage, Stage::Failed);
        ResourceHandle<ModelResource> third{new LoadedModel(403, texture, 65, 12)};
        budget->SetLimits({});
        EXPECT_FALSE(manager.BeginModelTextureStreaming(third));
        EXPECT_NE(third->GetTextureStreamingSnapshot().error.find("configured"), std::string::npos);
        EXPECT_EQ(control->calls.load(), 0u);
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
    }

    TEST_F(TextureWorkBudgetValidation, CancelPendingOrActiveDecodeAndPendingPublication)
    {
        Initialize();
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        RenderWorkLease lighting;
        ASSERT_EQ(budget->TryAcquire(RenderWorkClass::Lighting, {.io = 1}, lighting),
                  RenderBudgetResult::Accepted);
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        EXPECT_EQ(manager.CancelModelTextureStreaming(model.GetId()).cancelledQueuedDecodes, 1u);
        lighting.Reset();
        EXPECT_EQ(control->calls.load(), 0u);
        control->block = true;
        ResourceHandle<ModelResource> active{new LoadedModel(402, texture, 64, 12)};
        ASSERT_TRUE(manager.BeginModelTextureStreaming(active));
        ASSERT_TRUE(Entered());
        EXPECT_EQ(manager.CancelModelTextureStreaming(active.GetId()).cancellationRequestedForActiveDecodes, 1u);
        ASSERT_TRUE(Drain());
        EXPECT_EQ(reloads, 0u);
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
        ResourceHandle<ModelResource> waiting{new LoadedModel(403, texture, 64, 12)};
        ASSERT_TRUE(manager.BeginModelTextureStreaming(waiting));
        ASSERT_TRUE(Drain());
        ASSERT_EQ(reloads, 1u);
        const auto cancelled = manager.CancelModelTextureStreaming(waiting.GetId());
        EXPECT_EQ(cancelled.cancelledPendingPublications, 1u);
        EXPECT_EQ(cancelled.releasedReservedBytes, 16u);
        EXPECT_TRUE(texture->GetData().empty());
        EXPECT_TRUE(texture->IsStreamingPlaceholder());
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
    }

    TEST_F(TextureWorkBudgetValidation, StaleQueuedOrRunningDecodeCannotPublishInNewEpoch)
    {
        Initialize();
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        RenderWorkLease held;
        ASSERT_EQ(budget->TryAcquire(RenderWorkClass::Shadow, {.io = 1}, held), RenderBudgetResult::Accepted);
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        budget->Invalidate();
        ASSERT_TRUE(Drain());
        EXPECT_EQ(control->calls.load(), 0u);
        EXPECT_EQ(model->GetTextureStreamingSnapshot().stage, Stage::Failed);
        control->block = true;
        ResourceHandle<ModelResource> next{new LoadedModel(402, texture, 64, 12)};
        ASSERT_TRUE(manager.BeginModelTextureStreaming(next));
        ASSERT_TRUE(Entered());
        budget->Invalidate();
        RenderWorkLease newer;
        ASSERT_EQ(budget->TryAcquire(RenderWorkClass::Geometry, {.io = 12, .decoded = 64}, newer),
                  RenderBudgetResult::Accepted);
        control->release.set_value();
        ASSERT_TRUE(Drain());
        EXPECT_EQ(next->GetTextureStreamingSnapshot().stage, Stage::Failed);
        EXPECT_EQ(reloads, 0u);
        EXPECT_TRUE(manager.GetPendingModelTexturePublications().empty());
        EXPECT_EQ(budget->GetSnapshot().used.io, 12u);
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 1u);
    }

    TEST_F(TextureWorkBudgetValidation, StalePublicationCannotBecomeResidentEvenOnSuccessfulCallback)
    {
        Initialize();
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        ASSERT_TRUE(Drain());
        const auto tickets = manager.GetPendingModelTexturePublicationTickets();
        ASSERT_EQ(tickets.size(), 1u);
        budget->Invalidate();
        EXPECT_TRUE(manager.GetPendingModelTexturePublications().empty());
        EXPECT_FALSE(manager.CompleteModelTexturePublication(tickets[0], true));
        EXPECT_EQ(model->GetTextureStreamingSnapshot().stage, Stage::Failed);
        EXPECT_TRUE(texture->IsStreamingPlaceholder());
        EXPECT_TRUE(texture->GetData().empty());
        ResourceHandle<ModelResource> next{new LoadedModel(402, texture, 64, 12)};
        ASSERT_TRUE(manager.BeginModelTextureStreaming(next));
        ASSERT_TRUE(Drain());
        budget->Invalidate();
        manager.ProcessCompletedLoads();
        EXPECT_EQ(next->GetTextureStreamingSnapshot().stage, Stage::Failed);
        EXPECT_EQ(manager.GetModelTextureStreamingStats().pendingPublications, 0u);
    }

    TEST_F(TextureWorkBudgetValidation, LateCompletionFromPreviousEpochCannotRetireReusedTexture)
    {
        Initialize();
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        ASSERT_TRUE(Drain());
        const auto old = manager.GetPendingModelTexturePublicationTickets();
        ASSERT_EQ(old.size(), 1u);
        budget->Invalidate();
        manager.ProcessCompletedLoads();
        ASSERT_EQ(model->GetTextureStreamingSnapshot().stage, Stage::Failed);

        ResourceHandle<ModelResource> next{new LoadedModel(402, texture, 64, 12)};
        ASSERT_TRUE(manager.BeginModelTextureStreaming(next));
        ASSERT_TRUE(Drain());
        const auto current = manager.GetPendingModelTexturePublicationTickets();
        ASSERT_EQ(current.size(), 1u);
        ASSERT_EQ(old[0].texture.Get(), current[0].texture.Get());
        ASSERT_NE(old[0].epoch, current[0].epoch);
        ASSERT_NE(old[0].requestId, current[0].requestId);
        EXPECT_FALSE(manager.CompleteModelTexturePublication(old[0], true));
        EXPECT_FALSE(manager.CompleteModelTexturePublication(old[0], false));
        auto wrongEpoch = current[0];
        wrongEpoch.epoch = old[0].epoch;
        EXPECT_FALSE(manager.CompleteModelTexturePublication(wrongEpoch, true));
        auto wrongObject = current[0];
        wrongObject.texture = ResourceHandle<TextureResource>(new LoadedTexture(texture.GetId()));
        EXPECT_FALSE(manager.CompleteModelTexturePublication(wrongObject, true));
        EXPECT_FALSE(manager.CompleteModelTexturePublication(texture.GetId(), false));
        EXPECT_EQ(manager.GetPendingModelTexturePublicationTickets(), current);
        EXPECT_EQ(manager.GetModelTextureStreamingStats().reservedDecodedBytes, 16u);
        EXPECT_EQ(budget->GetSnapshot().used.decoded, 16u);
        EXPECT_EQ(texture->GetData().size(), 16u);
        EXPECT_TRUE(texture->IsStreamingPlaceholder());
        EXPECT_EQ(next->GetTextureStreamingSnapshot().stage, Stage::Uploading);
        ASSERT_TRUE(manager.CompleteModelTexturePublication(current[0], true));
        EXPECT_EQ(next->GetTextureStreamingSnapshot().stage, Stage::FullyResident);
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
    }

    TEST_F(TextureWorkBudgetValidation, SameEpochCancellationAndRestartRequireFreshRequestId)
    {
        Initialize();
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        ASSERT_TRUE(Drain());
        const auto prior = manager.GetPendingModelTexturePublicationTickets();
        ASSERT_EQ(prior.size(), 1u);
        ASSERT_EQ(manager.CancelModelTextureStreaming(model.GetId()).cancelledPendingPublications, 1u);
        model->CancelTextureStreaming();
        ASSERT_TRUE(model->RestartTextureStreamingAfterCancellation());
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        ASSERT_TRUE(Drain());
        const auto current = manager.GetPendingModelTexturePublicationTickets();
        ASSERT_EQ(current.size(), 1u);
        ASSERT_EQ(current[0].texture.Get(), prior[0].texture.Get());
        ASSERT_EQ(current[0].epoch, prior[0].epoch);
        ASSERT_NE(current[0].requestId, prior[0].requestId);
        EXPECT_FALSE(manager.CompleteModelTexturePublication(prior[0], false));
        EXPECT_FALSE(manager.CompleteModelTexturePublication(prior[0], true));
        EXPECT_EQ(manager.GetPendingModelTexturePublicationTickets(), current);
        EXPECT_EQ(model->GetTextureStreamingSnapshot().stage, Stage::Uploading);
        EXPECT_EQ(budget->GetSnapshot().used.decoded, 16u);
        EXPECT_EQ(texture->GetData().size(), 16u);
        EXPECT_TRUE(texture->IsStreamingPlaceholder());
        ASSERT_TRUE(manager.CompleteModelTexturePublication(current[0], true));
        EXPECT_EQ(model->GetTextureStreamingSnapshot().stage, Stage::FullyResident);
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
    }

    TEST_F(TextureWorkBudgetValidation, DuplicateTextureCannotDisplacePendingStorageOrQueueAnotherReload)
    {
        Initialize(128);
        budget->SetLimits({.io = 24, .decoded = 128});
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        ASSERT_TRUE(Drain());
        const auto original = manager.GetPendingModelTexturePublicationTickets();
        ASSERT_EQ(original.size(), 1u);
        const auto* data = texture->GetData().data();
        ResourceHandle<ModelResource> duplicate{new LoadedModel(402, texture, 64, 12)};
        ASSERT_TRUE(manager.BeginModelTextureStreaming(duplicate));
        ASSERT_TRUE(Drain());
        EXPECT_EQ(duplicate->GetTextureStreamingSnapshot().stage, Stage::Failed);
        EXPECT_EQ(manager.GetPendingModelTexturePublicationTickets(), original);
        EXPECT_EQ(texture->GetData().data(), data);
        EXPECT_EQ(reloads, 1u);
        EXPECT_EQ(budget->GetSnapshot().used.decoded, 16u);
        EXPECT_TRUE(manager.CompleteModelTexturePublication(original[0], true));
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
    }

    TEST_F(TextureWorkBudgetValidation, StopCancelsActiveAndPendingReplacementWithoutLeaking)
    {
        ASSERT_FALSE(JobSystem::Get().IsInitialized());
        Initialize();
        ASSERT_TRUE(JobSystem::Get().IsInitialized());
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        ASSERT_TRUE(Drain());
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 1u);
        manager.Shutdown();
        EXPECT_FALSE(JobSystem::Get().IsInitialized());
        EXPECT_TRUE(texture->IsStreamingPlaceholder());
        EXPECT_TRUE(texture->GetData().empty());
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);

        control = std::make_shared<DecodeControl>();
        control->block = true;
        Initialize();
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        ResourceHandle<ModelResource> second{new LoadedModel(402, texture, 64, 12)};
        ASSERT_TRUE(manager.BeginModelTextureStreaming(second));
        ASSERT_TRUE(Entered());
        manager.Shutdown();
        EXPECT_FALSE(JobSystem::Get().IsInitialized());
        EXPECT_EQ(second->GetTextureStreamingSnapshot().stage, Stage::Cancelled);
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
    }

    TEST_F(TextureWorkBudgetValidation, DecodeFailureSignalsRunningSiblingBeforeOwnerShutdown)
    {
        CheckSiblingFailure(false, true);
    }

    TEST_F(TextureWorkBudgetValidation, PublicationFailureSignalsRunningSiblingWithoutSharedBudget)
    {
        CheckSiblingFailure(true, false);
    }

    TEST_F(TextureWorkBudgetValidation, ShutdownSignalsRunningJobAfterModelRegistryPruning)
    {
        Initialize();
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        control->block = true;
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        ASSERT_TRUE(Entered());
        model->MarkTextureStreamingFailed("External model failure");
        manager.ProcessCompletedLoads();
        ASSERT_EQ(manager.GetModelTextureStreamingStats().activeDecodes, 1u);
        ShutdownWithWatchdog();
        EXPECT_EQ(reloads, 0u);
    }

    TEST_F(TextureWorkBudgetValidation, ShutdownDetachesUnstartedDecodeOnSaturatedExternalPool)
    {
        OccupiedExternalPool pool;
        ASSERT_TRUE(pool.Start());
        Initialize();
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        ASSERT_EQ(budget->GetSnapshot().activeLeases, 1u);
        const std::weak_ptr<DecodeControl> decoderOwner = control;
        control.reset();
        manager.Shutdown();
        EXPECT_TRUE(decoderOwner.expired());
        EXPECT_EQ(model->GetTextureStreamingSnapshot().stage, Stage::Cancelled);
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
        EXPECT_TRUE(JobSystem::Get().IsInitialized());
        // The external worker may run the skipped callback only after the
        // service and decoder were destroyed. A wait in Stop trips the fuse.
        pool.Release();
        JobSystem::Get().WaitAllPending();
        EXPECT_EQ(reloads, 0u);
    }

    TEST_F(TextureWorkBudgetValidation, CancelQueuedDecodeReleasesCreditsButPreservesCoreQueueBound)
    {
        OccupiedExternalPool pool;
        ASSERT_TRUE(pool.Start());
        Initialize();
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        ASSERT_EQ(manager.GetModelTextureStreamingStats().activeDecodes, 1u);
        const auto cancelled = manager.CancelModelTextureStreaming(model.GetId());
        EXPECT_EQ(cancelled.releasedReservedBytes, 64u);
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
        ResourceHandle<ModelResource> next{new LoadedModel(402, texture, 64, 12)};
        ASSERT_TRUE(manager.BeginModelTextureStreaming(next));
        manager.ProcessCompletedLoads();
        const auto queued = manager.GetModelTextureStreamingStats();
        EXPECT_EQ(queued.activeDecodes, 1u);
        EXPECT_EQ(queued.queuedDecodes, 1u);
        EXPECT_EQ(queued.reservedDecodedBytes, 0u);
        EXPECT_EQ(queued.cancelledDecodes, 1u);
        EXPECT_EQ(control->calls.load(), 0u);
        pool.Release();
        ASSERT_TRUE(Drain());
        EXPECT_EQ(control->calls.load(), 1u);
        EXPECT_EQ(reloads, 1u);
        const auto tickets = manager.GetPendingModelTexturePublicationTickets();
        ASSERT_EQ(tickets.size(), 1u);
        EXPECT_TRUE(manager.CompleteModelTexturePublication(tickets[0], true));
        EXPECT_EQ(next->GetTextureStreamingSnapshot().stage, Stage::FullyResident);
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
        manager.Shutdown();
        EXPECT_TRUE(JobSystem::Get().IsInitialized());
    }

    TEST_F(TextureWorkBudgetValidation, FailedDecodeAndOversizedOutputReleaseBothReservations)
    {
        Initialize();
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        control->fail = true;
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        ASSERT_TRUE(Drain());
        EXPECT_EQ(model->GetTextureStreamingSnapshot().stage, Stage::Failed);
        control->fail = false;
        ResourceHandle<ModelResource> next{new LoadedModel(402, texture, 15, 12)};
        ASSERT_TRUE(manager.BeginModelTextureStreaming(next));
        ASSERT_TRUE(Drain());
        EXPECT_EQ(next->GetTextureStreamingSnapshot().stage, Stage::Failed);
        EXPECT_EQ(manager.GetModelTextureStreamingStats().failedDecodes, 2u);
        EXPECT_EQ(manager.GetModelTextureStreamingStats().reservedDecodedBytes, 0u);
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
        EXPECT_EQ(reloads, 0u);
    }

    TEST_F(TextureWorkBudgetValidation, OwnerBindingIsOptionalAndCannotChangeFromAnotherThread)
    {
        ASSERT_TRUE(manager.SetRenderWorkBudget(budget));
        ASSERT_TRUE(manager.SetRenderWorkBudget({}));
        Initialize();
        auto other = std::async(std::launch::async, [this] { return manager.SetRenderWorkBudget(budget); });
        EXPECT_FALSE(other.get());
        ASSERT_TRUE(manager.BeginModelTextureStreaming(model));
        ASSERT_TRUE(Drain());
        EXPECT_EQ(manager.GetModelTextureStreamingStats().reservedDecodedBytes, 64u);
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
        EXPECT_FALSE(manager.SetRenderWorkBudget(budget));
        EXPECT_TRUE(manager.CompleteModelTexturePublication(texture.GetId(), false));
        EXPECT_EQ(model->GetTextureStreamingSnapshot().stage, Stage::Failed);
    }
}
