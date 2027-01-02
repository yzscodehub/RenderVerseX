#pragma once

#include <algorithm>
#include <cmath>

namespace RVX
{
    // An otherwise valid distant view can lie entirely beyond the CSM limit.
    // Invalid settings still go through normal configuration validation.
    [[nodiscard]] inline bool IsDirectionalShadowRangeEmpty(float nearPlane, float maxDistance) noexcept
    {
        return std::isfinite(nearPlane) && std::isfinite(maxDistance) &&
            maxDistance > 0.001f && maxDistance <= std::max(0.001f, nearPlane);
    }
}
