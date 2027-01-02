#include "Samples/Sample.h"
#include "World/World.h"

#include <gtest/gtest.h>

#include <algorithm>

namespace RVX
{
    namespace
    {
        class DefaultRequirementsSample : public ISample
        {
        public:
            const SampleInfo& GetInfo() const noexcept override { return m_info; }
            bool Setup(SampleContext&, std::string&) override { return true; }
            void Update(SampleContext&, float) override {}
            void OnInput(SampleContext&) override {}
            void AppendReport(SampleFeatureReporter&) const override {}
            void Shutdown(SampleContext&) override {}

        private:
            SampleInfo m_info{};
        };

        class ShowcaseRequirementsSample final : public DefaultRequirementsSample
        {
        public:
            SampleWorldRequirements GetWorldRequirements() const override
            {
                return MakeRenderShowcaseWorldRequirements();
            }
        };
    } // namespace

    TEST(SampleWorldRequirementsValidation, DefaultSampleRequestsOnePureEcsWorld)
    {
        DefaultRequirementsSample sample;
        const SampleWorldRequirements requirements = sample.GetWorldRequirements();

        EXPECT_EQ(requirements.world.name, "World");
        EXPECT_GT(requirements.world.physics.fixedTimeStep, 0.0f);
        EXPECT_TRUE(requirements.world.features.physics);
        EXPECT_TRUE(requirements.world.features.animation);
        EXPECT_TRUE(requirements.world.features.particles);
        EXPECT_TRUE(requirements.world.features.water);
        EXPECT_TRUE(requirements.world.features.terrain);
    }

    TEST(SampleWorldRequirementsValidation, RenderShowcaseOptsOutOfSimulationAndKeepsCameraMotion)
    {
        ShowcaseRequirementsSample showcase;
        const ISample& sample = showcase;
        const SampleWorldRequirements requirements = sample.GetWorldRequirements();
        World world(requirements.world);
        const auto& config = world.GetConfig();
        EXPECT_FALSE(config.features.physics);
        EXPECT_FALSE(config.features.animation);
        EXPECT_FALSE(config.features.particles);
        EXPECT_FALSE(config.features.water);
        EXPECT_FALSE(config.features.terrain);
        EXPECT_FLOAT_EQ(config.physics.fixedTimeStep, WorldConfig{}.physics.fixedTimeStep);

        auto& cameras = world.GetCameraService();
        const auto camera = cameras.CreateMainCamera();
        ASSERT_TRUE(camera.IsValid());
        EXPECT_TRUE(cameras.SetPose(camera, {.position = Vec3(2.0f, 1.5f, 3.0f)}));
        EXPECT_TRUE(cameras.LookAt(camera, Vec3(3.0f, 1.5f, 3.0f)));
        EXPECT_TRUE(cameras.GetCamera(camera).has_value());

        const auto contract = sample.GetAssessmentContract();
        ASSERT_TRUE(contract.IsValid());
        EXPECT_EQ(contract.revision, MakeDefaultSampleAssessmentContract(false).revision);
        EXPECT_TRUE(std::any_of(contract.metrics.begin(), contract.metrics.end(),
            [](const AssessmentMetric& metric)
            {
                return metric.code.GetValue() == "WORLD.PHYSICS_DISABLED";
            }));
    }

    TEST(SampleWorldRequirementsValidation, WorldPreservesValueConfiguration)
    {
        WorldConfig config;
        config.name = "ConfiguredSampleWorld";
        config.physics.gravity = Vec3(1.0f, -2.0f, 3.0f);
        config.physics.fixedTimeStep = 1.0f / 120.0f;

        World world(config);

        EXPECT_EQ(world.GetConfig().name, config.name);
        EXPECT_EQ(world.GetConfig().physics.gravity, config.physics.gravity);
        EXPECT_FLOAT_EQ(world.GetConfig().physics.fixedTimeStep,
                        config.physics.fixedTimeStep);
        EXPECT_TRUE(world.GetSceneEcsRuntime().GetSceneRuntimeId().IsValid());
        EXPECT_EQ(world.GetCameraService().GetSceneRuntimeId(),
                  world.GetSceneEcsRuntime().GetSceneRuntimeId());
    }

    TEST(SampleWorldRequirementsValidation, DisabledPhysicsRequiresExplicitLiveWorldEvidence)
    {
        const auto enabled = MakeDefaultSampleAssessmentContract();
        const auto disabled = MakeDefaultSampleAssessmentContract(false);
        auto requiresMetric = [](const SampleAssessmentContract& contract, const char* code)
        {
            return std::any_of(contract.metrics.begin(), contract.metrics.end(),
                [code](const AssessmentMetric& value) { return value.code.GetValue() == code; });
        };
        EXPECT_TRUE(enabled.IsValid());
        EXPECT_TRUE(disabled.IsValid());
        EXPECT_NE(enabled.revision, disabled.revision);
        for (const char* code : {"PHYSICS.BODY_COUNT", "PHYSICS.FIXED_STEPS"})
        {
            EXPECT_TRUE(requiresMetric(enabled, code));
            EXPECT_FALSE(requiresMetric(disabled, code));
        }
        EXPECT_FALSE(requiresMetric(enabled, "WORLD.PHYSICS_DISABLED"));
        EXPECT_TRUE(requiresMetric(disabled, "WORLD.PHYSICS_DISABLED"));
        EXPECT_TRUE(requiresMetric(disabled, "ENGINE.SHUTDOWN_CLEAN"));
        EXPECT_TRUE(requiresMetric(disabled, "RESOURCE.SHUTDOWN_CLEAN"));
    }

    TEST(SampleWorldRequirementsValidation, WorldsHaveDistinctSceneRuntimeIdentity)
    {
        World first(WorldConfig{.name = "First"});
        World second(WorldConfig{.name = "Second"});

        EXPECT_NE(first.GetSceneEcsRuntime().GetSceneRuntimeId(),
                  second.GetSceneEcsRuntime().GetSceneRuntimeId());
    }

    TEST(SampleWorldRequirementsValidation, CameraIdentityIsSceneQualified)
    {
        World first(WorldConfig{.name = "First"});
        World second(WorldConfig{.name = "Second"});

        const WorldECS::WorldEcsCameraRef camera =
            first.GetCameraService().CreateMainCamera();
        ASSERT_TRUE(camera.IsValid());
        EXPECT_EQ(camera.sceneRuntimeId,
                  first.GetSceneEcsRuntime().GetSceneRuntimeId());
        EXPECT_FALSE(second.GetCameraService().Activate(camera));
    }
} // namespace RVX
