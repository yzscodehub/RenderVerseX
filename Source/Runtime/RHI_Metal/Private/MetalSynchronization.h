#pragma once

#include "MetalCommon.h"
#include "RHI/RHIDeviceStatus.h"
#include "RHI/RHISynchronization.h"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>

namespace RVX
{
    struct MetalFenceWaitState
    {
        std::atomic<RHIDeviceRuntimeStatus> status{RHIDeviceRuntimeStatus::Ready};
        std::mutex mutex;
        std::condition_variable changed;
    };

    // =============================================================================
    // Metal Fence
    // Uses MTLSharedEvent for timeline semaphore functionality
    // Thread-safe implementation using atomic operations
    // =============================================================================
    class MetalFence : public RHIFence
    {
    public:
        MetalFence(id<MTLDevice> device,
                   uint64 initialValue,
                   std::shared_ptr<MetalFenceWaitState> waitState);
        ~MetalFence() override;

        uint64 GetCompletedValue() const override;
        void Signal(uint64 value) override;
        void SignalOnQueue(uint64 value, RHICommandQueueType queueType) override;
        void Wait(uint64 value, uint64 timeoutNs = UINT64_MAX) override;

        // Signal from command buffer completion (thread-safe)
        uint64 SignalFromCommandBuffer(id<MTLCommandBuffer> commandBuffer);

        // Get the next signal value without incrementing (for queries)
        uint64 GetPendingValue() const { return m_currentValue.load(std::memory_order_acquire); }

        id<MTLSharedEvent> GetMTLSharedEvent() const { return m_event; }

        [[nodiscard]] bool HasActiveWait() const
        {
            std::lock_guard lock(m_waitState->mutex);
            return m_waiters != 0;
        }

    private:
        std::shared_ptr<MetalFenceWaitState> m_waitState;
        id<MTLSharedEvent> m_event = nil;
        uint32 m_waiters = 0; // Protected by the device's fence wait mutex.
        std::atomic<uint64> m_currentValue{0};
    };

} // namespace RVX
