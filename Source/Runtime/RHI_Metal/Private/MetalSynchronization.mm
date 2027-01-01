#include "MetalSynchronization.h"

#include <algorithm>
#include <chrono>
#include <utility>

namespace RVX
{
    MetalFence::MetalFence(id<MTLDevice> device,
                           uint64 initialValue,
                           std::shared_ptr<MetalFenceWaitState> waitState)
        : m_waitState(std::move(waitState))
    {
        m_currentValue.store(initialValue, std::memory_order_release);
        m_event = [device newSharedEvent];
        m_event.signaledValue = initialValue;
    }

    MetalFence::~MetalFence()
    {
        m_event = nil;
    }

    uint64 MetalFence::GetCompletedValue() const
    {
        return m_event.signaledValue;
    }

    void MetalFence::Signal(uint64 value)
    {
        m_event.signaledValue = value;
        m_currentValue.store(value, std::memory_order_release);
        m_waitState->changed.notify_all();
    }

    void MetalFence::SignalOnQueue(uint64 value, RHICommandQueueType /*queueType*/)
    {
        Signal(value);
    }

    void MetalFence::Wait(uint64 value, uint64 timeoutNs)
    {
        const auto finished = [&] {
            return m_waitState->status.load(std::memory_order_acquire) !=
                       RHIDeviceRuntimeStatus::Ready ||
                   m_event == nil || m_event.signaledValue >= value;
        };
        if (finished() || timeoutNs == 0)
        {
            return;
        }

        using Clock = std::chrono::steady_clock;
        using Nanoseconds = std::chrono::nanoseconds;
        constexpr uint64 completionCheckNs = 1'000'000;
        const auto started = Clock::now();
        std::unique_lock lock(m_waitState->mutex);
        while (!finished())
        {
            uint64 waitNs = completionCheckNs;
            if (timeoutNs != UINT64_MAX)
            {
                const uint64 elapsed = static_cast<uint64>(
                    std::chrono::duration_cast<Nanoseconds>(Clock::now() - started).count());
                if (elapsed >= timeoutNs)
                {
                    return;
                }
                waitNs = std::min(waitNs, timeoutNs - elapsed);
            }

            // Native completions and CPU signals wake this fence. Recheck the
            // event and fault state even if a notification races with the wait.
            ++m_waiters;
            m_waitState->changed.wait_for(lock, Nanoseconds(waitNs), finished);
            --m_waiters;
        }
    }

    uint64 MetalFence::SignalFromCommandBuffer(id<MTLCommandBuffer> commandBuffer)
    {
        if (commandBuffer == nil || m_event == nil)
        {
            return 0;
        }

        // Thread-safe increment using atomic fetch_add
        uint64 newValue = m_currentValue.fetch_add(1, std::memory_order_acq_rel) + 1;
        [commandBuffer encodeSignalEvent:m_event value:newValue];
        return newValue;
    }

} // namespace RVX
