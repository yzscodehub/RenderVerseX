#pragma once

#include "Render/Renderer/ViewData.h"
#include "RenderContracts/RenderFrameTypes.h"

#include <cmath>

namespace RVX
{
    /**
     * @brief The wind of one moment, as the shaders read it: how far the tips move along x and z in meters,
     * the phase of the swing, and 1 if anything moves.
     */
    [[nodiscard]] inline Vec4 EvaluateWind(const RenderWindSettings& wind, float64 seconds) noexcept
    {
        const float32 length = std::hypot(wind.direction.x, wind.direction.y);
        if (!(wind.strength > 0.0f) || !(length > 0.0f) || !std::isfinite(seconds))
        {
            return Vec4(0.0f);
        }
        constexpr float64 RadiansPerSecond = 1.8;
        constexpr float64 Turn = 6.283185307179586;
        const float32 reach = RVX_MAX_WIND_OFFSET_METERS * wind.strength / length;
        return Vec4(wind.direction.x * reach, wind.direction.y * reach,
                    static_cast<float32>(std::fmod(seconds, Turn / RadiansPerSecond) * RadiansPerSecond), 1.0f);
    }
} // namespace RVX
