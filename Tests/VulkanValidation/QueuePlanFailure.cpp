#include "Common/GpuTestUtils.h"
#include "RHI/RHIQueueSubmission.h"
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
        bool previousMixed = false;
        bool checkingRejection = false;
        std::array<bool, 4> batchQueueDrained{};
        bool deviceDrained = false;
        bool lossReported = false;
        VkResult atFailure = VK_SUCCESS;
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
            return Cleanup() ? 4 : 3;
        }

        VkResult Fail()
        {
            ++failures;
            atFailure = vkGetFenceStatus(device, fences.front());
            return VK_ERROR_OUT_OF_HOST_MEMORY;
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
            if (probe.failure == Failure::FirstAfterPreviousPlan || probe.accepted == 4)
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

    VKAPI_ATTR VkResult VKAPI_CALL DrainDevice(VkDevice device)
    {
        if (!s_probe)
            return vkDeviceWaitIdle(device);
        auto& probe = *s_probe;
        probe.ObserveIdle();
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
        if (probe.drain == Drain::Retry && probe.queueFailures < 2)
        {
            ++probe.queueFailures;
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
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
        if (drain == Drain::Retry)
        {
            EXPECT_GE(probe.deviceFailures, 2u);
            EXPECT_GE(probe.queueFailures, 2u);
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
