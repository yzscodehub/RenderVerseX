#pragma once

#include "Samples/Sample.h"
#include "Samples/SampleEnvironmentLoader.h"
#include "Samples/SampleModelLoader.h"

#include <array>
#include <string>
#include <vector>

namespace RVX
{
    struct SampleShowcaseDefinition;

    class RoadsideStationSample final : public ISample
    {
    public:
        const SampleInfo& GetInfo() const noexcept override;
        [[nodiscard]] SampleWorldRequirements GetWorldRequirements() const override
        {
            return MakeRenderShowcaseWorldRequirements();
        }
        bool Setup(SampleContext& context, std::string& outError) override;
        bool BeginDeterministicEpoch(SampleContext& context, std::string& outError) override;
        bool ControlsCameraPose() const noexcept override;
        void OnInput(SampleContext& context) override;
        void Update(SampleContext& context, float deltaTime) override;
        SampleReadiness GetReadiness(const SampleRenderDiagnostics& diagnostics) const override;
        bool ValidateResult(const SampleRenderDiagnostics& diagnostics, std::string& outError) const override;
        void AppendReport(SampleFeatureReporter& reporter) const override;
        void Shutdown(SampleContext& context) override;

    private:
        struct PlayerCommand
        {
            Vec2 move{0.0f};
            float yawDelta = 0.0f;
            float pitchDelta = 0.0f;
            bool useSwitch = false;
        };

        [[nodiscard]] PlayerCommand WalkthroughCommand(float deltaTime) const;
        [[nodiscard]] bool ApplyPlayerCommand(SampleContext& context, const PlayerCommand& command, float deltaTime);
        [[nodiscard]] bool PlaceReadyModels(SampleContext& context, std::string& outError);
        [[nodiscard]] bool SetInspectionLights(SampleContext& context, bool enabled);
        [[nodiscard]] bool WriteCamera(SampleContext& context) const;

        std::vector<LoadedSampleModel> m_models;
        LoadedSampleEnvironment m_environment;
        std::vector<std::string> m_boundsDiagnostics;
        const SampleShowcaseDefinition* m_showcaseDefinition = nullptr;
        float32 m_exposureEV100 = 0.0f;
        SampleRenderPath m_renderPath = SampleRenderPath::Auto;
        std::array<SceneECS::SceneEntityRef, 5> m_inspectionLights{};
        Vec2 m_position{0.0f};
        PlayerCommand m_liveCommand;
        float m_yaw = 0.0f;
        float m_pitch = 0.0f;
        float m_totalCandela = 0.0f;
        std::string m_error;
        uint32 m_walkthroughTick = 0;
        uint32 m_toggleCount = 0;
        bool m_play = false;
        bool m_placed = false;
        bool m_walkthrough = false;
        bool m_epochStarted = false;
        bool m_lightsEnabled = false;
        bool m_enteredOffice = false;
        bool m_enteredBay = false;
        bool m_switchReached = false;
        bool m_returnedToForecourt = false;
    };
}
