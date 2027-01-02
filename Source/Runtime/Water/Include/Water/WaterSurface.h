#pragma once

/**
 * @file WaterSurface.h
 * @brief A rectangle of moving water. Add it to an entity to get one.
 */

#include "Core/MathTypes.h"
#include "Core/Types.h"

#include <array>
#include <string>

namespace RVX::Water
{
    inline constexpr uint32 MaxWaves = 8;

    /** @brief One Gerstner wave. */
    struct Wave
    {
        /** On the ground plane, of any length but zero. */
        Vec2 direction{1.0f, 0.0f};
        float32 amplitude = 0.1f;
        /** From one crest to the next. */
        float32 length = 4.0f;
        /** Zero gives a sine wave, higher values sharper crests. All waves together reach at most 1. */
        float32 steepness = 0.2f;
        /** Factor for the speed that a wave of this length has in deep water. */
        float32 speed = 1.0f;
        float32 phase = 0.0f;
    };

    /**
     * @brief The fragment. The water lies flat at the entity, which may move it but not turn or scale it.
     *
     * Lengths are in meters, colors in the unit of the scene lights.
     */
    struct WaterSurface
    {
        static constexpr bool needsModule = true;

        Vec2 size{10.0f, 10.0f};
        /** Where the water reaches its full color. */
        float32 depth = 2.0f;
        std::array<Wave, MaxWaves> waves{};
        uint32 waveCount = 0;
        Vec3 shallowColor{0.02f, 0.24f, 0.30f};
        Vec3 deepColor{0.005f, 0.04f, 0.10f};
        Vec3 foamColor{0.92f, 0.96f, 1.0f};
        /** Light that one meter of water takes away. */
        Vec3 absorption{0.15f, 0.06f, 0.02f};
        float32 roughness = 0.08f;
        /** Small ripples on top of the waves. */
        float32 rippleStrength = 1.0f;
        /** One is real water. Zero turns an effect off, here and below. */
        float32 reflection = 1.0f;
        float32 refraction = 0.3f;
        float32 foam = 1.0f;
        /** Height above the calm water where foam begins. */
        float32 foamHeight = 0.62f;
    };

    /** @brief Says what is wrong with the values, empty if they can be used. */
    [[nodiscard]] std::string FindProblem(const WaterSurface& surface);

    /** @brief What depends on time in one wave. The shader gets the same numbers. */
    struct WaveAtTime
    {
        Vec2 direction{1.0f, 0.0f};
        float64 waveNumber = 0.0;
        float64 angularFrequency = 0.0;
        /** From minus pi to pi, exact even after hours. */
        float64 phase = 0.0;
    };
    [[nodiscard]] WaveAtTime EvaluateWave(const Wave& wave, float64 seconds);

    struct SurfacePoint
    {
        /** Relative to the entity. */
        Vec3 position{0.0f};
        Vec3 normal{0.0f, 1.0f, 0.0f};
        Vec3 velocity{0.0f};
        float32 crest = 0.0f;
    };
    /**
     * @brief Where the water is now that lies at this place when it is calm.
     *
     * Floating objects use it. The renderer evaluates the same waves on the GPU.
     */
    [[nodiscard]] SurfacePoint EvaluateSurface(const WaterSurface& surface, Vec2 calmPosition, float64 seconds);
} // namespace RVX::Water
