#include "Water/River.h"

#include <algorithm>
#include <cmath>

namespace RVX::Water
{
namespace
{
    constexpr float32 SampleSpacing = 0.5f;
    constexpr float32 MaxLength = 2000.0f;

    /** How far the river moves along x for each meter along z. */
    [[nodiscard]] float32 GetSlope(const River& river, uint32 index)
    {
        const Vec3 before = river.points[index == 0 ? index : index - 1].position;
        const Vec3 after = river.points[std::min(index + 1, river.pointCount - 1)].position;
        return (after.x - before.x) / (after.z - before.z);
    }
} // namespace

std::string FindProblem(const River& river)
{
    if (river.pointCount < 2 || river.pointCount > MaxRiverPoints)
    {
        return "a river has 2 to " + std::to_string(MaxRiverPoints) + " points";
    }
    for (uint32 i = 0; i < river.pointCount; ++i)
    {
        const RiverPoint& point = river.points[i];
        const std::string name = "point " + std::to_string(i);
        if (!std::isfinite(point.position.x) || !std::isfinite(point.position.y) || !std::isfinite(point.position.z) ||
            !std::isfinite(point.halfWidth) || point.halfWidth <= 0.0f)
        {
            return name + " needs a position and a width";
        }
        if (i != 0 && point.position.z <= river.points[i - 1].position.z)
        {
            return name + " does not lie further along z than the one before";
        }
    }
    if (river.points[river.pointCount - 1].position.z - river.points[0].position.z > MaxLength)
    {
        return "the river is longer than " + std::to_string(static_cast<int>(MaxLength)) + " meters";
    }
    const bool hasColor = std::isfinite(river.color.x) && std::isfinite(river.color.y) &&
        std::isfinite(river.color.z) && river.color.x >= 0.0f && river.color.y >= 0.0f && river.color.z >= 0.0f;
    return hasColor && std::isfinite(river.speed) && river.speed >= 0.0f ? "" : "speed and color cannot be negative";
}

std::vector<RiverPoint> SampleCenterline(const River& river)
{
    std::vector<RiverPoint> samples{river.points[0]};
    for (uint32 i = 0; i + 1 < river.pointCount; ++i)
    {
        const RiverPoint& first = river.points[i];
        const RiverPoint& last = river.points[i + 1];
        const float32 run = last.position.z - first.position.z;
        const auto steps = static_cast<uint32>(std::ceil(run / SampleSpacing));
        const float32 firstSlope = GetSlope(river, i) * run;
        const float32 lastSlope = GetSlope(river, i + 1) * run;
        for (uint32 step = 1; step < steps; ++step)
        {
            const float32 t = static_cast<float32>(step) / static_cast<float32>(steps);
            const float32 t2 = t * t;
            const float32 t3 = t2 * t;
            const float32 x = (2.0f * t3 - 3.0f * t2 + 1.0f) * first.position.x + (t3 - 2.0f * t2 + t) * firstSlope +
                (-2.0f * t3 + 3.0f * t2) * last.position.x + (t3 - t2) * lastSlope;
            samples.push_back({.position = Vec3(x, std::lerp(first.position.y, last.position.y, t),
                                                std::lerp(first.position.z, last.position.z, t)),
                               .halfWidth = std::lerp(first.halfWidth, last.halfWidth, t)});
        }
        samples.push_back(last);
    }
    return samples;
}
} // namespace RVX::Water
