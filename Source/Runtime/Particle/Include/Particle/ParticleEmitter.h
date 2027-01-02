#pragma once

/**
 * @file ParticleEmitter.h
 * @brief A source of fire, smoke, sparks or dust. Add it to an entity to get one.
 */

#include "Core/MathTypes.h"
#include "Core/Types.h"

#include <array>
#include <string>

namespace RVX::Particle
{
    inline constexpr uint32 MaxStages = 4;
    inline constexpr uint32 MaxParticles = 4096;

    /** @brief How a particle looks at one point of its life. Between two stages the values are mixed. */
    struct ParticleStage
    {
        /** From 0 at the start to 1 at the end. */
        float32 time = 0.0f;
        /** Diameter in meters. */
        float32 size = 0.5f;
        /** How much of what lies behind is covered. Zero is pure light, like fire. */
        float32 opacity = 0.0f;
        /** The share of light that is reflected. */
        Vec3 color{0.5f};
        /** The light the particle gives off itself, in the unit of the scene lights. */
        Vec3 emission{0.0f};
    };

    /**
     * @brief The fragment. Directions and sizes follow the rotation of the entity, lengths are in meters.
     *
     * Particles that have left the emitter no longer move with it.
     */
    struct ParticleEmitter
    {
        static constexpr bool needsModule = true;

        uint32 maxParticles = 256;
        /** New particles in one second. Set it to zero to let the effect run out. */
        float32 rate = 30.0f;
        /** The shortest and the longest life, in seconds. */
        Vec2 lifetime{1.0f, 2.0f};
        /** Particles start inside an ellipsoid of this size. */
        Vec3 spawnSize{0.2f};
        Vec3 velocity{0.0f, 1.0f, 0.0f};
        /** Every particle differs from the velocity by up to this much. */
        Vec3 velocitySpread{0.2f};
        /** Gravity pulls down, heat lifts up. Does not turn with the entity. */
        Vec3 acceleration{0.0f};
        /** The share of its speed that a particle loses in one second. */
        float32 drag = 0.0f;
        /** Acceleration by swirling air, and the size of the swirls. */
        float32 turbulence = 0.0f;
        float32 turbulenceSize = 1.0f;
        /** Draws a particle out along its way, as far as it flies in this many seconds. */
        float32 stretch = 0.0f;
        /** The fastest turn in radians per second, to either side. */
        float32 spin = 0.5f;
        /** The sizes of the particles differ by up to this share. */
        float32 sizeSpread = 0.2f;
        std::array<ParticleStage, MaxStages> stages{};
        uint32 stageCount = 1;
        /** Zero is a smooth ball, one is torn to shreds. */
        float32 detail = 0.5f;
        /** Particles fade over this distance before they touch something. */
        float32 softness = 0.3f;
        /** Seconds that have already passed when the effect appears. */
        float32 warmup = 0.0f;
        uint32 seed = 1;
    };

    /** @brief Says what is wrong with the values, empty if they can be used. */
    [[nodiscard]] std::string FindProblem(const ParticleEmitter& emitter);

    /** @brief The look at a time from 0 to 1. */
    [[nodiscard]] ParticleStage EvaluateStages(const ParticleEmitter& emitter, float32 time);
} // namespace RVX::Particle
