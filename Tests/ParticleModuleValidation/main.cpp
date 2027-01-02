#include "Emitter/ParticleSimulation.h"
#include "Features/TransparentDrawQueue.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <limits>

namespace RVX::Particle
{
namespace
{
    [[nodiscard]] ParticleEmitter MakeEmitter()
    {
        ParticleEmitter emitter;
        emitter.rate = 50.0f;
        emitter.lifetime = Vec2(1.0f, 2.0f);
        emitter.turbulence = 1.0f;
        emitter.stages[0] = {.time = 0.0f, .size = 0.2f, .opacity = 0.0f, .color = Vec3(1.0f, 0.0f, 0.0f)};
        emitter.stages[1] = {.time = 0.5f, .size = 0.6f, .opacity = 1.0f, .color = Vec3(0.0f, 1.0f, 0.0f)};
        emitter.stageCount = 2;
        return emitter;
    }

    /** Standing still at the origin: no start velocity, no spread and nothing that pushes. */
    [[nodiscard]] ParticleEmitter MakeStillEmitter()
    {
        ParticleEmitter emitter = MakeEmitter();
        emitter.spawnSize = Vec3(0.0f);
        emitter.velocity = Vec3(0.0f);
        emitter.velocitySpread = Vec3(0.0f);
        emitter.turbulence = 0.0f;
        return emitter;
    }
} // namespace

TEST(ParticleModuleValidation, WrongValuesAreNamed)
{
    EXPECT_EQ(FindProblem(ParticleEmitter{}), "");
    EXPECT_EQ(FindProblem(MakeEmitter()), "");

    ParticleEmitter emitter = MakeEmitter();
    emitter.maxParticles = MaxParticles + 1;
    EXPECT_NE(FindProblem(emitter).find("number"), std::string::npos);

    emitter = MakeEmitter();
    emitter.lifetime = Vec2(2.0f, 1.0f);
    EXPECT_NE(FindProblem(emitter).find("lifetime"), std::string::npos);

    emitter = MakeEmitter();
    emitter.velocity.x = std::numeric_limits<float32>::quiet_NaN();
    EXPECT_NE(FindProblem(emitter).find("velocity"), std::string::npos);

    emitter = MakeEmitter();
    emitter.stageCount = MaxStages + 1;
    EXPECT_NE(FindProblem(emitter).find("stages"), std::string::npos);

    emitter = MakeEmitter();
    emitter.stages[1].time = 0.0f;
    EXPECT_NE(FindProblem(emitter).find("stage 1"), std::string::npos);
}

TEST(ParticleModuleValidation, TheLookIsMixedBetweenStages)
{
    const ParticleEmitter emitter = MakeEmitter();
    EXPECT_FLOAT_EQ(EvaluateStages(emitter, 0.0f).size, 0.2f);
    const ParticleStage between = EvaluateStages(emitter, 0.25f);
    EXPECT_FLOAT_EQ(between.size, 0.4f);
    EXPECT_FLOAT_EQ(between.opacity, 0.5f);
    EXPECT_FLOAT_EQ(between.color.x, 0.5f);
    EXPECT_FLOAT_EQ(EvaluateStages(emitter, 1.0f).size, 0.6f);
}

TEST(ParticleModuleValidation, TheSameInputGivesTheSameParticles)
{
    const ParticleEmitter emitter = MakeEmitter();
    ParticleSimulation first(emitter.seed);
    ParticleSimulation second(emitter.seed);
    ParticleSimulation other(emitter.seed + 1);
    for (int i = 0; i < 180; ++i)
    {
        first.Advance(emitter, Mat4(1.0f), 1.0f / 60.0f);
        second.Advance(emitter, Mat4(1.0f), 1.0f / 60.0f);
        other.Advance(emitter, Mat4(1.0f), 1.0f / 60.0f);
    }
    const auto a = first.Capture(emitter);
    const auto b = second.Capture(emitter);
    const auto c = other.Capture(emitter);
    ASSERT_FALSE(a->empty());
    ASSERT_EQ(a->size(), b->size());
    EXPECT_EQ(std::memcmp(a->data(), b->data(), a->size() * sizeof(ParticleInstance)), 0);
    EXPECT_NE(a->front().position, c->front().position);
}

TEST(ParticleModuleValidation, RateAndLifetimeDecideHowManyThereAre)
{
    ParticleEmitter emitter = MakeEmitter();
    emitter.lifetime = Vec2(1.0f, 1.0f);
    ParticleSimulation simulation(1);
    simulation.Advance(emitter, Mat4(1.0f), 5.0f);
    // 50 in a second, and each lives for one second.
    EXPECT_NEAR(static_cast<float32>(simulation.GetCount()), 50.0f, 2.0f);

    emitter.maxParticles = 20;
    ParticleSimulation limited(1);
    limited.Advance(emitter, Mat4(1.0f), 5.0f);
    EXPECT_LE(limited.GetCount(), 20u);

    emitter.rate = 0.0f;
    simulation.Advance(emitter, Mat4(1.0f), 1.1f);
    EXPECT_EQ(simulation.GetCount(), 0u);
}

TEST(ParticleModuleValidation, ParticlesFollowVelocityAndAcceleration)
{
    ParticleEmitter emitter = MakeStillEmitter();
    emitter.velocity = Vec3(2.0f, 0.0f, 0.0f);
    emitter.acceleration = Vec3(0.0f, -10.0f, 0.0f);
    ParticleSimulation simulation(1);
    // Turned by a quarter around Y, x becomes -z.
    const Mat4 transform = glm::translate(Mat4(1.0f), Vec3(5.0f, 0.0f, 0.0f)) *
        glm::rotate(Mat4(1.0f), radians(90.0f), Vec3(0.0f, 1.0f, 0.0f));
    simulation.Advance(emitter, transform, 0.9f);
    for (const ParticleInstance& particle : *simulation.Capture(emitter))
    {
        EXPECT_NEAR(particle.position.x, 5.0f, 1.0e-4f);
        EXPECT_NEAR(particle.position.z, -2.0f * particle.age, 1.0e-3f);
        EXPECT_NEAR(particle.position.y, -5.0f * particle.age * particle.age, 0.2f);
    }
}

TEST(ParticleModuleValidation, ParticlesLeaveEvenlyAndNotInClumps)
{
    ParticleEmitter emitter = MakeStillEmitter();
    emitter.rate = 300.0f;
    emitter.lifetime = Vec2(5.0f, 5.0f);
    ParticleSimulation simulation(1);
    for (int i = 0; i < 10; ++i)
    {
        simulation.Advance(emitter, Mat4(1.0f), 1.0f / 30.0f);
    }
    const auto instances = simulation.Capture(emitter);
    std::vector<float32> ages;
    for (const ParticleInstance& particle : *instances)
    {
        ages.push_back(particle.age);
    }
    std::ranges::sort(ages);
    ASSERT_GT(ages.size(), 50u);
    for (size_t i = 1; i < ages.size(); ++i)
    {
        EXPECT_NEAR(ages[i] - ages[i - 1], 1.0f / 300.0f, 1.0e-3f);
    }
}

TEST(TransparentDrawQueueValidation, DrawsComeBeforeTheMeshesInFrontOfThem)
{
    std::vector<TransparentDraw> draws(1);
    draws[0].viewDepth = 5.0f;
    const TransparentDrawQueue queue(std::move(draws), {}, {});
    RenderDrawItem mesh;
    mesh.viewSpaceDepth = 7.0f;
    EXPECT_FALSE(queue.HasDrawBehind(mesh));
    mesh.viewSpaceDepth = 3.0f;
    EXPECT_TRUE(queue.HasDrawBehind(mesh));
    // A priority counts more than the distance.
    mesh.translucencySortPriority = -1;
    EXPECT_FALSE(queue.HasDrawBehind(mesh));
    mesh.viewSpaceDepth = 7.0f;
    mesh.translucencySortPriority = 1;
    EXPECT_TRUE(queue.HasDrawBehind(mesh));
}
} // namespace RVX::Particle
