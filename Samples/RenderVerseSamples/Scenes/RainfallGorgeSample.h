#pragma once

#include "Samples/Sample.h"
#include "Samples/SampleEnvironmentLoader.h"
#include "Samples/SampleModelLoader.h"

#include <array>
#include <memory>
#include <string>
#include <vector>

namespace RVX
{
    class RainfallGorgeSample final : public ISample
    {
    public:
        const SampleInfo& GetInfo() const noexcept override;
        SampleWorldRequirements GetWorldRequirements() const override;
        std::vector<std::unique_ptr<IModule>> CreateModules() const override;
        bool Setup(SampleContext& context, std::string& outError) override;
        void Update(SampleContext& context, float deltaTime) override;
        void OnInput(SampleContext&) override {}
        bool ControlsCameraPose() const noexcept override;
        bool BeginDeterministicEpoch(SampleContext& context, std::string& outError) override;
        void AppendReport(SampleFeatureReporter& reporter) const override;
        SampleReadiness GetReadiness(const SampleRenderDiagnostics& diagnostics) const override;
        bool ValidateResult(const SampleRenderDiagnostics& diagnostics, std::string& outError) const override;
        void Shutdown(SampleContext& context) override;

    private:
        static constexpr uint32 RVX_CHUNKS_PER_AXIS = 8;
        static constexpr uint32 RVX_CHUNK_COUNT = RVX_CHUNKS_PER_AXIS * RVX_CHUNKS_PER_AXIS;

        bool ResolveTerrainChunks(SampleContext& context);
        bool SelectTerrainLods(SampleContext& context, const Vec3& cameraPosition);
        bool CreateRiver(SampleContext& context);
        bool UpdateCamera(SampleContext& context);

        LoadedSampleModel m_model;
        LoadedSampleEnvironment m_environment;
        std::array<ECS::EntityHandle, RVX_CHUNK_COUNT> m_terrainChunks;
        std::vector<uint8> m_activeLodLevels;
        Vec3 m_lastLodCamera{0.0f};
        uint64 m_lodChangeCount = 0;
        double m_routeSeconds = 0.0;
        SampleRenderPath m_renderPath = SampleRenderPath::Direct;
        std::string m_error;
        bool m_cinematic = false;
        bool m_tour = false;
        bool m_epochStarted = false;
        bool m_terrainReady = false;
        bool m_riverCreated = false;
    };
}
