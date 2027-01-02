#pragma once

#include "Samples/Sample.h"
#include "Samples/SampleEnvironmentLoader.h"
#include "Samples/SampleModelLoader.h"
#include "Scene/ECS/Fragments.h"
#include "Scene/ECS/RenderFragments.h"

namespace RVX
{
    class BistroShowcaseSample final : public ISample
    {
    public:
        const SampleInfo& GetInfo() const noexcept override;
        [[nodiscard]] SampleWorldRequirements GetWorldRequirements() const override
        {
            return MakeRenderShowcaseWorldRequirements();
        }
        bool Setup(SampleContext& context, std::string& outError) override;
        bool BeginDeterministicEpoch(SampleContext& context, std::string& outError) override;
        void Update(SampleContext& context, float deltaTime) override;
        void OnInput(SampleContext&) override {}
        void AppendReport(SampleFeatureReporter& reporter) const override;
        SampleReadiness GetReadiness(const SampleRenderDiagnostics& diagnostics) const override;
        bool ValidateResult(const SampleRenderDiagnostics& diagnostics, std::string& outError) const override;
        void Shutdown(SampleContext& context) override;

    private:
        struct RigidTarget
        {
            SceneECS::SceneEntityRef actor;
            SceneECS::SceneEntityRef group;
            SceneECS::SceneEntityRef leaf;
            SceneECS::LocalTransform base;
            Vec3 offset{0.0f};
            uint32 mesh = 0;
            uint32 material = 0;
        };

        struct MixedWorld
        {
            RigidTarget sign;
            RigidTarget chair;
            SceneECS::SceneEntityRef lamp;
            SceneECS::Light lampBase;
            ResourceSceneAdapters::EcsModelAssetLoadRef request;
            uint32 tick = 0;
            bool required = false;
            bool armed = false;
        };

        bool BindTarget(SampleContext& context, RigidTarget& target, const char* name,
                        const Vec3& position, const Vec3& offset, uint32 mesh, uint32 material);
        bool CheckTarget(const SampleContext& context, const RigidTarget& target, uint32 step) const;
        bool CheckLamp(const SampleContext& context, bool enabled) const;
        bool AdvanceMixedWorld(SampleContext& context, float deltaTime);

        MixedWorld m_mixed;
        LoadedSampleModel m_bistro;
        LoadedSampleEnvironment m_environment;
        SampleRenderPath m_renderPath = SampleRenderPath::Auto;
        std::string m_failure;
    };
}
