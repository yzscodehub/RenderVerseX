#pragma once

#include "Render/Graph/RenderSetupTiming.h"

#include <chrono>
#include <optional>
#include <string_view>
#include <utility>

namespace RVX
{
    // One instance per observed frame. No global map or worker synchronization.
    // Disabled observers neither read the clock nor allocate a measurement.
    class RenderSetupRecorder final
    {
    public:
        using WorkerSampler = RenderSetupWorkerSample (*)() noexcept;

        explicit RenderSetupRecorder(RenderSetupTiming& timing, WorkerSampler sample = nullptr) noexcept
            : m_timing(timing), m_previous(Active()), m_sampleWorker(sample), m_capture(&m_counters)
        {
            Active() = this;
        }

        static void ObserveWorker(RenderSetupWorkerPoint point) noexcept
        {
            auto* recorder = Active();
            if (!recorder || !recorder->m_sampleWorker || point >= RenderSetupWorkerPoint::Count)
                return;
            auto& sample = recorder->m_timing.worker[static_cast<size_t>(point)];
            sample = recorder->m_sampleWorker();
            if (!sample.available)
                recorder->m_timing.complete = false;
        }

        ~RenderSetupRecorder() noexcept { Active() = m_previous; }
        RenderSetupRecorder(const RenderSetupRecorder&) = delete;
        RenderSetupRecorder& operator=(const RenderSetupRecorder&) = delete;

    private:
        friend class ScopedRenderSetupMeasurement;

        static RenderSetupRecorder*& Active() noexcept
        {
            static thread_local RenderSetupRecorder* recorder = nullptr;
            return recorder;
        }

        RenderSetupTiming& m_timing;
        RenderSetupRecorder* m_previous = nullptr;
        WorkerSampler m_sampleWorker = nullptr;
        RHICreationCounters m_counters;
        ScopedRHICreationCapture m_capture;
    };

    class ScopedRenderSetupMeasurement final
    {
    public:
        explicit ScopedRenderSetupMeasurement(
            std::string_view name, RenderSetupScope scope = RenderSetupScope::Phase) noexcept
            : m_recorder(RenderSetupRecorder::Active())
        {
            if (m_recorder && m_recorder->m_timing.complete)
            {
                try
                {
                    m_sample.emplace();
                    m_sample->name = name;
                    m_sample->scope = scope;
                    m_sample->creations = m_recorder->m_counters;
                    m_begin = Clock::now();
                }
                catch (...)
                {
                    m_recorder->m_timing.complete = false;
                }
            }
        }

        ~ScopedRenderSetupMeasurement() noexcept
        {
            if (!m_sample || !m_recorder->m_timing.complete)
            {
                return;
            }
            const auto delta = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - m_begin);
            m_sample->nanoseconds = static_cast<uint64>(delta.count());
            for (size_t i = 0; i < m_sample->creations.byKind.size(); ++i)
            {
                const RHICreationTiming& now = m_recorder->m_counters.byKind[i];
                RHICreationTiming& before = m_sample->creations.byKind[i];
                before = {now.calls - before.calls, now.nanoseconds - before.nanoseconds,
                          now.requestedBytes - before.requestedBytes};
            }
            try
            {
                m_recorder->m_timing.measurements.emplace_back(std::move(*m_sample));
            }
            catch (...)
            {
                m_recorder->m_timing.complete = false;
            }
        }

        ScopedRenderSetupMeasurement(const ScopedRenderSetupMeasurement&) = delete;
        ScopedRenderSetupMeasurement& operator=(const ScopedRenderSetupMeasurement&) = delete;

    private:
        using Clock = std::chrono::steady_clock;
        RenderSetupRecorder* m_recorder = nullptr;
        std::optional<RenderSetupMeasurement> m_sample;
        Clock::time_point m_begin{};
    };
}
