#pragma once

#include "Core/Types.h"

#include <array>
#include <chrono>
#include <cstddef>

namespace RVX
{
    enum class RHICreationKind : uint8
    {
        Buffer,
        Texture,
        TextureView,
        Sampler,
        DescriptorSet,
        DescriptorSetLayout,
        PipelineLayout,
        GraphicsPipeline,
        ComputePipeline,
        Shader,
        Count,
    };

    struct RHICreationTiming
    {
        uint64 calls = 0;
        uint64 nanoseconds = 0;
        uint64 requestedBytes = 0;
    };

    struct RHICreationCounters
    {
        std::array<RHICreationTiming, static_cast<std::size_t>(RHICreationKind::Count)> byKind{};
    };

    namespace RHICreationTimingDetail
    {
        // The local static of this external-linkage inline function denotes the
        // same object per thread when the caller and backends are linked from
        // different static libraries into one executable.
        inline RHICreationCounters*& ActiveCounters() noexcept
        {
            static thread_local RHICreationCounters* active = nullptr;
            return active;
        }
    }

    inline const RHICreationCounters* GetActiveRHICreationCounters() noexcept
    {
        return RHICreationTimingDetail::ActiveCounters();
    }

    // Accumulates into a caller-owned destination for the current thread. An
    // inner capture replaces the outer destination until it ends. nullptr
    // temporarily suspends capture. Destinations must outlive their scopes and
    // must not be shared across concurrent recording threads.
    class ScopedRHICreationCapture
    {
    public:
        explicit ScopedRHICreationCapture(RHICreationCounters* destination) noexcept
            : m_previous(RHICreationTimingDetail::ActiveCounters())
        {
            RHICreationTimingDetail::ActiveCounters() = destination;
        }

        ~ScopedRHICreationCapture() noexcept
        {
            RHICreationTimingDetail::ActiveCounters() = m_previous;
        }

        ScopedRHICreationCapture(const ScopedRHICreationCapture&) = delete;
        ScopedRHICreationCapture& operator=(const ScopedRHICreationCapture&) = delete;

    private:
        RHICreationCounters* m_previous = nullptr;
    };

    // Place at a backend creation entry point. Counts attempted calls including
    // failures, with Buffer recording the requested descriptor size. Nested
    // creation calls count under their own kinds. Durations are inclusive and
    // can overlap, so summing them does not yield elapsed wall-clock time.
    class ScopedRHICreationTimer
    {
    public:
        explicit ScopedRHICreationTimer(
            RHICreationKind kind, uint64 requestedBytes = 0) noexcept
        {
            RHICreationCounters* const active = RHICreationTimingDetail::ActiveCounters();
            const auto index = static_cast<std::size_t>(kind);
            if (active != nullptr && index < active->byKind.size())
            {
                m_timing = &active->byKind[index];
                m_requestedBytes = kind == RHICreationKind::Buffer ? requestedBytes : 0;
                m_start = Clock::now();
            }
        }

        ~ScopedRHICreationTimer() noexcept
        {
            if (m_timing != nullptr)
            {
                const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    Clock::now() - m_start);
                ++m_timing->calls;
                m_timing->nanoseconds += static_cast<uint64>(elapsed.count());
                m_timing->requestedBytes += m_requestedBytes;
            }
        }

        ScopedRHICreationTimer(const ScopedRHICreationTimer&) = delete;
        ScopedRHICreationTimer& operator=(const ScopedRHICreationTimer&) = delete;

    private:
        using Clock = std::chrono::steady_clock;
        RHICreationTiming* m_timing = nullptr;
        uint64 m_requestedBytes = 0;
        Clock::time_point m_start{};
    };
}
