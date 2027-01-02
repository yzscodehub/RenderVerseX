#pragma once

#include "Core/Types.h"

#include <limits>

namespace RVX
{
    /** The overflow flag summarizes all fields. It cannot tell us which
     * individual counter overflowed, so always check the destination itself. */
    inline void AccumulateRenderCounter(uint64& total, uint64 value, bool& anySaturated) noexcept
    {
        constexpr uint64 maximum = std::numeric_limits<uint64>::max();
        if (value > maximum - total)
        {
            total = maximum;
            anySaturated = true;
            return;
        }
        total += value;
    }
}
