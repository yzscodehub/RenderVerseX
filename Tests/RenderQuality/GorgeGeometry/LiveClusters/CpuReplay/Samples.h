#pragma once

#include "../LiveReport.h"
#include "Render/Graph/RenderSetupTiming.h"
#include "Runtime/RenderThreadPlatform.h"

#include <array>
#include <chrono>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

namespace RVX::GorgeLab::CpuReplay
{
    struct Sample
    {
        uint64 sequence = 0;
        uint64 accepted = 0;
        uint32 thread = 0;
        RenderSetupWorkerSample begin;
        RenderSetupWorkerSample end;
        uint64 timeNs = 0;
        uint64 kernel = 0;
        uint64 user = 0;
    };

    // Single render owner. No per-frame files, locks, allocation or changes
    // to scheduling policy. Both probes sit outside the accepted CPU timer.
    inline std::array<Sample, 8192> samples{};
    inline size_t count = 0;
    inline bool failed = false;

    inline uint64 Time100ns(FILETIME time) noexcept
    {
        return (uint64{time.dwHighDateTime} << 32u) | time.dwLowDateTime;
    }

    inline void Record(uint64 sequence, uint64 accepted, const RenderSetupWorkerSample& begin) noexcept
    {
        const auto end = CaptureRenderWorkerSample();
        if (count == samples.size() || !begin.available || !end.available)
        {
            failed = true;
            return;
        }
        auto& row = samples[count++];
        row.sequence = sequence;
        row.accepted = accepted;
        row.thread = GetCurrentThreadId();
        row.begin = begin;
        row.end = end;
        if (sequence % 64u == 0u)
        {
            FILETIME created{}, exited{}, kernel{}, user{};
            if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
            {
                failed = true;
                return;
            }
            row.timeNs = static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
            row.kernel = Time100ns(kernel);
            row.user = Time100ns(user);
        }
    }

    inline void Flush()
    {
        IndexDetail::Require(!failed && count > 0, "Incomplete CPU observations");
        auto out = Walk::NewFile(IndexDetail::AbsoluteEnvironmentPath(L"RVX_LIVE_REPORT").parent_path() /
                                 "cpu.csv");
        out << "sequence,acceptedNs,process,thread,beginGroup,beginCpu,beginClass,beginPriority,beginCycles,"
               "endGroup,endCpu,endClass,endPriority,endCycles,timeNs,kernel100ns,user100ns\n";
        const auto emit = [&](const RenderSetupWorkerSample& point)
        {
            out << ',' << point.processorGroup << ',' << point.processorNumber << ',' << point.efficiencyClass
                << ',' << point.nativePriority << ',' << point.threadCycles;
        };
        for (size_t i = 0; i < count; ++i)
        {
            const auto& row = samples[i];
            out << row.sequence << ',' << row.accepted << ',' << GetCurrentProcessId() << ',' << row.thread;
            emit(row.begin);
            emit(row.end);
            out << ',' << row.timeNs << ',' << row.kernel << ',' << row.user << '\n';
        }
        out.close();
    }
}
