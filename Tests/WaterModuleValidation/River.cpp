#include "Water/River.h"

#include "RiverRenderFeature.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace RVX::Water
{
namespace
{
    [[nodiscard]] River MakeRiver()
    {
        River river;
        river.points[0] = {.position = Vec3(2.0f, 3.0f, -2.0f), .halfWidth = 1.0f};
        river.points[1] = {.position = Vec3(0.0f, 2.0f, -1.2f), .halfWidth = 1.7f};
        river.points[2] = {.position = Vec3(3.0f, 1.0f, 3.0f), .halfWidth = 2.0f};
        river.pointCount = 3;
        return river;
    }

    /** Level and straight, two meters wide. */
    [[nodiscard]] River MakeCanal()
    {
        River river;
        river.points[1].position.z = 4.0f;
        river.pointCount = 2;
        return river;
    }
} // namespace

TEST(RiverValidation, TheCurveGoesThroughEveryPoint)
{
    const River river = MakeRiver();
    const std::vector<RiverPoint> samples = SampleCenterline(river);
    EXPECT_EQ(samples.size(), 12u);
    for (uint32 i = 0; i < river.pointCount; ++i)
    {
        EXPECT_NE(std::ranges::find(samples, river.points[i]), samples.end()) << i;
    }
    for (size_t i = 1; i < samples.size(); ++i)
    {
        const float32 step = samples[i].position.z - samples[i - 1].position.z;
        EXPECT_GT(step, 0.0f);
        EXPECT_LE(step, 0.500001f);
        EXPECT_LE(samples[i].position.y, samples[i - 1].position.y);
    }
    EXPECT_NEAR(samples[1].position.x, 0.73f, 1.0e-4f);
}

TEST(RiverValidation, WrongValuesAreNamed)
{
    EXPECT_EQ(FindProblem(MakeRiver()), "");
    EXPECT_NE(FindProblem(River{}).find("points"), std::string::npos);

    River river = MakeRiver();
    river.points[1].position.z = river.points[0].position.z;
    EXPECT_EQ(FindProblem(river), "point 1 does not lie further along z than the one before");

    river = MakeRiver();
    river.points[2].halfWidth = 0.0f;
    EXPECT_NE(FindProblem(river).find("point 2"), std::string::npos);

    river = MakeRiver();
    river.points[0].position.x = std::numeric_limits<float32>::quiet_NaN();
    EXPECT_NE(FindProblem(river).find("point 0"), std::string::npos);

    river = MakeRiver();
    river.points[2].position.z = 4000.0f;
    EXPECT_NE(FindProblem(river).find("longer"), std::string::npos);

    river = MakeRiver();
    river.speed = -1.0f;
    EXPECT_NE(FindProblem(river).find("speed"), std::string::npos);
}

TEST(RiverValidation, TheEntityMovesAndTurnsTheRiver)
{
    // Turned by a quarter around y, z becomes x.
    const Mat4 transform = glm::translate(Mat4(1.0f), Vec3(10.0f, 5.0f, 0.0f)) *
        glm::rotate(Mat4(1.0f), radians(90.0f), Vec3(0.0f, 1.0f, 0.0f));
    const std::vector<RiverVertex> ribbon = BuildRiverRibbon(MakeCanal(), transform);
    ASSERT_EQ(ribbon.size(), 18u);
    EXPECT_NEAR(length(Vec3(ribbon.front().positionAndBank) - Vec3(10.0f, 5.0f, 1.0f)), 0.0f, 1.0e-5f);
    EXPECT_NEAR(length(Vec3(ribbon.back().positionAndBank) - Vec3(14.0f, 5.0f, -1.0f)), 0.0f, 1.0e-5f);
    EXPECT_NEAR(ribbon.front().flowGradeDistance.x, 1.0f, 1.0e-5f);
    EXPECT_NEAR(ribbon.back().flowGradeDistance.w, 4.0f, 1.0e-5f);
}

TEST(RiverValidation, ADropStirsUpTheWaterBehindIt)
{
    River river = MakeCanal();
    river.points[1] = {.position = Vec3(0.0f, -1.0f, 2.0f)};
    river.points[2] = {.position = Vec3(0.0f, -1.0f, 20.0f)};
    river.pointCount = 3;
    const auto energyAt = [ribbon = BuildRiverRibbon(river, Mat4(1.0f))](float32 z)
    {
        const auto vertex =
            std::ranges::find_if(ribbon, [z](const RiverVertex& v) { return v.positionAndBank.z >= z; });
        return vertex->acrossTravelEnergy.z;
    };
    EXPECT_FLOAT_EQ(energyAt(1.0f), 1.0f);
    EXPECT_GT(energyAt(4.0f), 0.3f);
    EXPECT_LT(energyAt(4.0f), 1.0f);
    EXPECT_LT(energyAt(19.0f), 0.02f);
}
} // namespace RVX::Water
