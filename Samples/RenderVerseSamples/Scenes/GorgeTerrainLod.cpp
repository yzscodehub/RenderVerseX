#include "Scenes/GorgeTerrainLod.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace RVX::Gorge
{
namespace
{
    constexpr uint32 MaxChunksPerAxis = 64;

    [[nodiscard]] bool IsFiniteVec3(const Vec3& value)
    {
        return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
    }
} // namespace

bool SelectTerrainLevels(const AABB& bounds, uint32 chunksPerAxis, const Vec3& cameraPosition, bool cinematic,
                         std::vector<uint8>& outLevels)
{
    if (!bounds.IsValid() || !IsFiniteVec3(bounds.GetMin()) || !IsFiniteVec3(bounds.GetMax()) ||
        !IsFiniteVec3(cameraPosition) || chunksPerAxis == 0 || chunksPerAxis > MaxChunksPerAxis)
    {
        return false;
    }

    const Vec3 extent = bounds.GetMax() - bounds.GetMin();
    if (!IsFiniteVec3(extent) || extent.x <= 0.0f || extent.z <= 0.0f)
    {
        return false;
    }

    try
    {
        std::vector<uint8> levels(static_cast<std::size_t>(chunksPerAxis) * chunksPerAxis);
        const float stepX = extent.x / static_cast<float>(chunksPerAxis);
        const float stepZ = extent.z / static_cast<float>(chunksPerAxis);
        const float nearDistance = cinematic ? 76.0f : 44.0f;
        const float middleDistance = cinematic ? 155.0f : 98.0f;
        for (uint32 z = 0; z < chunksPerAxis; ++z)
        {
            for (uint32 x = 0; x < chunksPerAxis; ++x)
            {
                const float minX = bounds.GetMin().x + static_cast<float>(x) * stepX;
                const float minZ = bounds.GetMin().z + static_cast<float>(z) * stepZ;
                const float dx = cameraPosition.x - std::clamp(cameraPosition.x, minX, minX + stepX);
                const float dz = cameraPosition.z - std::clamp(cameraPosition.z, minZ, minZ + stepZ);
                const float distanceSquared = dx * dx + dz * dz;
                uint8 level = 2;
                if (distanceSquared < nearDistance * nearDistance)
                {
                    level = 0;
                }
                else if (distanceSquared < middleDistance * middleDistance)
                {
                    level = 1;
                }
                levels[static_cast<std::size_t>(z) * chunksPerAxis + x] = level;
            }
        }

        // Only the coarsest level can violate the one-level neighbor rule.
        // Promote a coarse neighbor once without changing any fine choices.
        for (uint32 z = 0; z < chunksPerAxis; ++z)
        {
            for (uint32 x = 0; x < chunksPerAxis; ++x)
            {
                const auto index = static_cast<std::size_t>(z) * chunksPerAxis + x;
                if (levels[index] != 0)
                {
                    continue;
                }
                if (x > 0)
                    levels[index - 1] = std::min<uint8>(levels[index - 1], 1);
                if (x + 1 < chunksPerAxis)
                    levels[index + 1] = std::min<uint8>(levels[index + 1], 1);
                if (z > 0)
                    levels[index - chunksPerAxis] = std::min<uint8>(levels[index - chunksPerAxis], 1);
                if (z + 1 < chunksPerAxis)
                    levels[index + chunksPerAxis] = std::min<uint8>(levels[index + chunksPerAxis], 1);
            }
        }
        outLevels = std::move(levels);
        return true;
    }
    catch (...)
    {
        return false;
    }
}
} // namespace RVX::Gorge
