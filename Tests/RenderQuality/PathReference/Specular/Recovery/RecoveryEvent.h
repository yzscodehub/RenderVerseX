#pragma once

#include "Core/Types.h"

namespace RVX::CoatEvent
{
    // One deterministic epoch in the private study process. Six and 118
    // differ by fourteen full cycles of the eight-phase presentation jitter.
    inline uint32 trigger = 118u;

    constexpr bool RecoveryEndpoint(uint64 declared, uint32 tick) noexcept
    {
        if (declared == 120u) return tick >= 117u && tick <= 120u;
        return declared == 360u && (tick == 122u || tick == 126u || tick == 130u ||
                                    tick == 134u || tick == 142u);
    }

    constexpr uint64 RecoveryKey(bool jump, uint64 tick) noexcept
    {
        // The manifest's capture slot is independent of the physical pose.
        return jump && tick < 118u ? 360u : 120u;
    }
}
