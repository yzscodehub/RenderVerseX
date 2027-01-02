#pragma once

#include "Core/Math/AABB.h"
#include "Core/Types.h"

#include <vector>

namespace RVX::Gorge
{
    /**
     * @brief Chooses a level from 0, the finest, to 2 for each chunk, row by row along x.
     *
     * Chunks that share an edge differ by at most one level. Returns false and
     * leaves the levels alone if the input cannot be used.
     */
    [[nodiscard]] bool SelectTerrainLevels(const AABB& bounds, uint32 chunksPerAxis, const Vec3& cameraPosition,
                                           bool cinematic, std::vector<uint8>& outLevels);
} // namespace RVX::Gorge
