#include "Runtime/RenderThreadPlatform.h"

#include "Render/Graph/RenderSetupTiming.h"

#if defined(_WIN32)
    #include <Windows.h>
    #include <realtimeapiset.h>

    #include <cstring>
    #include <vector>
#elif defined(__linux__)
    #include <pthread.h>
    #include <sched.h>
#endif

namespace RVX
{
#if defined(_WIN32) && _WIN32_WINNT >= 0x0A00
    namespace
    {
        // CPU set IDs are distinct from the logical processor indices
        // returned by GetCurrentProcessorNumberEx.
        [[nodiscard]] std::vector<RenderWorkerCpuSet> ReadWorkerTopology() noexcept
        {
            try
            {
                ULONG capacity = 0;
                if (GetSystemCpuSetInformation(nullptr, 0, &capacity, GetCurrentProcess(), 0) ||
                    GetLastError() != ERROR_INSUFFICIENT_BUFFER || !capacity)
                    return {};
                std::vector<uint8> bytes(capacity);
                ULONG length = 0;
                if (!GetSystemCpuSetInformation(
                        reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(bytes.data()),
                        capacity, &length, GetCurrentProcess(), 0) || length > capacity)
                    return {};

                std::vector<RenderWorkerCpuSet> topology;
                for (size_t offset = 0; offset < length;)
                {
                    SYSTEM_CPU_SET_INFORMATION record{};
                    if (length - offset < sizeof(record))
                        return {};
                    std::memcpy(&record, bytes.data() + offset, sizeof(record));
                    if (record.Size < sizeof(record) || record.Size > length - offset)
                        return {};
                    if (record.Type == CpuSetInformation)
                    {
                        const auto& cpu = record.CpuSet;
                        if (cpu.LogicalProcessorIndex >= MAXIMUM_PROC_PER_GROUP)
                            return {};
                        topology.push_back({cpu.Id, cpu.Group, cpu.LogicalProcessorIndex,
                                            cpu.CoreIndex, cpu.EfficiencyClass,
                                            !cpu.Parked && !cpu.Allocated && !cpu.RealTime});
                    }
                    offset += record.Size;
                }
                return topology;
            }
            catch (...)
            {
                // Missing optional topology must not prevent timing the worker.
                return {};
            }
        }
    } // namespace
#endif

    RenderSetupWorkerSample CaptureRenderWorkerSample() noexcept
    {
        RenderSetupWorkerSample result;
#if defined(_WIN32)
    #if _WIN32_WINNT >= 0x0A00
        static const auto topology = ReadWorkerTopology();
    #endif
        const HANDLE worker = GetCurrentThread();
        const int priority = GetThreadPriority(worker);
        ULONG64 cycles = 0;
        if (priority == THREAD_PRIORITY_ERROR_RETURN || !QueryThreadCycleTime(worker, &cycles))
            return result;
        PROCESSOR_NUMBER processor{};
        GetCurrentProcessorNumberEx(&processor);
        result.threadCycles = cycles;
        result.processorGroup = processor.Group;
        result.processorNumber = processor.Number;
        result.nativePriority = priority;
    #if _WIN32_WINNT >= 0x0A00
        for (const auto& cpu : topology)
        {
            if (cpu.group == processor.Group && cpu.processor == processor.Number)
            {
                result.efficiencyClass = cpu.efficiencyClass;
                break;
            }
        }
    #endif
        result.available = true;
#endif
        return result;
    }

    bool IsRenderWorkerOnLowerClass() noexcept
    {
#if defined(_WIN32) && _WIN32_WINNT >= 0x0A00
        // The cached topology is only a sampling hint. Applying a preference
        // re-reads availability and all process and thread restrictions.
        static const auto topology = ReadWorkerTopology();
        PROCESSOR_NUMBER current{};
        GetCurrentProcessorNumberEx(&current);
        return IsLowerRenderWorkerClass(topology, current.Group, current.Number);
#else
        return false;
#endif
    }

    bool TryPreferPerformanceRenderCores() noexcept
    {
#if defined(_WIN32) && _WIN32_WINNT >= 0x0A00
        const HANDLE thread = GetCurrentThread();
        const HANDLE process = GetCurrentProcess();
        ULONG count = 0;
        DWORD_PTR allowed = 0, system = 0;
        GROUP_AFFINITY group{};
        if (GetActiveProcessorGroupCount() != 1 ||
            !GetThreadSelectedCpuSets(thread, nullptr, 0, &count) || count != 0 ||
            !GetProcessDefaultCpuSets(process, nullptr, 0, &count) || count != 0 ||
            !GetProcessAffinityMask(process, &allowed, &system) || !allowed || allowed != system ||
            !GetThreadGroupAffinity(thread, &group) || group.Group != 0 || group.Mask != allowed)
            return false;
        try
        {
            const auto topology = ReadWorkerTopology();
            const auto ids = SelectPerformanceCpuSets(topology);
            if (ids.empty())
                return false;
            const std::vector<ULONG> nativeIds(ids.begin(), ids.end());
            return SetThreadSelectedCpuSets(thread, nativeIds.data(),
                                            static_cast<ULONG>(nativeIds.size())) != FALSE;
        }
        catch (...)
        {
            return false;
        }
#else
        return false;
#endif
    }

    bool TryUseNormalRenderWorkerPriority() noexcept
    {
#if defined(_WIN32)
        const HANDLE worker = GetCurrentThread();
        return SetThreadPriority(worker, THREAD_PRIORITY_NORMAL) &&
               GetThreadPriority(worker) == THREAD_PRIORITY_NORMAL;
#else
        return false;
#endif
    }

    RenderThreadPlatformBootstrap::RenderThreadPlatformBootstrap() noexcept
    {
#if defined(_WIN32)
        SetThreadDescription(GetCurrentThread(), L"RVX Render");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#elif defined(__linux__)
        pthread_setname_np(pthread_self(), "RVX Render");

        // Render work uses the normal, non-realtime scheduler. Failure to
        // replace an inherited policy is non-fatal and preserves OS policy.
        sched_param parameters{};
        pthread_setschedparam(pthread_self(), SCHED_OTHER, &parameters);
#endif
    }

    RenderThreadPlatformBootstrap::~RenderThreadPlatformBootstrap() noexcept =
        default;

    RenderThreadPlatformIterationScope::
        RenderThreadPlatformIterationScope() noexcept = default;

    RenderThreadPlatformIterationScope::
        ~RenderThreadPlatformIterationScope() noexcept = default;
} // namespace RVX
