#include "Scenes/GorgeTerrainLod.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace RVX::Gorge
{
namespace
{
    const AABB TerrainBounds(Vec3(-128.0f, -8.0f, -128.0f), Vec3(128.0f, 100.0f, 128.0f));
} // namespace

TEST(GorgeTerrainLodValidation, CameraLodsKeepAdjacentChunksWithinOneLevel)
{
    std::vector<uint8> levels;
    const Vec3 camera(-96.0f, 5.0f, -96.0f);
    ASSERT_TRUE(SelectTerrainLevels(TerrainBounds, 8, camera, false, levels));
    ASSERT_EQ(levels.size(), 64u);
    EXPECT_EQ(levels.front(), 0);
    EXPECT_EQ(levels.back(), 2);
    for (std::size_t index = 0; index < levels.size(); ++index)
    {
        if (index % 8 != 7)
        {
            EXPECT_LE(std::abs(static_cast<int>(levels[index]) - levels[index + 1]), 1);
        }
        if (index / 8 != 7)
        {
            EXPECT_LE(std::abs(static_cast<int>(levels[index]) - levels[index + 8]), 1);
        }
    }

    std::vector<uint8> cinematic;
    ASSERT_TRUE(SelectTerrainLevels(TerrainBounds, 8, camera, true, cinematic));
    EXPECT_GT(std::ranges::count(cinematic, 0), std::ranges::count(levels, 0));
    ASSERT_TRUE(SelectTerrainLevels(TerrainBounds, 8, -camera, false, cinematic));
    EXPECT_EQ(cinematic.front(), 2);
    EXPECT_EQ(cinematic.back(), 0);
    EXPECT_FALSE(SelectTerrainLevels(TerrainBounds, 0, camera, false, levels));
    EXPECT_FALSE(SelectTerrainLevels(TerrainBounds, 8, Vec3(std::numeric_limits<float>::infinity()), false, levels));
}
} // namespace RVX::Gorge
