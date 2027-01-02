#include "Water/WaterModule.h"
#include "Water/WaterSurface.h"

#include <gtest/gtest.h>

#include <cmath>

namespace RVX::Water
{
namespace
{
    [[nodiscard]] WaterSurface MakeSurface()
    {
        WaterSurface surface;
        surface.waves[0] = {.direction = Vec2(3.0f, 0.0f), .amplitude = 0.5f, .length = 8.0f, .steepness = 0.4f};
        surface.waves[1] = {.direction = Vec2(-1.0f, 2.0f),
                            .amplitude = 0.3f,
                            .length = 5.0f,
                            .steepness = 0.3f,
                            .speed = 0.8f,
                            .phase = 0.2f};
        surface.waveCount = 2;
        return surface;
    }
} // namespace

TEST(WaterModuleValidation, UsableValuesHaveNoProblem)
{
    EXPECT_EQ(FindProblem(WaterSurface{}), "");
    EXPECT_EQ(FindProblem(MakeSurface()), "");
}

TEST(WaterModuleValidation, WrongValuesAreNamed)
{
    WaterSurface surface = MakeSurface();
    surface.size.x = 0.0f;
    EXPECT_NE(FindProblem(surface).find("size"), std::string::npos);

    surface = MakeSurface();
    surface.deepColor.y = -1.0f;
    EXPECT_NE(FindProblem(surface).find("colors"), std::string::npos);

    surface = MakeSurface();
    surface.reflection = 1.5f;
    EXPECT_NE(FindProblem(surface).find("reflection"), std::string::npos);

    surface = MakeSurface();
    surface.waves[1].direction = Vec2(0.0f);
    EXPECT_EQ(FindProblem(surface), "wave 1 has no direction");

    surface = MakeSurface();
    surface.waves[0].length = std::numeric_limits<float32>::quiet_NaN();
    EXPECT_NE(FindProblem(surface).find("wave 0"), std::string::npos);

    surface = MakeSurface();
    surface.waves[0].steepness = 0.8f;
    EXPECT_NE(FindProblem(surface).find("steepness"), std::string::npos);

    surface = MakeSurface();
    surface.waveCount = MaxWaves + 1;
    EXPECT_NE(FindProblem(surface).find("waves"), std::string::npos);
}

TEST(WaterModuleValidation, CalmWaterIsFlat)
{
    const SurfacePoint point = EvaluateSurface(WaterSurface{}, Vec2(2.0f, -3.0f), 12.0);
    EXPECT_EQ(point.position, Vec3(2.0f, 0.0f, -3.0f));
    EXPECT_EQ(point.normal, Vec3(0.0f, 1.0f, 0.0f));
    EXPECT_EQ(point.velocity, Vec3(0.0f));
}

TEST(WaterModuleValidation, AWaveHasItsHeightLengthAndSpeed)
{
    WaterSurface surface;
    surface.waves[0] = {.direction = Vec2(1.0f, 0.0f), .amplitude = 0.5f, .length = 8.0f, .steepness = 0.0f};
    surface.waveCount = 1;
    EXPECT_NEAR(EvaluateSurface(surface, Vec2(2.0f, 0.0f), 0.0).position.y, 0.5f, 1.0e-5f);
    EXPECT_NEAR(EvaluateSurface(surface, Vec2(6.0f, 5.0f), 0.0).position.y, -0.5f, 1.0e-5f);

    // In deep water a wave of 8 m travels sqrt(g * length / 2 pi) = 3.534 m in one second.
    const float32 distance = std::sqrt(9.81f * 8.0f / 6.2831853f);
    EXPECT_NEAR(EvaluateSurface(surface, Vec2(2.0f + distance, 0.0f), 1.0).position.y, 0.5f, 1.0e-4f);
}

TEST(WaterModuleValidation, NormalAndVelocityMatchTheMovingSurface)
{
    const WaterSurface surface = MakeSurface();
    constexpr float32 Step = 0.01f;
    for (const Vec2 calm : {Vec2(0.0f, 0.0f), Vec2(1.3f, -2.1f), Vec2(-4.0f, 3.7f)})
    {
        const float64 seconds = 3.25;
        const SurfacePoint point = EvaluateSurface(surface, calm, seconds);
        const Vec3 alongX = EvaluateSurface(surface, calm + Vec2(Step, 0.0f), seconds).position -
            EvaluateSurface(surface, calm - Vec2(Step, 0.0f), seconds).position;
        const Vec3 alongZ = EvaluateSurface(surface, calm + Vec2(0.0f, Step), seconds).position -
            EvaluateSurface(surface, calm - Vec2(0.0f, Step), seconds).position;
        EXPECT_NEAR(length(point.normal - normalize(cross(alongZ, alongX))), 0.0f, 1.0e-3f);

        const Vec3 velocity = (EvaluateSurface(surface, calm, seconds + 0.01).position -
                               EvaluateSurface(surface, calm, seconds - 0.01).position) /
            0.02f;
        EXPECT_NEAR(length(point.velocity - velocity), 0.0f, 2.0e-3f);
    }
}

TEST(WaterModuleValidation, WavesStaySmoothAfterManyHours)
{
    const WaterSurface surface = MakeSurface();
    const float64 start = 1.0e6;
    for (int i = 0; i < 200; ++i)
    {
        const Vec3 before = EvaluateSurface(surface, Vec2(1.0f, 2.0f), start + i * 0.01).position;
        const Vec3 after = EvaluateSurface(surface, Vec2(1.0f, 2.0f), start + (i + 1) * 0.01).position;
        EXPECT_LT(length(after - before), 0.05f);
    }
}
} // namespace RVX::Water
