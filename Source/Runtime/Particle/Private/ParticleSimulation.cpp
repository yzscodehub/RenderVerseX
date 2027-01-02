#include "ParticleSimulation.h"

#include <algorithm>
#include <cmath>

namespace RVX::Particle
{
namespace
{
    constexpr float32 LongestStep = 1.0f / 30.0f;

    /** Flow without sources or drains, so that particles swirl but do not pile up. */
    [[nodiscard]] Vec3 EvaluateSwirl(const Vec3& position, float32 time)
    {
        const Vec3 p = position + Vec3(0.31f, 0.17f, 0.23f) * time;
        const Vec3 coarse(std::sin(p.z) + std::cos(p.y), std::sin(p.x) + std::cos(p.z), std::sin(p.y) + std::cos(p.x));
        const Vec3 q = p * 2.17f + Vec3(1.7f, 4.1f, 2.9f);
        const Vec3 fine(std::sin(q.z) + std::cos(q.y), std::sin(q.x) + std::cos(q.z), std::sin(q.y) + std::cos(q.x));
        return coarse * 0.5f + fine * 0.25f;
    }

    [[nodiscard]] uint32 PackColor(const Vec3& color)
    {
        const auto toBits = [](float32 value)
        { return static_cast<uint32>(std::lround(std::clamp(value, 0.0f, 1.0f) * 1023.0f)); };
        return toBits(color.x) | toBits(color.y) << 10 | toBits(color.z) << 20;
    }
} // namespace

std::string FindProblem(const ParticleEmitter& emitter)
{
    const auto isPositive = [](float32 value) { return std::isfinite(value) && value >= 0.0f; };
    const auto isFinite = [](const Vec3& value)
    { return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z); };
    const auto isColor = [&](const Vec3& value)
    { return isPositive(value.x) && isPositive(value.y) && isPositive(value.z); };

    if (emitter.maxParticles == 0 || emitter.maxParticles > MaxParticles)
    {
        return "the number of particles goes from 1 to " + std::to_string(MaxParticles);
    }
    if (!isPositive(emitter.rate) || !isPositive(emitter.warmup) || emitter.warmup > 60.0f)
    {
        return "the rate cannot be negative, and the warm-up goes from 0 to 60 seconds";
    }
    if (!isPositive(emitter.lifetime.x) || emitter.lifetime.x <= 0.0f || !isPositive(emitter.lifetime.y) ||
        emitter.lifetime.y < emitter.lifetime.x)
    {
        return "the lifetime needs a shortest and a longest value above zero";
    }
    if (!isColor(emitter.spawnSize) || !isFinite(emitter.velocity) || !isFinite(emitter.velocitySpread) ||
        !isFinite(emitter.acceleration))
    {
        return "the start size, velocity or acceleration is not usable";
    }
    if (!isPositive(emitter.drag) || !isPositive(emitter.turbulence) || !isPositive(emitter.turbulenceSize) ||
        emitter.turbulenceSize <= 0.0f || !isPositive(emitter.spin) || !isPositive(emitter.softness) ||
        !isPositive(emitter.stretch))
    {
        return "drag, turbulence, spin, softness and stretch cannot be negative";
    }
    if (!isPositive(emitter.sizeSpread) || emitter.sizeSpread > 1.0f || !isPositive(emitter.detail) ||
        emitter.detail > 1.0f)
    {
        return "the spread of the size and the detail go from 0 to 1";
    }
    if (emitter.stageCount == 0 || emitter.stageCount > MaxStages)
    {
        return "there must be 1 to " + std::to_string(MaxStages) + " stages";
    }
    for (uint32 i = 0; i < emitter.stageCount; ++i)
    {
        const ParticleStage& stage = emitter.stages[i];
        const std::string name = "stage " + std::to_string(i);
        if (!isPositive(stage.time) || stage.time > 1.0f || (i > 0 && stage.time <= emitter.stages[i - 1].time))
        {
            return name + " is not between the one before and 1";
        }
        if (!isPositive(stage.size) || !isPositive(stage.opacity) || stage.opacity > 1.0f || !isColor(stage.color) ||
            !isColor(stage.emission))
        {
            return name + " has a negative value, or an opacity above 1";
        }
    }
    return "";
}

ParticleStage EvaluateStages(const ParticleEmitter& emitter, float32 time)
{
    const auto begin = emitter.stages.begin();
    const auto end = begin + emitter.stageCount;
    const auto next = std::find_if(begin, end, [time](const ParticleStage& stage) { return stage.time > time; });
    if (next == begin)
    {
        return *begin;
    }
    const ParticleStage& from = *(next - 1);
    if (next == end)
    {
        return from;
    }
    const float32 along = (time - from.time) / (next->time - from.time);
    return {.time = time,
            .size = glm::mix(from.size, next->size, along),
            .opacity = glm::mix(from.opacity, next->opacity, along),
            .color = glm::mix(from.color, next->color, along),
            .emission = glm::mix(from.emission, next->emission, along)};
}

ParticleSimulation::ParticleSimulation(uint32 seed) : m_random(0x9e3779b97f4a7c15ull * (uint64{seed} + 1)) {}

void ParticleSimulation::Advance(const ParticleEmitter& emitter, const Mat4& transform, float32 seconds)
{
    if (!(seconds > 0.0f))
    {
        return;
    }
    const auto steps = static_cast<uint32>(std::ceil(seconds / LongestStep));
    for (uint32 i = 0; i < steps; ++i)
    {
        Step(emitter, transform, seconds / static_cast<float32>(steps));
    }
}

void ParticleSimulation::Step(const ParticleEmitter& emitter, const Mat4& transform, float32 seconds)
{
    m_time += seconds;
    for (size_t i = 0; i < m_particles.size();)
    {
        Particle& particle = m_particles[i];
        Move(emitter, particle, seconds);
        if (particle.age >= particle.lifetime)
        {
            particle = m_particles.back();
            m_particles.pop_back();
            continue;
        }
        ++i;
    }

    // Spread the new particles over the step, or they would leave in clumps.
    m_toSpawn += emitter.rate * seconds;
    while (m_toSpawn >= 1.0f)
    {
        m_toSpawn -= 1.0f;
        if (m_particles.size() < emitter.maxParticles)
        {
            Spawn(emitter, transform, std::min(m_toSpawn / emitter.rate, seconds));
        }
    }
}

void ParticleSimulation::Move(const ParticleEmitter& emitter, Particle& particle, float32 seconds) const
{
    Vec3 acceleration = emitter.acceleration;
    if (emitter.turbulence > 0.0f)
    {
        // Wrapped after an hour, so that the swirls stay exact.
        const auto time = static_cast<float32>(std::fmod(m_time, 3600.0));
        acceleration += emitter.turbulence * EvaluateSwirl(particle.position / emitter.turbulenceSize, time);
    }
    particle.velocity = (particle.velocity + acceleration * seconds) * std::exp(-emitter.drag * seconds);
    particle.position += particle.velocity * seconds;
    particle.rotation += particle.spin * seconds;
    particle.age += seconds;
}

void ParticleSimulation::Spawn(const ParticleEmitter& emitter, const Mat4& transform, float32 age)
{
    // Evenly inside a ball: a random direction, and more room further out.
    const float32 height = RandomSigned();
    const float32 angle = Random() * 6.2831853f;
    const float32 ring = std::sqrt(std::max(1.0f - height * height, 0.0f));
    const Vec3 inBall = Vec3(ring * std::cos(angle), height, ring * std::sin(angle)) * std::cbrt(Random());
    const float32 x = RandomSigned();
    const float32 y = RandomSigned();
    const float32 z = RandomSigned();

    Particle particle;
    particle.position = Vec3(transform * Vec4(inBall * emitter.spawnSize * 0.5f, 1.0f));
    particle.velocity = Vec3(transform * Vec4(emitter.velocity + emitter.velocitySpread * Vec3(x, y, z), 0.0f));
    particle.lifetime = glm::mix(emitter.lifetime.x, emitter.lifetime.y, Random());
    particle.rotation = Random() * 6.2831853f;
    particle.spin = RandomSigned() * emitter.spin;
    particle.random = Random();
    particle.scale = 1.0f + RandomSigned() * emitter.sizeSpread;
    Move(emitter, particle, age);
    m_particles.push_back(particle);
}

std::shared_ptr<const std::vector<ParticleInstance>> ParticleSimulation::Capture(const ParticleEmitter& emitter) const
{
    auto instances = std::make_shared<std::vector<ParticleInstance>>();
    instances->reserve(m_particles.size());
    for (const Particle& particle : m_particles)
    {
        const float32 life = particle.age / particle.lifetime;
        const ParticleStage look = EvaluateStages(emitter, life);
        instances->push_back({.position = particle.position,
                              .size = look.size * particle.scale,
                              .emission = look.emission,
                              .opacity = look.opacity,
                              .stretch = particle.velocity * emitter.stretch,
                              .rotation = particle.rotation,
                              .color = PackColor(look.color),
                              .random = particle.random,
                              .age = particle.age,
                              .life = life});
    }
    return instances;
}

float32 ParticleSimulation::Random()
{
    // SplitMix64. The standard distributions may differ between compilers.
    uint64 value = m_random += 0x9e3779b97f4a7c15ull;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
    return static_cast<float32>((value ^ (value >> 31)) >> 40) * 0x1.0p-24f;
}
} // namespace RVX::Particle
