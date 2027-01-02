#pragma once

#include "Core/MathTypes.h"

#include <cstddef>
#include <span>
#include <string_view>

namespace RVX::Gorge
{
    extern const std::string_view RVX_GORGE_LAYOUT_SHA256;
    extern const std::size_t RVX_GORGE_LAYOUT_BYTE_COUNT;
    extern const std::span<const Vec4> RVX_GORGE_PROFILE;
    extern const std::span<const Vec3> RVX_GORGE_WAYPOINTS;
    extern const Vec3 RVX_GORGE_SUN;
    extern const Vec3 RVX_GORGE_SUN_COLOR;
    extern const float RVX_GORGE_SUN_INTENSITY;
    extern const Vec3 RVX_GORGE_WIND;
    extern const float RVX_GORGE_RIVER_SPEED;
    extern const Vec3 RVX_GORGE_RIVER_TINT;
    extern const float RVX_GORGE_WALK_SPEED;
}
