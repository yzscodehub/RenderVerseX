#include "Water/WaterSurface.h"

#include <algorithm>
#include <cmath>

namespace RVX::Water
{
namespace
{
    constexpr float64 TwoPi = 6.28318530717958647692;
    constexpr float64 Gravity = 9.81;

    template<typename... Values>
    [[nodiscard]] bool AreFinite(Values... values)
    {
        return (std::isfinite(values) && ...);
    }
} // namespace

std::string FindProblem(const WaterSurface& surface)
{
    const auto isColor = [](const Vec3& color)
    { return AreFinite(color.x, color.y, color.z) && color.x >= 0.0f && color.y >= 0.0f && color.z >= 0.0f; };
    const auto isFactor = [](float32 value) { return value >= 0.0f && value <= 1.0f; };
    const auto isPositive = [](float32 value) { return std::isfinite(value) && value >= 0.0f; };

    if (!AreFinite(surface.size.x, surface.size.y, surface.depth) || surface.size.x <= 0.0f || surface.size.y <= 0.0f ||
        surface.depth <= 0.0f)
    {
        return "size and depth must be larger than zero";
    }
    if (!isColor(surface.shallowColor) || !isColor(surface.deepColor) || !isColor(surface.foamColor) ||
        !isColor(surface.absorption))
    {
        return "colors and absorption cannot be negative";
    }
    if (!isFactor(surface.roughness) || !isFactor(surface.reflection))
    {
        return "roughness and reflection go from 0 to 1";
    }
    if (!isPositive(surface.rippleStrength) || !isPositive(surface.refraction) || !isPositive(surface.foam) ||
        !isPositive(surface.foamHeight))
    {
        return "ripples, refraction and foam cannot be negative";
    }
    if (surface.waveCount > MaxWaves)
    {
        return "there are more than " + std::to_string(MaxWaves) + " waves";
    }
    float32 steepness = 0.0f;
    for (uint32 i = 0; i < surface.waveCount; ++i)
    {
        const Wave& wave = surface.waves[i];
        const std::string name = "wave " + std::to_string(i);
        if (!AreFinite(wave.direction.x, wave.direction.y, wave.phase) || dot(wave.direction, wave.direction) < 1.0e-8f)
        {
            return name + " has no direction";
        }
        if (!isPositive(wave.amplitude) || !isPositive(wave.speed) || !isPositive(wave.steepness) ||
            !std::isfinite(wave.length) || wave.length <= 0.0f)
        {
            return name + " needs a length, and no value may be negative";
        }
        steepness += wave.steepness;
    }
    // The surface cuts through itself beyond that.
    return steepness > 1.0f ? "the steepness of all waves together is more than 1" : "";
}

WaveAtTime EvaluateWave(const Wave& wave, float64 seconds)
{
    WaveAtTime result;
    result.direction = normalize(wave.direction);
    result.waveNumber = TwoPi / static_cast<float64>(wave.length);
    result.angularFrequency = std::sqrt(Gravity * result.waveNumber) * static_cast<float64>(wave.speed);
    // Every wave has its own period. Reducing the time by it first keeps the phase exact.
    const float64 time = result.angularFrequency > 0.0 ? std::remainder(seconds, TwoPi / result.angularFrequency) : 0.0;
    result.phase = std::remainder(static_cast<float64>(wave.phase) - result.angularFrequency * time, TwoPi);
    return result;
}

SurfacePoint EvaluateSurface(const WaterSurface& surface, Vec2 calmPosition, float64 seconds)
{
    SurfacePoint point;
    point.position = Vec3(calmPosition.x, 0.0f, calmPosition.y);
    Vec3 tangentX(1.0f, 0.0f, 0.0f);
    Vec3 tangentZ(0.0f, 0.0f, 1.0f);
    for (uint32 i = 0; i < surface.waveCount; ++i)
    {
        const Wave& wave = surface.waves[i];
        const WaveAtTime now = EvaluateWave(wave, seconds);
        const Vec2 direction = now.direction;
        const float64 along =
            static_cast<float64>(direction.x) * calmPosition.x + static_cast<float64>(direction.y) * calmPosition.y;
        const float64 phase = now.waveNumber * along + now.phase;
        const auto sine = static_cast<float32>(std::sin(phase));
        const auto cosine = static_cast<float32>(std::cos(phase));
        const auto waveNumber = static_cast<float32>(now.waveNumber);
        const float32 reach = wave.steepness / waveNumber;
        const float32 slope = wave.amplitude * waveNumber * cosine;
        const float32 pinch = wave.steepness * sine;

        point.position += Vec3(direction.x * reach * cosine, wave.amplitude * sine, direction.y * reach * cosine);
        tangentX += Vec3(-direction.x * direction.x * pinch, direction.x * slope, -direction.x * direction.y * pinch);
        tangentZ += Vec3(-direction.x * direction.y * pinch, direction.y * slope, -direction.y * direction.y * pinch);
        const auto frequency = static_cast<float32>(now.angularFrequency);
        point.velocity +=
            frequency * Vec3(direction.x * reach * sine, -wave.amplitude * cosine, direction.y * reach * sine);
        point.crest += std::max(wave.amplitude * sine, 0.0f);
    }
    point.normal = normalize(cross(tangentZ, tangentX));
    return point;
}
} // namespace RVX::Water
