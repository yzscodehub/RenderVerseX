#pragma once

/**
 * @file RenderThreadPlatform.h
 * @brief Narrow platform policy and autorelease scopes for the render thread.
 */

#include "Core/Types.h"

#include <span>
#include <vector>

namespace RVX
{
    struct RenderSetupWorkerSample;

    /** @brief Observe the calling render worker at a diagnostic phase boundary. */
    [[nodiscard]] RenderSetupWorkerSample CaptureRenderWorkerSample() noexcept;

    /** @brief Request ordinary priority for the calling dedicated worker only. */
    [[nodiscard]] bool TryUseNormalRenderWorkerPriority() noexcept;

    struct RenderWorkerCpuSet
    {
        uint32 id = 0;
        uint16 group = 0;
        uint8 processor = 0;
        uint8 core = 0;
        uint8 efficiencyClass = 0;
        bool available = false;
    };

    /** Only synchronous CPU work counts against the host budget. A missed
     * presentation, a surface change or a faster sample breaks the streak. */
    class RenderWorkerBudget final
    {
    public:
        void Reset(uint64 budgetNanoseconds) noexcept
        {
            m_budget = budgetNanoseconds;
            m_misses = 0;
        }

        [[nodiscard]] bool Enabled() const noexcept { return m_budget != 0; }

        [[nodiscard]] bool Observe(uint64 cpuNanoseconds, bool followsPreviousPresentation,
                                   bool lowerClassAtBothEnds) noexcept
        {
            // Called only for a successful presentation. On a new surface or
            // after a gap the current frame starts a fresh observation window.
            if (!followsPreviousPresentation)
                m_misses = 0;
            if (!m_budget || !lowerClassAtBothEnds || cpuNanoseconds <= m_budget)
            {
                m_misses = 0;
                return false;
            }
            if (++m_misses < 3)
                return false;
            // Try once per worker lifetime. Unavailable CPU sets, including
            // host overrides, must never cause a retry on every slow frame.
            Reset(0);
            return true;
        }

    private:
        uint64 m_budget = 0;
        uint32 m_misses = 0;
    };

    [[nodiscard]] inline bool IsLowerRenderWorkerClass(
        std::span<const RenderWorkerCpuSet> sets, uint16 group, uint8 processor) noexcept
    {
        uint8 fastest = 0;
        int current = -1;
        for (const auto& cpu : sets)
        {
            if (cpu.group == group && cpu.processor == processor)
                current = cpu.efficiencyClass;
            if (cpu.available && cpu.efficiencyClass > fastest)
                fastest = cpu.efficiencyClass;
        }
        return current >= 0 && current < fastest;
    }

    [[nodiscard]] bool IsRenderWorkerOnLowerClass() noexcept;

    // Only choose a class when at least two distinct fast cores are
    // available. A homogeneous machine keeps its normal scheduler policy.
    [[nodiscard]] inline std::vector<uint32> SelectPerformanceCpuSets(
        std::span<const RenderWorkerCpuSet> sets)
    {
        if (sets.empty())
            return {};
        uint8 fastest = sets.front().efficiencyClass;
        uint8 slowest = fastest;
        for (const auto& cpu : sets)
        {
            if (cpu.group != 0)
                return {};
            if (cpu.efficiencyClass > fastest)
                fastest = cpu.efficiencyClass;
            if (cpu.efficiencyClass < slowest)
                slowest = cpu.efficiencyClass;
        }
        if (fastest == slowest)
            return {};

        std::vector<uint32> selected;
        uint8 firstCore = 0;
        bool multipleCores = false;
        for (const auto& cpu : sets)
        {
            if (cpu.available && cpu.efficiencyClass == fastest)
            {
                if (selected.empty())
                    firstCore = cpu.core;
                multipleCores |= firstCore != cpu.core;
                selected.push_back(cpu.id);
            }
        }
        if (!multipleCores)
            selected.clear();
        return selected;
    }

    /** Apply a soft preference to this dedicated worker only. Never change
     * hard affinity or override a thread/process CPU set assignment. */
    [[nodiscard]] bool TryPreferPerformanceRenderCores() noexcept;

    /** @brief Applies the platform thread name, policy, and lifetime scope. */
    class RenderThreadPlatformBootstrap final : public NonMovable
    {
    public:
        RenderThreadPlatformBootstrap() noexcept;
        ~RenderThreadPlatformBootstrap() noexcept;

    private:
        void* m_state = nullptr;
    };

    /** @brief Owns per-pump platform state such as an Apple autorelease pool. */
    class RenderThreadPlatformIterationScope final : public NonMovable
    {
    public:
        RenderThreadPlatformIterationScope() noexcept;
        ~RenderThreadPlatformIterationScope() noexcept;

    private:
        void* m_state = nullptr;
    };
} // namespace RVX
