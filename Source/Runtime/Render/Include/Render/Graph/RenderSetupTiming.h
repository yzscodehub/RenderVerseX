#pragma once

#include "Core/Types.h"
#include "RHI/RHICreationTiming.h"

#include <array>
#include <string>
#include <vector>

namespace RVX
{
    // CPU times on the synchronous recording thread only. Feature registration
    // includes nested pass setup, and phase totals include the features.
    enum class RenderSetupScope : uint8
    {
        Phase,
        Feature,
        Pass,
        Record
    };

    struct RenderSetupMeasurement
    {
        std::string name;
        RenderSetupScope scope = RenderSetupScope::Phase;
        uint64 nanoseconds = 0;
        RHICreationCounters creations{};
    };

    struct RenderSetupWorkerSample
    {
        uint64 threadCycles = 0;
        uint32 processorGroup = 0;
        uint32 processorNumber = 0;
        int32 nativePriority = 0;
        int32 efficiencyClass = -1;
        bool available = false;
    };

    enum class RenderSetupWorkerPoint : uint8
    {
        Apply, Prepare, Policy, Build, Record, End, Count
    };

    struct RenderSetupTiming
    {
        uint64 sourceFrameSequence = 0;
        std::vector<RenderSetupMeasurement> measurements;
        bool complete = true;
        std::array<RenderSetupWorkerSample, static_cast<size_t>(RenderSetupWorkerPoint::Count)>
            worker{};
        bool normalPriorityRequested = false;
        bool performanceClassSelected = false;
    };
}
