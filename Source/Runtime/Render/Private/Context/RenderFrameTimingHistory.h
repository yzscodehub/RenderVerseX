#pragma once

#include "Render/Context/RenderFrameTiming.h"

#include <algorithm>
#include <array>

namespace RVX
{
    /**
     * Only the finite benchmark observer needs a recent window. This never
     * consumes or rewrites the completion queue. A missing timestamp binding
     * can be reported before the previous frame finishes its GPU readback.
     */
    [[nodiscard]] inline RenderGpuFrameTimingSampleBatch MergeRecentFrameTimings(
        const RenderGpuFrameTimingSampleBatch* previous,
        const RenderGpuFrameTimingSampleBatch& completed) noexcept
    {
        constexpr uint32 capacity = RVX_RENDER_GPU_FRAME_TIMING_SAMPLE_QUEUE_CAPACITY;
        struct Outcome
        {
            uint64 sequence;
            const RenderGpuFrameTimingSample* sample;
            const RenderGpuFrameReadbackFailure* failure;
        };
        const auto bounded = [](const RenderGpuFrameTimingSampleBatch& batch)
        {
            return batch.count <= capacity && batch.failureCount <= capacity - batch.count;
        };
        if (!bounded(completed) || (previous && !bounded(*previous)))
        {
            // An invalid input cannot establish timing coverage.
            return {};
        }
        std::array<Outcome, capacity * 2> outcomes{};
        uint32 count = 0;
        const auto append = [&](const RenderGpuFrameTimingSampleBatch& batch)
        {
            // Each input is bounded by the timing owner or this same window.
            for (uint32 i = 0; i < batch.count; ++i)
            {
                const auto& sample = batch.samples[i];
                outcomes[count++] = {sample.sourceFrameSequence, &sample, nullptr};
            }
            for (uint32 i = 0; i < batch.failureCount; ++i)
            {
                const auto& failure = batch.failures[i];
                outcomes[count++] = {failure.sourceFrameSequence, nullptr, &failure};
            }
        };
        if (previous)
        {
            append(*previous);
        }
        append(completed);
        // One terminal outcome per source. Keep a failure if inconsistent
        // observations for a source ever reach this diagnostic boundary.
        std::sort(outcomes.begin(), outcomes.begin() + count,
            [](const Outcome& a, const Outcome& b)
            {
                return a.sequence != b.sequence ? a.sequence < b.sequence :
                    a.failure != nullptr && b.failure == nullptr;
            });
        const auto end = std::unique(outcomes.begin(), outcomes.begin() + count,
            [](const Outcome& a, const Outcome& b) { return a.sequence == b.sequence; });
        RenderGpuFrameTimingSampleBatch retained;
        const auto size = static_cast<uint32>(end - outcomes.begin());
        for (auto it = end - std::min(size, capacity);
             it != end; ++it)
        {
            if (it->failure)
            {
                retained.failures[retained.failureCount++] = *it->failure;
            }
            else
            {
                retained.samples[retained.count++] = *it->sample;
            }
        }
        return retained;
    }
}
