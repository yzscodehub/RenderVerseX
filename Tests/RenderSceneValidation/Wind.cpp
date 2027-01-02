#include "RenderContracts/RenderFrameValidation.h"
#include "Renderer/Wind.h"

#include <gtest/gtest.h>

#include <limits>

namespace RVX
{
TEST(WindValidation, StillAirMovesNothing)
{
    EXPECT_EQ(EvaluateWind({}, 3.0), Vec4(0.0f));
    EXPECT_EQ(EvaluateWind({.strength = 1.0f}, std::numeric_limits<float64>::infinity()), Vec4(0.0f));
}

TEST(WindValidation, OnlyTheStrengthDecidesHowFarTheTipsMove)
{
    const Vec4 wind = EvaluateWind({.direction = Vec2(3.0f, 4.0f), .strength = 0.5f}, 0.0);
    EXPECT_FLOAT_EQ(wind.x, 0.6f * 0.5f * RVX_MAX_WIND_OFFSET_METERS);
    EXPECT_FLOAT_EQ(wind.y, 0.8f * 0.5f * RVX_MAX_WIND_OFFSET_METERS);
    EXPECT_FLOAT_EQ(wind.w, 1.0f);
}

TEST(WindValidation, ThePhaseStaysExactAfterHours)
{
    const RenderWindSettings wind{.strength = 1.0f};
    const float64 swing = 6.283185307179586 / 1.8;
    EXPECT_NEAR(EvaluateWind(wind, 0.5).z, 0.9f, 1.0e-6f);
    EXPECT_NEAR(EvaluateWind(wind, 0.5 + 10000.0 * swing).z, 0.9f, 1.0e-4f);
}

TEST(WindValidation, WrongSettingsAreRefused)
{
    RenderFrameSettings settings;
    EXPECT_TRUE(IsValidRenderFrameSettings(settings));
    settings.wind.strength = 1.5f;
    EXPECT_FALSE(IsValidRenderFrameSettings(settings));
    settings.wind.strength = std::numeric_limits<float32>::quiet_NaN();
    EXPECT_FALSE(IsValidRenderFrameSettings(settings));
    settings.wind = {.direction = Vec2(0.0f), .strength = 0.5f};
    EXPECT_FALSE(IsValidRenderFrameSettings(settings));
}
} // namespace RVX
