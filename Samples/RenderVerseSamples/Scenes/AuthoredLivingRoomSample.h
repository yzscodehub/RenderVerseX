#pragma once

#include "Samples/Sample.h"
#include "Samples/SampleEnvironmentLoader.h"
#include "Samples/SampleModelLoader.h"
#include "Scene/ECS/SceneEcsRuntime.h"

#include <optional>

namespace RVX
{
    /** Complete third-party scene: preserve hierarchy, materials and authored camera. */
    class AuthoredLivingRoomSample final : public ISample
    {
    public:
        const SampleInfo& GetInfo() const noexcept override;
        [[nodiscard]] SampleWorldRequirements GetWorldRequirements() const override
        {
            return MakeRenderShowcaseWorldRequirements();
        }
        bool Setup(SampleContext& context, std::string& error) override;
        bool BeginDeterministicEpoch(SampleContext& context, std::string& error) override;
        void Update(SampleContext& context, float) override;
        void OnInput(SampleContext&) override {}
        void AppendReport(SampleFeatureReporter& reporter) const override;
        SampleReadiness GetReadiness(const SampleRenderDiagnostics& diagnostics) const override;
        bool ValidateResult(const SampleRenderDiagnostics& diagnostics, std::string& error) const override;
        void Shutdown(SampleContext& context) override;
    private:
        friend class AuthoredLivingRoomLoadValidation;

        bool PrepareLoading(std::string& error);
        bool RequestEnvironment(ECS::SceneRuntimeId sceneId, SampleEnvironmentLoader& environments,
                                const SampleEnvironmentLoadOptions& options, std::string& error);
        bool PollLoading(ECS::SceneRuntimeId sceneId, SampleEnvironmentLoader& environments,
                         SampleModelLoader& models);
        void StopLoading(SampleEnvironmentLoader& environments, SampleModelLoader& models);

        enum class LoadPhase : uint8 { Inactive, WaitingForEnvironment, ModelRequested };
        LoadPhase m_loadPhase = LoadPhase::Inactive;
        LoadedSampleModel m_scene;
        LoadedSampleEnvironment m_environment;
        SampleRenderPath m_renderPath = SampleRenderPath::Auto;
        std::string m_failure;
        bool m_roomGI = false;
        bool m_roomGISsr = false;
        bool m_jumpAtCapture = false;
        bool m_pointBounce = false;
        std::optional<uint32> m_pointLightCount;
        uint32 m_layerSamples = 0;
        SceneECS::SceneEntityRef m_blueLight{};
        uint32 m_motionTick = 0;
        uint32 m_lightUpdates = 0;
        bool m_motionActive = false;
        bool m_localIrradiancePreferred = false;
        bool m_localIrradianceEnabled = false;
        mutable bool m_localIrradianceVerified = false;
        uint32 m_diagnosticView = 0;
        bool m_giEnabled = false;
        mutable bool m_giVerified = false;
        mutable uint64 m_giFrame = 0;
        mutable uint32 m_giRays = 0;
    };
}
