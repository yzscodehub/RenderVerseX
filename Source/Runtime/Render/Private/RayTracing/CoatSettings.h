#pragma once

#include "Core/Types.h"

namespace RVX
{
    enum class CoatFilterMode : uint32
    {
        Raw = 0,
        Spatial = 1,
        Temporal = 2,
        Spatiotemporal = 3,
    };

    // Valid only for paired deferred clearcoat and residual-route programs.
    // Absence of a configured path keeps the original SSR program and graph.
    struct CoatSettings
    {
        CoatFilterMode mode = CoatFilterMode::Spatiotemporal;
        uint32 proposals = 16;
        bool adaptive = false;

        [[nodiscard]] constexpr bool IsValid() const noexcept
        {
            return mode <= CoatFilterMode::Spatiotemporal && proposals > 0 && proposals <= 16 &&
                   !(proposals & (proposals - 1u)) && (!adaptive || mode == CoatFilterMode::Spatiotemporal);
        }

        [[nodiscard]] constexpr uint32 Key() const noexcept
        {
            return static_cast<uint32>(mode) | (proposals << 8u) | (uint32(adaptive) << 16u);
        }
    };
}
