#include "Common/GpuTestUtils.h"
#include "RHI/RHIQueueSubmission.h"
#include "VulkanCommandContext.h"
#include "VulkanDevice.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
    using namespace RVX;

    enum class Failure : uint8
    {
        FourthBatch,
        FirstAfterPreviousPlan,
        CleanupCreate,
        CleanupSubmit,
        CleanupPoll,
        TimelineWaitLoss,
    };

    enum class Drain : uint8
    {
        Normal,
        QueueFallback,
        Retry,
        Loss,
    };

    struct PrefixProbe
    {
        Failure failure = Failure::FourthBatch;
        Drain drain = Drain::Normal;
        VkDevice device = VK_NULL_HANDLE;
        VkSemaphore gate = VK_NULL_HANDLE;
        VkFence cleanupHandle = VK_NULL_HANDLE;
        VkFence cleanupMarker = VK_NULL_HANDLE;
        VkResult markerAtPoll = VK_SUCCESS;
        std::array<VkFence, 4> fences{};
        std::array<VkQueue, 4> queues{};
        std::array<VkSemaphore, 3> signals{};
        std::array<VkSemaphore, 3> deferred{};
        uint32 accepted = 0;
        uint32 failures = 0;
        uint32 signalCount = 0;
        uint32 destroyCount = 0;
        uint32 duplicateDestroys = 0;
        uint32 earlyDestroys = 0;
        uint32 deviceFailures = 0;
        uint32 queueFailures = 0;
        uint32 rejectedDispatches = 0;
        uint32 idleBeforeFailure = 0;
        uint32 idleAfterLoss = 0;
        uint32 deviceIdleCalls = 0;
        bool previousMixed = false;
        bool checkingRejection = false;
        std::array<bool, 4> batchQueueDrained{};
        bool deviceDrained = false;
        bool lossReported = false;
        VkResult atFailure = VK_SUCCESS;
        VkResult waitAtFailure = VK_SUCCESS;
        VulkanDevice* backend = nullptr;
        std::array<VulkanFailureDrainSnapshot, 2> deviceDrainSamples{};
        VulkanFailureDrainSnapshot firstQueueSample;
        VulkanFailureDrainSnapshot readerSample;
        RHIDeviceRuntimeStatus readerStatus = RHIDeviceRuntimeStatus::FatalError;
        std::atomic<bool> readProgress{false};
        std::atomic<bool> progressRead{false};
        bool readWhileWaiting = false;
        uint32 destroysBeforeDrainProof = 0;
        std::atomic<bool> release{false};
        bool timedOut = false;

        bool Cleanup() const
        {
            return failure == Failure::CleanupCreate || failure == Failure::CleanupSubmit ||
                   failure == Failure::CleanupPoll;
        }

        void ObserveIdle()
        {
            if (!failures)
                ++idleBeforeFailure;
            if (lossReported)
                ++idleAfterLoss;
        }

        uint32 ExpectedBatches() const
        {
            if (failure == Failure::FirstAfterPreviousPlan)
                return previousMixed ? 4u : 1u;
            if (failure == Failure::TimelineWaitLoss)
                return 1u;
            return Cleanup() ? 4 : 3;
        }

        VkResult Fail(VkResult error = VK_ERROR_OUT_OF_HOST_MEMORY)
        {
            ++failures;
            atFailure = vkGetFenceStatus(device, fences.front());
            return error;
        }

        VkResult LastStatus() const
        {
            return vkGetFenceStatus(device, fences[ExpectedBatches() - 1]);
        }

        ~PrefixProbe()
        {
            if (cleanupMarker)
                vkDestroyFence(device, cleanupMarker, nullptr);
            for (VkFence fence : fences)
            {
                if (fence)
                    vkDestroyFence(device, fence, nullptr);
            }
            if (gate)
                vkDestroySemaphore(device, gate, nullptr);
        }

        void ReleaseGate()
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!release.load())
            {
                if (std::chrono::steady_clock::now() >= deadline)
                {
                    timedOut = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
            signal.semaphore = gate;
            signal.value = 1;
            // A failed signal would leave live submissions blocked during teardown.
            if (vkSignalSemaphore(device, &signal) != VK_SUCCESS)
                std::abort();
        }
    };

    // The dispatch is installed on one device. Only the synchronous submission
    // thread observes it. The watchdog calls the native signal function directly.
    thread_local PrefixProbe* s_probe = nullptr;

    class ScopedObservation
    {
    public:
        explicit ScopedObservation(PrefixProbe& probe)
            : m_probe(probe), m_watchdog(&PrefixProbe::ReleaseGate, &probe)
        {
            s_probe = &probe;
        }

        ~ScopedObservation()
        {
            if (m_watchdog.joinable())
                Finish();
        }

        void Finish()
        {
            s_probe = nullptr;
            m_probe.release.store(true);
            m_watchdog.join();
            // The diagnostic also remains safe when observing an unsafe
            // implementation or when a host allocation throws.
            if (vkDeviceWaitIdle(m_probe.device) != VK_SUCCESS)
                std::abort();
            for (uint32 i = 0; i < m_probe.destroyCount; ++i)
            {
                const VkSemaphore semaphore = m_probe.deferred[i];
                if (semaphore == m_probe.gate)
                    m_probe.gate = VK_NULL_HANDLE;
                vkDestroySemaphore(m_probe.device, semaphore, nullptr);
            }
        }

    private:
        PrefixProbe& m_probe;
        std::thread m_watchdog;
    };

    VKAPI_ATTR VkResult VKAPI_CALL Submit(VkQueue queue, uint32 count,
                                           const VkSubmitInfo2* infos, VkFence fence)
    {
        if (!s_probe)
            return vkQueueSubmit2(queue, count, infos, fence);
        auto& probe = *s_probe;
        if (probe.checkingRejection)
        {
            ++probe.rejectedDispatches;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
        if (probe.accepted == probe.ExpectedBatches())
            return probe.Fail();
        if (count != 1 || fence || (!probe.accepted && infos->waitSemaphoreInfoCount))
            return VK_ERROR_INITIALIZATION_FAILED;

        VkSubmitInfo2 batch = *infos;
        VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        if (!probe.accepted)
        {
            wait.semaphore = probe.gate;
            wait.value = 1;
            wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            batch.waitSemaphoreInfoCount = 1;
            batch.pWaitSemaphoreInfos = &wait;
        }
        const VkResult result = vkQueueSubmit2(queue, 1, &batch, probe.fences[probe.accepted]);
        if (result == VK_SUCCESS)
        {
            probe.queues[probe.accepted++] = queue;
            // Terminal timeline semaphores belong to the caller, not the
            // backend's list of cross-queue dependencies awaiting retirement.
            if (probe.failure == Failure::FirstAfterPreviousPlan ||
                probe.failure == Failure::TimelineWaitLoss || probe.accepted == 4)
                return result;
            for (uint32 i = 0; i < batch.signalSemaphoreInfoCount; ++i)
            {
                if (probe.signalCount == probe.signals.size())
                    std::abort();
                probe.signals[probe.signalCount++] = batch.pSignalSemaphoreInfos[i].semaphore;
            }
        }
        return result;
    }

    VKAPI_ATTR void VKAPI_CALL Destroy(VkDevice device, VkSemaphore semaphore,
                                        const VkAllocationCallbacks* allocator)
    {
        if (s_probe)
        {
            auto& probe = *s_probe;
            for (uint32 i = 0; i < probe.signalCount; ++i)
            {
                if (probe.signals[i] != semaphore)
                    continue;
                // Record the backend's intent. Never forward an unsafe release
                // to the driver, even when exercising the broken implementation.
                if (probe.LastStatus() != VK_SUCCESS)
                    ++probe.earlyDestroys;
                if (probe.backend && probe.failures)
                {
                    const auto stage = probe.backend->GetFailureDrainSnapshot().stage;
                    if (stage != VulkanFailureDrainStage::Drained &&
                        stage != VulkanFailureDrainStage::DeviceLost)
                        ++probe.destroysBeforeDrainProof;
                }
                for (uint32 j = 0; j < probe.destroyCount; ++j)
                {
                    if (probe.deferred[j] == semaphore)
                    {
                        ++probe.duplicateDestroys;
                        return;
                    }
                }
                if (probe.destroyCount == probe.deferred.size() || allocator)
                    std::abort();
                probe.deferred[probe.destroyCount++] = semaphore;
                return;
            }
        }
        vkDestroySemaphore(device, semaphore, allocator);
    }

    VKAPI_ATTR VkResult VKAPI_CALL WaitTimeline(VkDevice device, const VkSemaphoreWaitInfo* wait,
                                                 uint64 timeout)
    {
        if (!s_probe || s_probe->failure != Failure::TimelineWaitLoss)
            return vkWaitSemaphores(device, wait, timeout);
        auto& probe = *s_probe;
        probe.waitAtFailure = vkWaitSemaphores(device, wait, 0);
        return probe.Fail(VK_ERROR_DEVICE_LOST);
    }

    VKAPI_ATTR VkResult VKAPI_CALL DrainDevice(VkDevice device)
    {
        if (!s_probe)
            return vkDeviceWaitIdle(device);
        auto& probe = *s_probe;
        ++probe.deviceIdleCalls;
        probe.ObserveIdle();
        if (probe.backend && probe.deviceIdleCalls <= probe.deviceDrainSamples.size())
        {
            probe.deviceDrainSamples[probe.deviceIdleCalls - 1] =
                probe.backend->GetFailureDrainSnapshot();
        }
        if (probe.backend && probe.drain == Drain::Retry && probe.deviceIdleCalls == 1)
        {
            // The submitting thread owns the queue mutex inside this hook.
            // Bound only the test observation so a locking getter cannot make
            // the reader and the blocked native GPU work depend on each other.
            probe.readProgress.store(true, std::memory_order_release);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            while (!probe.progressRead.load(std::memory_order_acquire) &&
                   std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            probe.readWhileWaiting = probe.progressRead.load(std::memory_order_acquire);
        }
        if ((probe.drain == Drain::QueueFallback && !probe.deviceFailures) ||
            (probe.drain == Drain::Retry && probe.deviceFailures < 3))
        {
            ++probe.deviceFailures;
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        probe.release.store(true);
        const auto result = vkDeviceWaitIdle(device);
        probe.deviceDrained |= result == VK_SUCCESS;
        if (result == VK_SUCCESS && probe.drain == Drain::Loss)
        {
            probe.lossReported = true;
            return VK_ERROR_DEVICE_LOST;
        }
        return result;
    }

    VKAPI_ATTR VkResult VKAPI_CALL DrainQueue(VkQueue queue)
    {
        if (!s_probe)
            return vkQueueWaitIdle(queue);
        auto& probe = *s_probe;
        probe.ObserveIdle();
        if (probe.backend && probe.firstQueueSample.stage == VulkanFailureDrainStage::Idle)
            probe.firstQueueSample = probe.backend->GetFailureDrainSnapshot();
        if (probe.drain == Drain::Retry && probe.queueFailures < 2)
        {
            ++probe.queueFailures;
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        probe.release.store(true);
        const auto result = vkQueueWaitIdle(queue);
        if (result == VK_SUCCESS)
        {
            for (uint32 i = 0; i < probe.accepted; ++i)
                probe.batchQueueDrained[i] |= probe.queues[i] == queue;
        }
        return result;
    }

    VKAPI_ATTR VkResult VKAPI_CALL CreateFence(VkDevice device, const VkFenceCreateInfo* info,
                                               const VkAllocationCallbacks* allocator, VkFence* fence)
    {
        if (s_probe && s_probe->failure == Failure::CleanupCreate && s_probe->accepted == 4)
            return s_probe->Fail();
        return vkCreateFence(device, info, allocator, fence);
    }

    VKAPI_ATTR VkResult VKAPI_CALL SubmitCleanup(VkQueue queue, uint32 count,
                                                 const VkSubmitInfo* infos, VkFence fence)
    {
        if (s_probe && s_probe->failure == Failure::CleanupSubmit && s_probe->accepted == 4)
            return s_probe->Fail();
        if (s_probe && s_probe->failure == Failure::CleanupPoll &&
            s_probe->accepted == 4 && fence && !s_probe->cleanupHandle)
        {
            // Keep the actual in-flight marker under test ownership. Even a
            // regression destroying the backend fence on a failed poll cannot
            // destroy a fence that the driver still uses.
            s_probe->cleanupHandle = fence;
            return vkQueueSubmit(queue, count, infos, s_probe->cleanupMarker);
        }
        return vkQueueSubmit(queue, count, infos, fence);
    }

    VKAPI_ATTR VkResult VKAPI_CALL PollCleanup(VkDevice device, VkFence fence)
    {
        if (s_probe && s_probe->failure == Failure::CleanupPoll && fence &&
            fence == s_probe->cleanupHandle)
        {
            s_probe->markerAtPoll = vkGetFenceStatus(device, s_probe->cleanupMarker);
            return s_probe->Fail();
        }
        return vkGetFenceStatus(device, fence);
    }

    void RunPrefixFailure(bool mixed, Failure failure = Failure::FourthBatch,
                          Drain drain = Drain::Normal)
    {
        VulkanQueueDispatch dispatch;
        dispatch.queueSubmit2 = Submit;
        dispatch.createFence = CreateFence;
        dispatch.queueSubmit = SubmitCleanup;
        dispatch.getFenceStatus = PollCleanup;
        dispatch.deviceWaitIdle = DrainDevice;
        dispatch.queueWaitIdle = DrainQueue;
        dispatch.destroySemaphore = Destroy;
        RHIDeviceDesc desc;
        desc.enableDebugLayer = true;
        desc.allowSoftwareAdapter = Test::NativeAllowsSoftwareAdapter();
        std::unique_ptr<IRHIDevice> owner = std::make_unique<VulkanDevice>(desc, dispatch);
        auto* device = static_cast<VulkanDevice*>(owner.get());
        ASSERT_NE(device->GetDevice(), VK_NULL_HANDLE);
        RVX_GTEST_REQUIRE_GPU_DEVICE(owner, RHIBackendType::Vulkan);
        ASSERT_TRUE(owner->GetCapabilities().supportsQueueSubmissionPlan);
        const auto diagnostics = device->GetNativeValidationDiagnostics();
        ::testing::Test::RecordProperty("validationLayer", diagnostics.enabled ? 1 : 0);
        if (diagnostics.enabled)
            ASSERT_TRUE(diagnostics.available && diagnostics.readComplete);
        const bool independent = mixed &&
            (device->GetGraphicsQueue() != device->GetTransferQueue() ||
             device->GetGraphicsQueue() != device->GetComputeQueue());
        ::testing::Test::RecordProperty("independentQueues", independent ? 1 : 0);

        PrefixProbe probe;
        probe.failure = failure;
        probe.drain = drain;
        probe.backend = device;
        const auto before = device->GetFailureDrainSnapshot();
        EXPECT_EQ(before.stage, VulkanFailureDrainStage::Idle);
        EXPECT_EQ(before.attempts, 0u);
        const bool previous = failure == Failure::FirstAfterPreviousPlan;
        probe.previousMixed = previous && independent;
        const bool directCleanup = probe.Cleanup() && !independent;
        ::testing::Test::RecordProperty("directCleanup", directCleanup ? 1 : 0);
        probe.device = device->GetDevice();
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        info.pNext = &type;
        ASSERT_EQ(vkCreateSemaphore(probe.device, &info, nullptr, &probe.gate), VK_SUCCESS);
        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        for (auto& fence : probe.fences)
            ASSERT_EQ(vkCreateFence(probe.device, &fenceInfo, nullptr, &fence), VK_SUCCESS);
        if (failure == Failure::CleanupPoll)
            ASSERT_EQ(vkCreateFence(probe.device, &fenceInfo, nullptr, &probe.cleanupMarker), VK_SUCCESS);

        auto completion = owner->CreateFence(0);
        ASSERT_TRUE(completion);
        using Queue = RHICommandQueueType;
        constexpr std::array RVX_QUEUES{Queue::Copy, Queue::Compute, Queue::Graphics, Queue::Graphics};
        std::array<RHICommandContextRef, RVX_QUEUES.size()> contexts;
        RHIQueueSubmissionPlan plan;
        for (uint32 i = 0; i < contexts.size(); ++i)
        {
            RHIQueueSubmissionBatch batch;
            batch.queueType = mixed ? RVX_QUEUES[i] : Queue::Graphics;
            contexts[i] = owner->CreateCommandContext(batch.queueType);
            ASSERT_TRUE(contexts[i]);
            contexts[i]->Begin();
            contexts[i]->End();
            batch.contexts.push_back(contexts[i].Get());
            if (i)
                batch.prerequisiteBatchIndices.push_back(i - 1);
            plan.batches.push_back(std::move(batch));
        }
        plan.terminalGraphicsBatchIndex = 3;
        ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(plan));

        auto previousFence = owner->CreateFence(0);
        auto extraContext = owner->CreateCommandContext(Queue::Graphics);
        ASSERT_TRUE(previousFence && extraContext);
        extraContext->Begin();
        extraContext->End();
        RHIQueueSubmissionPlan extraPlan;
        extraPlan.batches.emplace_back();
        extraPlan.batches.front().queueType = Queue::Graphics;
        extraPlan.batches.front().contexts.push_back(extraContext.Get());
        extraPlan.terminalGraphicsBatchIndex = 0;
        ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(extraPlan));

        std::jthread progressReader;
        if (drain == Drain::Retry)
        {
            progressReader = std::jthread([&probe, device](std::stop_token stop)
            {
                while (!probe.readProgress.load(std::memory_order_acquire))
                {
                    if (stop.stop_requested())
                        return;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                probe.readerSample = device->GetFailureDrainSnapshot();
                probe.readerStatus = device->QueryRuntimeStatus();
                probe.progressRead.store(true, std::memory_order_release);
            });
        }
        ScopedObservation observation(probe);
        const auto previousValue = previous
            ? owner->SubmitQueuePlan(probe.previousMixed ? plan : extraPlan, previousFence.Get())
            : 0;
        const auto previousOnReturn = previous ? probe.LastStatus() : VK_SUCCESS;
        const auto submitted = owner->SubmitQueuePlan(
            probe.previousMixed ? extraPlan : plan, completion.Get());
        if (directCleanup)
        {
            // Aliased queues produce no internal semaphore. Exercise the same
            // retirement path with the gate actually waited on by batch zero.
            probe.signals[probe.signalCount++] = probe.gate;
            std::lock_guard lock(device->GetGraphicsQueueMutex());
            device->EnqueueDeferredSemaphoreDestroy({probe.gate}, device->GetGraphicsQueue());
        }
        if (failure == Failure::CleanupPoll)
            owner->BeginFrame();
        const auto onReturn = probe.LastStatus();
        const auto markerOnReturn = probe.cleanupMarker
            ? vkGetFenceStatus(probe.device, probe.cleanupMarker) : VK_SUCCESS;
        const auto completed = completion->GetCompletedValue();
        probe.checkingRejection = true;
        const auto rejected = owner->SubmitQueuePlan(
            previous && !probe.previousMixed ? plan : extraPlan, completion.Get());
        if (drain == Drain::Loss)
            owner->WaitIdle();
        observation.Finish();
        if (progressReader.joinable())
        {
            progressReader.request_stop();
            progressReader.join();
        }
        // Direct retirement transfers the gate to the device even if a broken
        // poll leaves the record queued until device teardown.
        if (directCleanup)
            probe.gate = VK_NULL_HANDLE;
        if (previous)
        {
            EXPECT_GT(previousValue, 0u);
            EXPECT_EQ(previousOnReturn, VK_NOT_READY);
            EXPECT_EQ(previousFence->GetCompletedValue(), previousValue);
        }
        EXPECT_EQ(completion->GetCompletedValue(), submitted);
        extraContext.Reset();
        previousFence.Reset();
        for (auto& context : contexts)
            context.Reset();
        completion.Reset();

        EXPECT_FALSE(probe.timedOut);
        EXPECT_EQ(probe.idleBeforeFailure, 0u);
        EXPECT_EQ(probe.idleAfterLoss, 0u);
        if (failure == Failure::CleanupPoll)
        {
            EXPECT_EQ(probe.markerAtPoll, VK_NOT_READY);
            EXPECT_EQ(markerOnReturn, VK_SUCCESS);
        }
        EXPECT_EQ(probe.accepted, probe.ExpectedBatches());
        EXPECT_EQ(probe.failures, 1u);
        EXPECT_EQ(probe.atFailure, VK_NOT_READY);
        bool observedIndependent = false;
        for (uint32 i = 1; i < probe.accepted; ++i)
            observedIndependent |= probe.queues[i] != probe.queues[0];
        EXPECT_EQ(observedIndependent, independent);
        ::testing::Test::RecordProperty("acceptedQueuesDiffer", observedIndependent ? 1 : 0);
        if (!previous)
            EXPECT_EQ(probe.signalCount > 0, independent || directCleanup);
        EXPECT_EQ(probe.earlyDestroys, 0u);
        EXPECT_EQ(probe.destroysBeforeDrainProof, 0u);
        EXPECT_EQ(probe.duplicateDestroys, 0u);
        EXPECT_EQ(probe.destroyCount, probe.signalCount);
        EXPECT_EQ(onReturn, VK_SUCCESS);
        EXPECT_EQ(completed, submitted);
        EXPECT_EQ(submitted != 0, probe.Cleanup());
        EXPECT_EQ(rejected, 0u);
        EXPECT_EQ(probe.rejectedDispatches, 0u);
        if (drain == Drain::QueueFallback)
        {
            EXPECT_GT(probe.deviceFailures, 0u);
            EXPECT_NE(std::find(probe.batchQueueDrained.begin(), probe.batchQueueDrained.end(), true),
                      probe.batchQueueDrained.end());
        }
        using Stage = VulkanFailureDrainStage;
        const auto drainSnapshot = device->GetFailureDrainSnapshot();
        const auto firstOperation = failure == Failure::CleanupPoll
            ? RHIDeviceFaultOperation::FencePoll : RHIDeviceFaultOperation::CommandSubmission;
        EXPECT_EQ(probe.deviceDrainSamples[0].stage, Stage::DeviceIdle);
        EXPECT_EQ(probe.deviceDrainSamples[0].attempts, 1u);
        EXPECT_EQ(probe.deviceDrainSamples[0].firstFailure, VK_ERROR_OUT_OF_HOST_MEMORY);
        EXPECT_EQ(probe.deviceDrainSamples[0].firstOperation, firstOperation);
        EXPECT_EQ(probe.deviceDrainSamples[0].lastWaitFailure, VK_SUCCESS);
        EXPECT_EQ(drainSnapshot.stage, drain == Drain::Loss ? Stage::DeviceLost : Stage::Drained);
        EXPECT_EQ(drainSnapshot.attempts, probe.deviceIdleCalls);
        EXPECT_EQ(drainSnapshot.firstFailure, VK_ERROR_OUT_OF_HOST_MEMORY);
        EXPECT_EQ(drainSnapshot.firstOperation, firstOperation);
        EXPECT_EQ(drainSnapshot.lastWaitFailure, drain == Drain::Loss ? VK_ERROR_DEVICE_LOST :
            drain == Drain::Normal ? VK_SUCCESS : VK_ERROR_OUT_OF_DEVICE_MEMORY);
        if (drain == Drain::QueueFallback || drain == Drain::Retry)
        {
            EXPECT_EQ(probe.firstQueueSample.stage, Stage::QueueIdle);
            EXPECT_EQ(probe.firstQueueSample.attempts, 1u);
            EXPECT_EQ(probe.firstQueueSample.lastWaitFailure, VK_ERROR_OUT_OF_DEVICE_MEMORY);
        }
        if (drain == Drain::Retry)
        {
            EXPECT_GE(probe.deviceFailures, 2u);
            EXPECT_GE(probe.queueFailures, 2u);
            EXPECT_TRUE(probe.readWhileWaiting);
            EXPECT_EQ(probe.readerSample.stage, Stage::DeviceIdle);
            EXPECT_EQ(probe.readerSample.attempts, 1u);
            EXPECT_EQ(probe.readerSample.firstFailure, VK_ERROR_OUT_OF_HOST_MEMORY);
            EXPECT_EQ(probe.readerSample.firstOperation, firstOperation);
            EXPECT_EQ(probe.readerStatus, RHIDeviceRuntimeStatus::Ready);
            EXPECT_EQ(probe.deviceDrainSamples[1].stage, Stage::DeviceIdle);
            EXPECT_EQ(probe.deviceDrainSamples[1].attempts, 2u);
            EXPECT_EQ(probe.deviceDrainSamples[1].lastWaitFailure, VK_ERROR_INITIALIZATION_FAILED);
        }
        if (drain == Drain::Loss)
            EXPECT_TRUE(probe.lossReported);
        if (!probe.deviceDrained)
        {
            for (uint32 i = 0; i < probe.accepted; ++i)
                EXPECT_TRUE(probe.batchQueueDrained[i]) << "Undrained batch queue " << i;
        }
        const auto fault = owner->GetLastDeviceFault();
        EXPECT_EQ(fault.status, RHIDeviceRuntimeStatus::FatalError);
        EXPECT_EQ(fault.operation, failure == Failure::CleanupPoll
            ? RHIDeviceFaultOperation::FencePoll : RHIDeviceFaultOperation::CommandSubmission);
        EXPECT_EQ(fault.message.find("device lost during failure drain") != std::string::npos,
                  drain == Drain::Loss);
        EXPECT_EQ(fault.nativeError, static_cast<uint32>(VK_ERROR_OUT_OF_HOST_MEMORY));
        EXPECT_EQ(fault.sequence, 1u);
        if (diagnostics.enabled)
        {
            const auto after = device->GetNativeValidationDiagnostics();
            EXPECT_TRUE(after.readComplete);
            EXPECT_EQ(after.errorCount, 0u);
            EXPECT_EQ(after.warningCount, 0u);
        }
    }
}

TEST(VulkanQueueFailureValidation, F3GraphicsPrefixCompletesBeforeFailureReturns)
{
    RunPrefixFailure(false);
}

TEST(VulkanQueueFailureValidation, F3MixedPrefixCompletesBeforeFailureReturns)
{
    RunPrefixFailure(true);
}

TEST(VulkanQueueFailureValidation, F3FirstBatchFailureDrainsPreviousPlan)
{
    RunPrefixFailure(true, Failure::FirstAfterPreviousPlan);
}

TEST(VulkanQueueFailureValidation, F3DeviceWaitFailureDrainsPhysicalQueues)
{
    RunPrefixFailure(true, Failure::FourthBatch, Drain::QueueFallback);
}

TEST(VulkanQueueFailureValidation, F3RepeatedWaitErrorsCannotRetireLiveWork)
{
    RunPrefixFailure(true, Failure::FourthBatch, Drain::Retry);
}

TEST(VulkanQueueFailureValidation, F3LossDuringDrainPreservesSubmissionFault)
{
    RunPrefixFailure(true, Failure::FourthBatch, Drain::Loss);
}

TEST(VulkanQueueFailureValidation, F3CleanupFenceCreationFailurePreservesCompletion)
{
    RunPrefixFailure(true, Failure::CleanupCreate);
}

TEST(VulkanQueueFailureValidation, F3CleanupFenceSubmissionFailurePreservesCompletion)
{
    RunPrefixFailure(true, Failure::CleanupSubmit);
}

TEST(VulkanQueueFailureValidation, F3CleanupFencePollFailureDrainsSubmittedPlan)
{
    RunPrefixFailure(true, Failure::CleanupPoll);
}

TEST(VulkanQueueFailureValidation, F3GraphicsFirstBatchFailureDrainsPreviousPlan)
{
    RunPrefixFailure(false, Failure::FirstAfterPreviousPlan);
}

TEST(VulkanQueueFailureValidation, F3GraphicsDeviceWaitFailureDrainsPhysicalQueues)
{
    RunPrefixFailure(false, Failure::FourthBatch, Drain::QueueFallback);
}

TEST(VulkanQueueFailureValidation, F3GraphicsRepeatedWaitErrorsCannotRetireLiveWork)
{
    RunPrefixFailure(false, Failure::FourthBatch, Drain::Retry);
}

TEST(VulkanQueueFailureValidation, F3GraphicsLossDuringDrainPreservesSubmissionFault)
{
    RunPrefixFailure(false, Failure::FourthBatch, Drain::Loss);
}

TEST(VulkanQueueFailureValidation, F3GraphicsCleanupFenceCreationFailurePreservesCompletion)
{
    RunPrefixFailure(false, Failure::CleanupCreate);
}

TEST(VulkanQueueFailureValidation, F3GraphicsCleanupFenceSubmissionFailurePreservesCompletion)
{
    RunPrefixFailure(false, Failure::CleanupSubmit);
}

TEST(VulkanQueueFailureValidation, F3GraphicsCleanupFencePollFailureDrainsSubmittedPlan)
{
    RunPrefixFailure(false, Failure::CleanupPoll);
}

TEST(VulkanQueueFailureValidation, TimelineWaitLossSettlesPendingNativeWorkBeforeReturning)
{
    using namespace RVX;
    VulkanQueueDispatch dispatch;
    dispatch.queueSubmit2 = Submit;
    dispatch.waitSemaphores = WaitTimeline;
    dispatch.deviceWaitIdle = DrainDevice;
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    desc.allowSoftwareAdapter = ::RVX::Test::NativeAllowsSoftwareAdapter();
    std::unique_ptr<IRHIDevice> owner = std::make_unique<VulkanDevice>(desc, dispatch);
    auto* device = static_cast<VulkanDevice*>(owner.get());
    ASSERT_NE(device->GetDevice(), VK_NULL_HANDLE);
    RVX_GTEST_REQUIRE_GPU_DEVICE(owner, RHIBackendType::Vulkan);
    ASSERT_TRUE(owner->GetCapabilities().supportsQueueSubmissionPlan);
    const auto validation = device->GetNativeValidationDiagnostics();
    ::testing::Test::RecordProperty("validationLayer", validation.enabled ? 1 : 0);
    if (validation.enabled)
        ASSERT_TRUE(validation.available && validation.readComplete);

    PrefixProbe probe;
    probe.failure = Failure::TimelineWaitLoss;
    probe.device = device->GetDevice();
    probe.backend = device;
    VkSemaphoreTypeCreateInfo timeline{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    timeline.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo gateInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    gateInfo.pNext = &timeline;
    ASSERT_EQ(vkCreateSemaphore(probe.device, &gateInfo, nullptr, &probe.gate), VK_SUCCESS);
    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    ASSERT_EQ(vkCreateFence(probe.device, &fenceInfo, nullptr, &probe.fences.front()), VK_SUCCESS);

    auto context = owner->CreateCommandContext(RHICommandQueueType::Graphics);
    auto completion = owner->CreateFence(0);
    ASSERT_TRUE(context && completion);
    context->Begin();
    context->End();
    RHIQueueSubmissionPlan plan;
    auto& batch = plan.batches.emplace_back();
    batch.queueType = RHICommandQueueType::Graphics;
    batch.contexts.push_back(context.Get());
    plan.terminalGraphicsBatchIndex = 0;
    ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(plan));

    ScopedObservation observation(probe);
    const auto submitted = owner->SubmitQueuePlan(plan, completion.Get());
    ASSERT_GT(submitted, 0u);
    owner->WaitForFence(completion.Get(), submitted);
    const auto nativeFenceOnReturn = vkGetFenceStatus(probe.device, probe.fences.front());
    const auto firstFault = owner->GetLastDeviceFault();

    // Observe the first call before teardown supplies any additional idle proof.
    EXPECT_EQ(probe.waitAtFailure, VK_TIMEOUT);
    EXPECT_EQ(probe.atFailure, VK_NOT_READY);
    EXPECT_TRUE(probe.deviceDrained);
    EXPECT_EQ(nativeFenceOnReturn, VK_SUCCESS);
    EXPECT_EQ(probe.deviceIdleCalls, 1u);
    EXPECT_EQ(probe.idleBeforeFailure, 0u);
    EXPECT_EQ(firstFault.status, RHIDeviceRuntimeStatus::DeviceLost);
    EXPECT_EQ(firstFault.operation, RHIDeviceFaultOperation::FenceWait);
    EXPECT_EQ(firstFault.nativeError, static_cast<uint32>(VK_ERROR_DEVICE_LOST));
    EXPECT_EQ(firstFault.sequence, 1u);
    EXPECT_EQ(probe.deviceDrainSamples[0].stage, VulkanFailureDrainStage::DeviceIdle);
    EXPECT_EQ(probe.deviceDrainSamples[0].firstFailure, VK_ERROR_DEVICE_LOST);
    EXPECT_EQ(probe.deviceDrainSamples[0].firstOperation, RHIDeviceFaultOperation::FenceWait);
    const auto drainSnapshot = device->GetFailureDrainSnapshot();
    EXPECT_EQ(drainSnapshot.stage, VulkanFailureDrainStage::Drained);
    EXPECT_EQ(drainSnapshot.attempts, 1u);
    EXPECT_EQ(drainSnapshot.firstFailure, VK_ERROR_DEVICE_LOST);
    EXPECT_EQ(drainSnapshot.lastWaitFailure, VK_SUCCESS);

    probe.checkingRejection = true;
    EXPECT_EQ(owner->SubmitQueuePlan(plan, completion.Get()), 0u);
    EXPECT_EQ(probe.rejectedDispatches, 0u);
    owner->WaitIdle();
    EXPECT_EQ(probe.deviceIdleCalls, 1u);
    const auto afterIdle = owner->GetLastDeviceFault();
    EXPECT_EQ(afterIdle.status, firstFault.status);
    EXPECT_EQ(afterIdle.operation, firstFault.operation);
    EXPECT_EQ(afterIdle.nativeError, firstFault.nativeError);
    EXPECT_EQ(afterIdle.sequence, firstFault.sequence);
    EXPECT_EQ(afterIdle.message, firstFault.message);

    observation.Finish();
    EXPECT_FALSE(probe.timedOut);
    context.Reset();
    completion.Reset();
    if (validation.enabled)
    {
        const auto after = device->GetNativeValidationDiagnostics();
        EXPECT_TRUE(after.readComplete);
        EXPECT_EQ(after.errorCount, 0u);
        EXPECT_EQ(after.warningCount, 0u);
    }
}

namespace
{
    using namespace RVX;

    enum class SegmentPath : uint8
    {
        Single,
        Contexts,
        QueuePlan,
    };

    enum class SegmentFailure : uint8
    {
        None,
        Submit,
        Wait,
    };

    struct SegmentSubmit
    {
        VkQueue queue = VK_NULL_HANDLE;
        VkFence frameFence = VK_NULL_HANDLE;
        bool submit2 = false;
        uint32 count = 0;
        std::vector<VkCommandBuffer> buffers;
        std::vector<VkSemaphore> waits;
        std::vector<VkSemaphore> signals;
    };

    struct SegmentWait
    {
        VkQueue queue = VK_NULL_HANDLE;
        std::size_t submitCount = 0;
        VkResult result = VK_SUCCESS;
    };

    struct SegmentProbe
    {
        SegmentFailure failure = SegmentFailure::None;
        VkCommandBuffer failingBuffer = VK_NULL_HANDLE;
        bool injectedFailure = false;
        uint32 failureDrainCalls = 0;
        VkResult failureDrainResult = VK_NOT_READY;
        std::size_t submitsAtFailureDrain = 0;
        std::size_t waitsAtFailureDrain = 0;
        std::vector<SegmentSubmit> submits;
        std::vector<SegmentWait> waits;

        bool ShouldFail(SegmentFailure operation) const
        {
            if (injectedFailure || failure != operation || submits.empty() ||
                failingBuffer == VK_NULL_HANDLE)
            {
                return false;
            }
            const auto& buffers = submits.back().buffers;
            return std::find(buffers.begin(), buffers.end(), failingBuffer) != buffers.end();
        }

        VkResult Fail()
        {
            injectedFailure = true;
            return VK_ERROR_OUT_OF_HOST_MEMORY;
        }
    };

    thread_local SegmentProbe* s_segmentProbe = nullptr;

    class ScopedSegmentProbe
    {
    public:
        ScopedSegmentProbe(VkDevice device, SegmentProbe& probe) : m_device(device)
        {
            s_segmentProbe = &probe;
        }

        ~ScopedSegmentProbe()
        {
            s_segmentProbe = nullptr;
            // Only recover from an early assertion that prevented proof of retirement.
            if (!m_nativeWorkRetired && vkDeviceWaitIdle(m_device) != VK_SUCCESS)
                std::abort();
        }

        void ConfirmNativeRetirement() { m_nativeWorkRetired = true; }

    private:
        VkDevice m_device;
        bool m_nativeWorkRetired = false;
    };

    VKAPI_ATTR VkResult VKAPI_CALL ObserveSegmentSubmit(
        VkQueue queue, uint32 count, const VkSubmitInfo* infos, VkFence fence)
    {
        if (s_segmentProbe)
        {
            auto& observed = s_segmentProbe->submits.emplace_back();
            observed.queue = queue;
            observed.frameFence = fence;
            observed.count = count;
            for (uint32 i = 0; i < count; ++i)
            {
                const auto& info = infos[i];
                for (uint32 j = 0; j < info.commandBufferCount; ++j)
                    observed.buffers.push_back(info.pCommandBuffers[j]);
                for (uint32 j = 0; j < info.waitSemaphoreCount; ++j)
                    observed.waits.push_back(info.pWaitSemaphores[j]);
                for (uint32 j = 0; j < info.signalSemaphoreCount; ++j)
                    observed.signals.push_back(info.pSignalSemaphores[j]);
            }
            if (s_segmentProbe->ShouldFail(SegmentFailure::Submit))
                return s_segmentProbe->Fail();
        }
        return vkQueueSubmit(queue, count, infos, fence);
    }

    VKAPI_ATTR VkResult VKAPI_CALL ObserveSegmentSubmit2(
        VkQueue queue, uint32 count, const VkSubmitInfo2* infos, VkFence fence)
    {
        if (s_segmentProbe)
        {
            auto& observed = s_segmentProbe->submits.emplace_back();
            observed.queue = queue;
            observed.frameFence = fence;
            observed.submit2 = true;
            observed.count = count;
            for (uint32 i = 0; i < count; ++i)
            {
                const auto& info = infos[i];
                for (uint32 j = 0; j < info.commandBufferInfoCount; ++j)
                    observed.buffers.push_back(info.pCommandBufferInfos[j].commandBuffer);
                for (uint32 j = 0; j < info.waitSemaphoreInfoCount; ++j)
                    observed.waits.push_back(info.pWaitSemaphoreInfos[j].semaphore);
                for (uint32 j = 0; j < info.signalSemaphoreInfoCount; ++j)
                    observed.signals.push_back(info.pSignalSemaphoreInfos[j].semaphore);
            }
            if (s_segmentProbe->ShouldFail(SegmentFailure::Submit))
                return s_segmentProbe->Fail();
        }
        return vkQueueSubmit2(queue, count, infos, fence);
    }

    VKAPI_ATTR VkResult VKAPI_CALL ObserveSegmentWait(VkQueue queue)
    {
        auto* probe = s_segmentProbe;
        const auto result = probe && probe->ShouldFail(SegmentFailure::Wait)
            ? probe->Fail() : vkQueueWaitIdle(queue);
        if (probe)
            probe->waits.push_back({queue, probe->submits.size(), result});
        return result;
    }

    VKAPI_ATTR VkResult VKAPI_CALL ObserveSegmentDeviceWait(VkDevice device)
    {
        const auto result = vkDeviceWaitIdle(device);
        auto* probe = s_segmentProbe;
        if (probe && probe->injectedFailure)
        {
            ++probe->failureDrainCalls;
            probe->failureDrainResult = result;
            probe->submitsAtFailureDrain = probe->submits.size();
            probe->waitsAtFailureDrain = probe->waits.size();
        }
        return result;
    }

    VkCommandBuffer NativeBuffer(RHICommandContext* context)
    {
        return static_cast<VulkanCommandContext*>(context)->GetCommandBuffer();
    }

    void RunSubmissionSegments(SegmentPath path, SegmentFailure failure = SegmentFailure::None)
    {
        VulkanQueueDispatch dispatch;
        dispatch.queueSubmit = ObserveSegmentSubmit;
        dispatch.queueSubmit2 = ObserveSegmentSubmit2;
        dispatch.queueWaitIdle = ObserveSegmentWait;
        dispatch.deviceWaitIdle = ObserveSegmentDeviceWait;
        RHIDeviceDesc desc;
        desc.enableDebugLayer = true;
        desc.allowSoftwareAdapter = Test::NativeAllowsSoftwareAdapter();
        auto device = std::make_unique<VulkanDevice>(desc, dispatch);
        ASSERT_NE(device->GetDevice(), VK_NULL_HANDLE);
        RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Vulkan);
        const auto diagnostics = device->GetNativeValidationDiagnostics();
        ::testing::Test::RecordProperty("validationLayer", diagnostics.enabled ? 1 : 0);
        ASSERT_TRUE(diagnostics.available && diagnostics.enabled && diagnostics.readComplete);
        const bool independentPredecessor =
            path == SegmentPath::QueuePlan && device->GetComputeQueue() != device->GetGraphicsQueue();
        ::testing::Test::RecordProperty("independentPredecessor", independentPredecessor ? 1 : 0);

        using Queue = RHICommandQueueType;
        auto segmented = device->CreateCommandContext(Queue::Graphics);
        auto completion = device->CreateFence(0);
        ASSERT_TRUE(segmented && completion);
        const auto timeline = static_cast<VulkanFence*>(completion.Get())->GetSemaphore();
        RHICommandContextRef prefix;
        RHICommandContextRef suffix;
        if (path != SegmentPath::Single)
        {
            const auto prefixQueue = path == SegmentPath::QueuePlan ? Queue::Compute : Queue::Graphics;
            prefix = device->CreateCommandContext(prefixQueue);
            ASSERT_TRUE(prefix);
            prefix->Begin();
            prefix->End();
        }
        if (path == SegmentPath::Contexts)
        {
            suffix = device->CreateCommandContext(Queue::Graphics);
            ASSERT_TRUE(suffix);
            suffix->Begin();
            suffix->End();
        }

        SegmentProbe probe;
        probe.failure = failure;
        const auto nativeDevice = device->GetDevice();
        const auto graphicsQueue = device->GetGraphicsQueue();
        ScopedSegmentProbe observation(nativeDevice, probe);
        device->BeginFrame();
        const auto frameFence = device->GetArmedFrameFenceForSubmission();
        ASSERT_NE(frameFence, VK_NULL_HANDLE);
        ASSERT_EQ(vkGetFenceStatus(nativeDevice, frameFence), VK_NOT_READY);

        EXPECT_FALSE(segmented->TryFinishSubmissionSegment());
        segmented->Begin();
        const auto first = NativeBuffer(segmented.Get());
        ASSERT_NE(first, VK_NULL_HANDLE);
        vkCmdSetLineWidth(first, 1.0f);
        ASSERT_TRUE(segmented->TryFinishSubmissionSegment());
        const auto second = NativeBuffer(segmented.Get());
        ASSERT_NE(second, VK_NULL_HANDLE);
        vkCmdSetLineWidth(second, 1.0f);
        ASSERT_TRUE(segmented->TryFinishSubmissionSegment());
        const auto tail = NativeBuffer(segmented.Get());
        ASSERT_NE(tail, VK_NULL_HANDLE);
        EXPECT_NE(first, second);
        EXPECT_NE(first, tail);
        EXPECT_NE(second, tail);
        segmented->End();
        EXPECT_FALSE(segmented->TryFinishSubmissionSegment());
        EXPECT_TRUE(probe.submits.empty());
        EXPECT_TRUE(probe.waits.empty());
        EXPECT_EQ(vkGetFenceStatus(nativeDevice, frameFence), VK_NOT_READY);
        EXPECT_EQ(completion->GetCompletedValue(), 0u);

        probe.failingBuffer = second;
        const auto submit = [&]() -> uint64 {
            if (path == SegmentPath::Single)
                return device->SubmitCommandContext(segmented.Get(), completion.Get());
            if (path == SegmentPath::Contexts)
            {
                const std::array contexts{prefix.Get(), segmented.Get(), suffix.Get()};
                return device->SubmitCommandContexts(contexts, completion.Get());
            }
            RHIQueueSubmissionPlan plan;
            plan.batches.push_back({Queue::Compute, {prefix.Get()}, {}});
            plan.batches.push_back({Queue::Graphics, {segmented.Get()}, {0}});
            plan.terminalGraphicsBatchIndex = 1;
            EXPECT_TRUE(ValidateRHIQueueSubmissionPlan(plan));
            return device->SubmitQueuePlan(plan, completion.Get());
        };
        const uint64 submitted = submit();
        if (failure != SegmentFailure::None)
        {
            // This dispatch observation must already exist when the RHI returns
            // ownership of the recorded contexts to the caller.
            ASSERT_TRUE(probe.injectedFailure);
            ASSERT_EQ(probe.failureDrainCalls, 1u);
            ASSERT_EQ(probe.failureDrainResult, VK_SUCCESS);
            ASSERT_EQ(probe.submitsAtFailureDrain, probe.submits.size());
            ASSERT_EQ(probe.waitsAtFailureDrain, probe.waits.size());
        }
        const auto findSubmission = [&](VkCommandBuffer buffer) {
            return std::find_if(probe.submits.begin(), probe.submits.end(),
                [buffer](const SegmentSubmit& submission) {
                    return std::find(submission.buffers.begin(), submission.buffers.end(), buffer) !=
                           submission.buffers.end();
                });
        };
        const auto firstSubmit = findSubmission(first);
        const auto secondSubmit = findSubmission(second);
        const auto tailSubmit = findSubmission(tail);
        ASSERT_NE(firstSubmit, probe.submits.end());
        ASSERT_NE(secondSubmit, probe.submits.end());
        EXPECT_LT(firstSubmit, secondSubmit);
        ASSERT_FALSE(probe.waits.empty());
        EXPECT_EQ(probe.waits[0].queue, graphicsQueue);
        EXPECT_EQ(probe.waits[0].submitCount,
                  static_cast<std::size_t>(firstSubmit - probe.submits.begin()) + 1);
        EXPECT_EQ(probe.waits[0].result, VK_SUCCESS);

        if (failure == SegmentFailure::None)
        {
            constexpr uint64 RVX_FENCE_WAIT_NS = 10'000'000'000ull;
            ASSERT_NE(submitted, 0u);
            ASSERT_EQ(vkWaitForFences(nativeDevice, 1, &frameFence, VK_TRUE, RVX_FENCE_WAIT_NS),
                      VK_SUCCESS);
            ASSERT_NE(tailSubmit, probe.submits.end());
            EXPECT_LT(secondSubmit, tailSubmit);
            ASSERT_EQ(probe.waits.size(), 2u);
            EXPECT_EQ(probe.waits[1].queue, graphicsQueue);
            EXPECT_EQ(probe.waits[1].submitCount,
                      static_cast<std::size_t>(secondSubmit - probe.submits.begin()) + 1);
            EXPECT_EQ(probe.waits[1].result, VK_SUCCESS);
            EXPECT_EQ(completion->GetCompletedValue(), submitted);
            EXPECT_EQ(device->GetArmedFrameFenceForSubmission(), VK_NULL_HANDLE);

            std::vector<VkCommandBuffer> buffers;
            const SegmentSubmit* terminalSubmit = nullptr;
            uint32 retirementSubmits = 0;
            for (const auto& submission : probe.submits)
            {
                EXPECT_EQ(submission.count, 1u);
                if (submission.buffers.empty())
                {
                    // A cross-queue dependency has its own deferred-semaphore retirement fence.
                    ++retirementSubmits;
                    EXPECT_FALSE(submission.submit2);
                    EXPECT_TRUE(submission.waits.empty());
                    EXPECT_TRUE(submission.signals.empty());
                    EXPECT_NE(submission.frameFence, VK_NULL_HANDLE);
                    EXPECT_NE(submission.frameFence, frameFence);
                    EXPECT_EQ(submission.queue, graphicsQueue);
                    continue;
                }
                EXPECT_EQ(submission.submit2, path == SegmentPath::QueuePlan);
                buffers.insert(buffers.end(), submission.buffers.begin(), submission.buffers.end());
                terminalSubmit = &submission;
            }
            EXPECT_EQ(retirementSubmits, independentPredecessor ? 1u : 0u);
            ASSERT_NE(terminalSubmit, nullptr);
            std::vector<VkCommandBuffer> expected{first, second, tail};
            if (prefix)
                expected.insert(expected.begin(), NativeBuffer(prefix.Get()));
            if (suffix)
                expected.push_back(NativeBuffer(suffix.Get()));
            EXPECT_EQ(buffers, expected);
            if (independentPredecessor)
            {
                const auto& predecessor = probe.submits.front();
                ASSERT_EQ(predecessor.signals.size(), 1u);
                EXPECT_EQ(firstSubmit->waits, predecessor.signals);
                EXPECT_EQ(predecessor.queue, device->GetComputeQueue());
            }
            else
            {
                EXPECT_TRUE(firstSubmit->waits.empty());
            }
            EXPECT_TRUE(secondSubmit->waits.empty());
            EXPECT_TRUE(tailSubmit->waits.empty());
            EXPECT_TRUE(firstSubmit->signals.empty());
            EXPECT_TRUE(secondSubmit->signals.empty());
            for (const auto& submission : probe.submits)
            {
                if (&submission == terminalSubmit || submission.buffers.empty())
                    continue;
                EXPECT_EQ(submission.frameFence, VK_NULL_HANDLE);
                EXPECT_EQ(std::find(submission.signals.begin(), submission.signals.end(), timeline),
                          submission.signals.end());
            }
            EXPECT_EQ(terminalSubmit->frameFence, frameFence);
            EXPECT_EQ(terminalSubmit->signals, std::vector<VkSemaphore>{timeline});
            const auto count = probe.submits.size();
            device->EndFrame();
            EXPECT_EQ(probe.submits.size(), count);

            probe.submits.clear();
            probe.waits.clear();
            segmented->Reset();
            segmented->Begin();
            const auto reused = NativeBuffer(segmented.Get());
            ASSERT_NE(reused, VK_NULL_HANDLE);
            vkCmdSetLineWidth(reused, 1.0f);
            segmented->End();
            device->BeginFrame();
            const auto reusedFrameFence = device->GetArmedFrameFenceForSubmission();
            ASSERT_NE(reusedFrameFence, VK_NULL_HANDLE);
            const auto reusedValue = device->SubmitCommandContext(segmented.Get(), completion.Get());
            ASSERT_GT(reusedValue, submitted);
            ASSERT_EQ(vkWaitForFences(nativeDevice, 1, &reusedFrameFence, VK_TRUE, RVX_FENCE_WAIT_NS),
                      VK_SUCCESS);
            EXPECT_EQ(completion->GetCompletedValue(), reusedValue);
            ASSERT_EQ(probe.submits.size(), 1u);
            EXPECT_EQ(probe.submits[0].buffers, std::vector<VkCommandBuffer>{reused});
            EXPECT_EQ(probe.submits[0].frameFence, reusedFrameFence);
            EXPECT_TRUE(probe.waits.empty());
            device->EndFrame();
        }
        else
        {
            EXPECT_EQ(submitted, 0u);
            EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::FatalError);
            EXPECT_EQ(device->GetLastDeviceFault().nativeError,
                      static_cast<uint32>(VK_ERROR_OUT_OF_HOST_MEMORY));
            EXPECT_EQ(tailSubmit, probe.submits.end());
            if (failure == SegmentFailure::Wait)
            {
                ASSERT_GE(probe.waits.size(), 2u);
                EXPECT_EQ(probe.waits[1].queue, graphicsQueue);
                EXPECT_EQ(probe.waits[1].submitCount,
                          static_cast<std::size_t>(secondSubmit - probe.submits.begin()) + 1);
                EXPECT_EQ(probe.waits[1].result, VK_ERROR_OUT_OF_HOST_MEMORY);
            }
            for (const auto& submission : probe.submits)
            {
                EXPECT_NE(submission.frameFence, frameFence);
                EXPECT_EQ(std::find(submission.signals.begin(), submission.signals.end(), timeline),
                          submission.signals.end());
            }
            const auto count = probe.submits.size();
            device->EndFrame();
            ASSERT_EQ(probe.submits.size(), count);
            EXPECT_EQ(vkGetFenceStatus(nativeDevice, frameFence), VK_NOT_READY);
            EXPECT_EQ(completion->GetCompletedValue(), 0u);
        }

        observation.ConfirmNativeRetirement();
        segmented.Reset();
        prefix.Reset();
        suffix.Reset();
        completion.Reset();
        const auto after = device->GetNativeValidationDiagnostics();
        EXPECT_TRUE(after.readComplete);
        EXPECT_EQ(after.errorCount, 0u);
        EXPECT_EQ(after.warningCount, 0u);
        EXPECT_EQ(after.corruptionCount, 0u);
    }
}

TEST(VulkanQueueFailureValidation, SingleSubmissionSegmentCompletesBeforeNextSubmit)
{
    RunSubmissionSegments(SegmentPath::Single);
}

TEST(VulkanQueueFailureValidation, ContextArraySubmissionSegmentKeepsCommandOrder)
{
    RunSubmissionSegments(SegmentPath::Contexts);
}

TEST(VulkanQueueFailureValidation, QueuePlanSubmissionSegmentKeepsDependencyAndFrameSignals)
{
    RunSubmissionSegments(SegmentPath::QueuePlan);
}

TEST(VulkanQueueFailureValidation, SingleSubmissionSegmentFailureLeavesTailUnsubmitted)
{
    RunSubmissionSegments(SegmentPath::Single, SegmentFailure::Submit);
}

TEST(VulkanQueueFailureValidation, QueuePlanSegmentWaitFailureLeavesTailUnsubmitted)
{
    RunSubmissionSegments(SegmentPath::QueuePlan, SegmentFailure::Wait);
}
