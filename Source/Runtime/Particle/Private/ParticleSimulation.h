#pragma once

/**
 * @file ParticleSimulation.h
 * @brief Moves the particles of one emitter. The same input always gives the same result.
 */

#include "Particle/ParticleEmitter.h"

#include <memory>
#include <vector>

namespace RVX::Particle
{
    /** @brief The layout of Particle in Particles.hlsl. */
    struct ParticleInstance
    {
        Vec3 position{0.0f};
        float32 size = 0.0f;
        Vec3 emission{0.0f};
        float32 opacity = 0.0f;
        /** How far the particle is drawn out, and where to. */
        Vec3 stretch{0.0f};
        float32 rotation = 0.0f;
        /** Three times 10 bits. */
        uint32 color = 0;
        /** From 0 to 1, tells the particles apart. */
        float32 random = 0.0f;
        float32 age = 0.0f;
        /** The share of its life that is over. */
        float32 life = 0.0f;
    };
    static_assert(sizeof(ParticleInstance) == 64);

    class ParticleSimulation final
    {
    public:
        explicit ParticleSimulation(uint32 seed);

        void Advance(const ParticleEmitter& emitter, const Mat4& transform, float32 seconds);
        [[nodiscard]] std::shared_ptr<const std::vector<ParticleInstance>> Capture(
            const ParticleEmitter& emitter) const;
        [[nodiscard]] size_t GetCount() const { return m_particles.size(); }

    private:
        struct Particle
        {
            Vec3 position{0.0f};
            Vec3 velocity{0.0f};
            float32 age = 0.0f;
            float32 lifetime = 1.0f;
            float32 rotation = 0.0f;
            float32 spin = 0.0f;
            float32 random = 0.0f;
            float32 scale = 1.0f;
        };

        void Step(const ParticleEmitter& emitter, const Mat4& transform, float32 seconds);
        void Move(const ParticleEmitter& emitter, Particle& particle, float32 seconds) const;
        void Spawn(const ParticleEmitter& emitter, const Mat4& transform, float32 age);
        /** From 0 to 1. */
        [[nodiscard]] float32 Random();
        /** From -1 to 1. */
        [[nodiscard]] float32 RandomSigned() { return Random() * 2.0f - 1.0f; }

        std::vector<Particle> m_particles;
        uint64 m_random = 0;
        float64 m_time = 0.0;
        /** The part of a particle that did not fit into the last step. */
        float32 m_toSpawn = 0.0f;
    };
} // namespace RVX::Particle
