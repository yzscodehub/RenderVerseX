#pragma once

/** @file SampleRunner.h @brief Shared executable host for sample scenes. */

#include "Samples/SampleCLI.h"
#include "Samples/SampleInfo.h"
#include "Samples/SampleLifetimeQualification.h"
#include "RenderContracts/RenderFrameTypes.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace RVX
{
    namespace HAL
    {
        struct NativeSurfaceDesc;
    }

    struct EngineRenderRuntimeDiagnostics;
    class SampleRegistry;
    struct SampleAssessmentContract;
    struct SampleScenarioManifest;
    struct RenderDiagnosticsSnapshot;
    struct RuntimeFrameWaitRequest;
    struct SampleRunnerTestAccess;
    class ISampleHostComposition;

    enum class SampleAssessmentProfile : uint8
    {
        Smoke = 0,
        Qualification,
        Benchmark
    };

    [[nodiscard]] const char* GetSampleAssessmentProfileName(
        SampleAssessmentProfile profile) noexcept;

    struct SampleRunnerCLIOptions
    {
        SampleCLIOptions common;
        std::string sampleId = "model-rendering";
        SampleShowcaseProfile showcaseProfile = SampleShowcaseProfile::Legacy;
        bool showcaseTour = false;
        bool roomGI = false;
        std::optional<std::string> sceneGI;
        uint32 sceneGISamples = 1;
        RenderSceneGISamplingSettings sceneGISampling{};
        bool sceneGIGraphicsOnly = false;
        std::optional<uint32> roomGISeed;
        RenderDiffuseGIDiagnosticView roomGIView = RenderDiffuseGIDiagnosticView::Beauty;
        std::optional<float32> roomExposureEV100;
        std::string assetId;
        std::filesystem::path modelPath;
        std::string environmentId;
        std::filesystem::path environmentPath;
        std::filesystem::path catalogPath;
        std::filesystem::path assetRoot;
        /** Explicit strict shader artifact root for a runtime-only execution. */
        std::filesystem::path cookedShaderRoot;
        SamplePipelineRecipe pipelineRecipe =
            SamplePipelineRecipe::ForwardStandard;
        SampleQualityTier qualityTier = SampleQualityTier::Default;
        std::string viewBookmarkId;
        float64 fixedDeltaSeconds = 1.0 / 60.0;
        uint64 captureTick = 0;
        uint32 fixedTimeNumerator = 1;
        uint32 fixedTimeDenominator = 60;
        uint32 deterministicSeed = 0;
        SampleRenderPath renderPath = SampleRenderPath::Auto;
        RenderInstancingMode instancingMode = RenderInstancingMode::Auto;
        uint32 readyTimeoutMs = 120000;
        uint32 readyMaxFrames = 0;
        SampleLifetimeQualificationConfig lifetimeConfig{};
        std::filesystem::path lifetimeReportPath;
        std::filesystem::path startupReportPath;
        std::filesystem::path assessmentReportPath;
        std::filesystem::path assessmentBaselinePath;
        std::filesystem::path benchmarkFrameSeriesPath;
        /** Independent, single-queue diagnosis for cooked showcase scenes. */
        std::filesystem::path showcaseGpuPassReportPath;
        /** Completion-owned GFX24 semantic attachment bundle output. */
        std::filesystem::path qualificationBundlePath;
        /** Same-process GFX24 semantic attachment series success manifest. */
        std::filesystem::path qualificationSeriesPath;
        /** Completion-owned GFX24 fixed-duration performance report output. */
        std::filesystem::path qualificationPerformancePath;
        /** Explicit opaque baseline identity; the host never self-approves one. */
        std::string qualificationPerformanceBaselineIdentity;
        /** Trusted host OS build provenance resolved before the session starts. */
        std::string qualificationPerformanceOsBuild;
        SampleAssessmentProfile assessmentProfile =
            SampleAssessmentProfile::Smoke;
        SampleWorkloadScale workloadScale = SampleWorkloadScale::PullRequest;
        bool pipelineExplicit = false;
        bool qualityExplicit = false;
        bool viewBookmarkExplicit = false;
        bool fixedDeltaExplicit = false;
        bool captureTickExplicit = false;
        bool manifestContractResolved = false;
        bool viewBookmarkResolved = false;
        bool captureTickResolved = false;
        bool deterministicContractActive = false;
        bool renderPathExplicit = false;
        bool workloadScaleExplicit = false;
        bool readyTimeoutExplicit = false;
        bool readyMaxFramesExplicit = false;
        bool waitReady = false;
        bool deterministicCameraOrbit = false;
        /**
         * Select the fail-closed Runtime composition rather than Development
         * composition.  This is execution evidence only: the host executable
         * may still contain legacy Developer-linked scenarios.
         */
        bool runtimeOnlyComposition = false;
        bool listSamples = false;
        bool roomGISsr = false;
        bool roomGlobalIBL = false;
        std::optional<uint32> renderBudgetMiB;
        /** Select one authenticated V2 companion. Never inferred from a scene name. */
        std::filesystem::path virtualGeometryDescriptor;
        bool captureGeometrySurfaces = false;
        RenderLocalShadowStudy localShadowStudy = RenderLocalShadowStudy::Disabled;
        std::optional<std::string> displayStudy;
        std::optional<std::string> mediumStudy;
        bool internalMixedWorld = false;
        uint32 captureWindow = 1;
        bool deferredDirectInstancing = false;
        std::optional<SampleRoomPointBounce> roomPointBounce;
        std::optional<std::string> roomGILights;
        bool roomGILayers = false;
        std::optional<uint32> roomGISamples;

        [[nodiscard]] RenderInstancingMode ResolveInstancingMode(const SampleInfo& info) const noexcept
        {
            return info.requiresPerObjectBindings ? RenderInstancingMode::Disabled : instancingMode;
        }

        [[nodiscard]] bool HasLifetimeQualification() const noexcept
        {
            return !lifetimeReportPath.empty();
        }

        [[nodiscard]] bool HasFrameworkAssessment() const noexcept
        {
            return !assessmentReportPath.empty();
        }

        [[nodiscard]] bool HasPerformanceSession() const noexcept
        {
            return !qualificationPerformancePath.empty() || !showcaseGpuPassReportPath.empty();
        }

        [[nodiscard]] const std::filesystem::path& GetPerformanceReportPath() const noexcept
        {
            return showcaseGpuPassReportPath.empty()
                ? qualificationPerformancePath : showcaseGpuPassReportPath;
        }

        [[nodiscard]] bool ShouldFocusWindowOnShow() const noexcept
        {
            return !common.smoke && common.frames == 0 && !captureTickResolved &&
                   common.screenshotPath.empty() && benchmarkFrameSeriesPath.empty() &&
                   !HasLifetimeQualification() && !HasPerformanceSession();
        }

        /** @brief Captures and qualification runs may only finish on Ready. */
        [[nodiscard]] bool RequiresReadinessWait() const noexcept
        {
            return waitReady || showcaseTour || ((roomGISsr || sceneGI) && common.frames > 0) || !common.screenshotPath.empty() ||
                   !qualificationBundlePath.empty() ||
                   !qualificationSeriesPath.empty() ||
                   HasPerformanceSession() ||
                   common.pixelProbeEnabled ||
                   common.gpuSceneCullingQualificationEnabled ||
                   common.directOpaqueRasterReadbackQualificationEnabled ||
                   common.exposureQualificationProbeEnabled ||
                   common.hiZReflectionQualificationProbeEnabled ||
                   HasLifetimeQualification() || HasFrameworkAssessment();
        }
    };

    /** @brief Effective limits for a readiness wait. */
    struct SampleReadinessWaitBudget
    {
        uint32 timeoutMs = 0;
        uint32 maximumFrames = 0;
    };

    /**
     * @brief Resolves readiness limits after the sample workload has been selected.
     * @param options Parsed command-line options.
     * @param workload Actual workload selected for the sample, if any.
     */
    [[nodiscard]] SampleReadinessWaitBudget ResolveSampleReadinessWaitBudget(
        const SampleRunnerCLIOptions& options,
        const SampleWorkloadProfile* workload) noexcept;

    bool ParseSampleRunnerCLI(int argc,
                              const char* const* argv,
                              SampleRunnerCLIOptions& options,
                              std::string* outError = nullptr);

    void PrintSampleRunnerUsage(const SampleRegistry& registry,
                                const char* executableName);

    class SampleRunner final
    {
    public:
        explicit SampleRunner(const SampleRegistry& registry) noexcept;
        SampleRunner(const SampleRegistry& registry,
                     const ISampleHostComposition& composition) noexcept;
        int Run(int argc, char* argv[]) const;

    private:
        [[nodiscard]] static bool RequiresSceneGIWindowCompletion(
            const SampleRunnerCLIOptions& options) noexcept;

        enum class SceneGIFrameCheck : uint8 { Presentation, Readback, WindowHistory };
        [[nodiscard]] static bool ValidateSceneGIFrame(
            const RenderDiagnosticsSnapshot& diagnostics, uint64 target,
            bool lit, uint32 samplingFlags, RenderSceneGISurfaceMode surfaceMode,
            RenderSceneGIRadianceMode radianceMode, RenderSceneGIAdaptiveMode adaptiveMode,
            SceneGIFrameCheck check, std::string& error);

        // Both cleanup loops depend on the same ability to publish removal
        // snapshots. One further owner tick can recover a transient resize.
        struct RetirementSurfaceGuard final
        {
            [[nodiscard]] bool CanRetry(
                const HAL::NativeSurfaceDesc& surface,
                RHIBackendType backend,
                SampleReport& report,
                std::string& error);

            bool unavailableOnce = false;
            std::string failure;
        };

        [[nodiscard]] static uint64 ResolveFrameWaitTargetSequence(
            uint64 publishedBeforeOuterTick,
            uint64 publishedAfterOuterTick) noexcept;

        [[nodiscard]] static bool CanBeginFinalRenderDrain(
            uint32 executedFrames,
            uint32 minimumFrames,
            uint32 maximumFrames) noexcept;

        [[nodiscard]] static bool ShouldArmRenderQualityPerformanceSession(
            bool sampleReady,
            bool deterministicEpochActive,
            uint64 deterministicTick,
            uint64 sessionStartTick) noexcept;

        [[nodiscard]] static bool HasMissedRenderQualityPerformanceSessionStart(
            bool sampleReady,
            bool deterministicEpochActive,
            uint64 deterministicTick,
            uint64 sessionStartTick) noexcept;

        [[nodiscard]] static bool ShouldDeferGenericFiniteCompletion(
            bool renderQualityPerformanceActive) noexcept;

        static void ConfigureFrameWaitPolicy(
            bool deterministicEpochActive,
            float32 deltaTime,
            RuntimeFrameWaitRequest& request) noexcept;

        [[nodiscard]] static bool ResolveManifestContract(
            const SampleScenarioManifest& manifest,
            SampleRunnerCLIOptions& options,
            std::string& outError);

        [[nodiscard]] static bool ValidateManifestAssessmentContract(
            const SampleScenarioManifest& manifest,
            const SampleAssessmentContract& contract,
            std::string& outError);

        /**
         * @brief Activates the narrow GFX19 Hi-Z reflection qualification
         *        profile without changing the base scenario contract.
         */
        [[nodiscard]] static bool ApplyHiZReflectionQualificationProfile(
            std::string_view sampleId,
            bool probeEnabled,
            SampleScenarioManifest& manifest,
            SampleAssessmentContract& contract,
            std::string& outError);

        [[nodiscard]] static uint64 ResolveSceneRemovalPublicationSequence(
            uint64 removalSceneRevision,
            const EngineRenderRuntimeDiagnostics& diagnostics) noexcept;

        [[nodiscard]] static bool HasCompletedSceneRemovalPublication(
            bool engineInitialized,
            bool deadlineExpired,
            uint64 removalSceneRevision,
            uint64 removalPublicationSequence,
            const RenderDiagnosticsSnapshot& diagnostics) noexcept;

        friend struct SampleRunnerTestAccess;

        const SampleRegistry& m_registry;
        const ISampleHostComposition* m_composition = nullptr;
    };
} // namespace RVX
