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
        EXPECT_TRUE(requirements.world.features.animation);
        EXPECT_TRUE(requirements.world.features.particles);
        EXPECT_TRUE(requirements.world.features.water);
    }

    TEST(SampleWorldRequirementsValidation, RenderShowcaseOptsOutOfSimulationAndKeepsCameraMotion)
    {
        ShowcaseRequirementsSample showcase;
        const ISample& sample = showcase;
        const SampleWorldRequirements requirements = sample.GetWorldRequirements();
        World world(requirements.world);
        const auto& config = world.GetConfig();
        EXPECT_FALSE(config.features.animation);
        EXPECT_FALSE(config.features.particles);
        EXPECT_FALSE(config.features.water);

        auto& cameras = world.GetCameraService();
        const auto camera = cameras.CreateMainCamera();
        ASSERT_TRUE(camera.IsValid());
        EXPECT_TRUE(cameras.SetPose(camera, {.position = Vec3(2.0f, 1.5f, 3.0f)}));
        EXPECT_TRUE(cameras.LookAt(camera, Vec3(3.0f, 1.5f, 3.0f)));
        EXPECT_TRUE(cameras.GetCamera(camera).has_value());

        const auto contract = sample.GetAssessmentContract();
        ASSERT_TRUE(contract.IsValid());
    }

    TEST(SampleWorldRequirementsValidation, WorldPreservesValueConfiguration)
    {
        WorldConfig config;
        config.name = "ConfiguredSampleWorld";

        World world(config);

        EXPECT_EQ(world.GetConfig().name, config.name);
        EXPECT_TRUE(world.GetSceneEcsRuntime().GetSceneRuntimeId().IsValid());
        EXPECT_EQ(world.GetCameraService().GetSceneRuntimeId(),
                  world.GetSceneEcsRuntime().GetSceneRuntimeId());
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
