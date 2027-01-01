/** @file SampleRunner.cpp @brief Shared sample executable host. */

#include "Samples/SampleRunner.h"
#include "SampleDisplayStudy.h"
#include "SampleTemporalCapture.h"

#include "Core/Core.h"
#include "Core/Diagnostics/Trace.h"
#include "Core/Hash/SHA256.h"
#include "Engine/Engine.h"
#include "Engine/FramePublicationGate.h"
#include "HAL/Input/KeyCodes.h"
#include "RHI/RHIPresentation.h"
#include "Render/RenderSubsystem.h"
#include "RenderContracts/RenderPipelineProfile.h"
#include "Resource/ResourceSubsystem.h"
#include "Runtime/Input/InputSubsystem.h"
#include "Runtime/Window/WindowSubsystem.h"
#include "Samples/FrameworkAssessment.h"
#include "Samples/RenderQualityPerformanceWriter.h"
#include "Samples/RenderQualityQualificationWriter.h"
#include "Samples/RuntimeFrameDriver.h"
#include "Samples/SampleAnimationLoader.h"
#include "Samples/SampleAssetCatalog.h"
#include "Samples/SampleContext.h"
#include "Samples/SampleEnvironmentLoader.h"
#include "Samples/SampleHostComposition.h"
#include "Samples/SampleLifetimeQualification.h"
#include "Samples/SampleModelLoader.h"
#include "Samples/SampleParticleEffectLoader.h"
#include "Samples/SampleRegistry.h"
#include "Samples/SampleRenderPathPolicy.h"
#include "Samples/SampleRenderQualityDiagnostics.h"
#include "Samples/SampleScreenshotWriter.h"
#include "Samples/SampleShowcase.h"
#include "Samples/SampleSurfaceQualification.h"
#include "Samples/ShowcaseGpuPassReport.h"
#include "World/World.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <Windows.h>
#elif defined(__linux__) || defined(__APPLE__)
#include <sys/utsname.h>
#endif

namespace RVX
{
namespace
{
    static_assert(
        RVX_RENDER_QUALITY_PERFORMANCE_REQUIRED_TRACKED_UPLOAD_COVERAGE ==
            RVX_RENDER_QUALITY_PERFORMANCE_REQUIRED_UPLOAD_COVERAGE,
        "Sample performance report upload coverage must match Render evidence");
    static_assert(
        RVX_RENDER_QUALITY_PERFORMANCE_REQUIRED_TRACKED_FOOTPRINT_COVERAGE ==
            RVX_RENDER_QUALITY_PERFORMANCE_REQUIRED_FOOTPRINT_COVERAGE,
        "Sample performance report footprint coverage must match Render evidence");

    [[nodiscard]] bool TryMapSamplePipelineRecipe(
        SamplePipelineRecipe sampleRecipe,
        RenderPipelineRecipe& outRecipe) noexcept
    {
        switch (sampleRecipe)
        {
            case SamplePipelineRecipe::Minimal:
                outRecipe = RenderPipelineRecipe::Minimal;
                return true;
            case SamplePipelineRecipe::ForwardStandard:
                outRecipe = RenderPipelineRecipe::ForwardStandard;
                return true;
            case SamplePipelineRecipe::DeferredQuality:
                outRecipe = RenderPipelineRecipe::DeferredQuality;
                return true;
            case SamplePipelineRecipe::HybridRayTracing:
                outRecipe = RenderPipelineRecipe::HybridRayTracing;
                return true;
            case SamplePipelineRecipe::Headless:
                outRecipe = RenderPipelineRecipe::Headless;
                return true;
            default: return false;
        }
    }

    [[nodiscard]] bool TryMapRenderPipelineRecipe(
        RenderPipelineRecipe renderRecipe,
        SamplePipelineRecipe& outRecipe) noexcept
    {
        switch (renderRecipe)
        {
            case RenderPipelineRecipe::Minimal:
                outRecipe = SamplePipelineRecipe::Minimal;
                return true;
            case RenderPipelineRecipe::ForwardStandard:
                outRecipe = SamplePipelineRecipe::ForwardStandard;
                return true;
            case RenderPipelineRecipe::DeferredQuality:
                outRecipe = SamplePipelineRecipe::DeferredQuality;
                return true;
            case RenderPipelineRecipe::HybridRayTracing:
                outRecipe = SamplePipelineRecipe::HybridRayTracing;
                return true;
            case RenderPipelineRecipe::Headless:
                outRecipe = SamplePipelineRecipe::Headless;
                return true;
            default: return false;
        }
    }

    [[nodiscard]] bool TryMapSampleQualityTier(
        SampleQualityTier sampleTier,
        RenderQualityTier& outTier) noexcept
    {
        switch (sampleTier)
        {
            case SampleQualityTier::Low:
                outTier = RenderQualityTier::Low;
                return true;
            case SampleQualityTier::Medium:
                outTier = RenderQualityTier::Medium;
                return true;
            case SampleQualityTier::High:
                outTier = RenderQualityTier::High;
                return true;
            case SampleQualityTier::Ultra:
                outTier = RenderQualityTier::Ultra;
                return true;
            case SampleQualityTier::Default:
            default: return false;
        }
    }

    [[nodiscard]] std::string ReadEnvironmentString(const char* name)
    {
#if defined(_WIN32)
        char* value = nullptr;
        size_t valueLength = 0;
        if (_dupenv_s(&value, &valueLength, name) != 0 || value == nullptr)
        {
            return {};
        }
        std::string result = valueLength > 1 ? std::string(value) : std::string{};
        std::free(value);
        return result;
#else
        const char* value = std::getenv(name);
        return value != nullptr ? std::string(value) : std::string{};
#endif
    }

    /**
     * @brief Return an OS build captured at performance-session admission.
     *
     * Windows uses RtlGetVersion because compatibility manifests can make
     * GetVersionEx report an older build. POSIX hosts use uname's kernel
     * release from the running host. Unsupported hosts fail closed.
     */
    [[nodiscard]] std::string ResolveHostOperatingSystemBuild()
    {
#if defined(_WIN32)
        struct RtlOsVersionInformation
        {
            ULONG size = 0;
            ULONG major = 0;
            ULONG minor = 0;
            ULONG build = 0;
            ULONG platformId = 0;
            WCHAR servicePack[128]{};
        };
        using RtlGetVersionFunction = LONG(WINAPI*)(
            RtlOsVersionInformation*);
        const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        const auto getVersion = ntdll != nullptr
            ? reinterpret_cast<RtlGetVersionFunction>(
                  GetProcAddress(ntdll, "RtlGetVersion"))
            : nullptr;
        RtlOsVersionInformation version{};
        version.size = sizeof(version);
        if (getVersion == nullptr || getVersion(&version) != 0 ||
            version.major == 0 || version.build == 0)
        {
            return {};
        }
        return "Windows-" + std::to_string(version.major) + "." +
               std::to_string(version.minor) + "." +
               std::to_string(version.build);
#elif defined(__linux__) || defined(__APPLE__)
        struct utsname version{};
        if (uname(&version) != 0 || version.sysname[0] == '\0' ||
            version.release[0] == '\0')
        {
            return {};
        }
        return std::string(version.sysname) + "-" + version.release;
#else
        return {};
#endif
    }

    [[nodiscard]] RenderExecutionBuildIdentity
    ReadValidationExecutionBuildIdentity()
    {
        return RenderExecutionBuildIdentity{
            ReadEnvironmentString("RVX_VALIDATION_SOURCE_COMMIT"),
            ReadEnvironmentString("RVX_VALIDATION_PRESET")};
    }

    struct FrozenRenderQualityPerformanceHostProvenance
    {
        std::string runId{};
        std::string adapterName{};
        std::string driverVersion{};
        std::string osBuild{};
        std::string capabilityHash{};
    };

    [[nodiscard]] float64 NanosecondsToMilliseconds(
        const RenderQualityPerformanceDuration duration) noexcept
    {
        return static_cast<float64>(duration.nanoseconds) / 1000000.0;
    }

    [[nodiscard]] bool BuildRenderQualityPerformanceWriteRequest(
        const RenderQualityPerformanceEvidence& evidence,
        const FrozenRenderQualityPerformanceHostProvenance& host,
        const SampleRunnerCLIOptions& options,
        const SampleScenarioManifest& manifest,
        RenderQualityPerformanceWriteRequest& outRequest,
        std::string* outError)
    {
        const auto fail = [outError](std::string message)
        {
            if (outError != nullptr)
            {
                *outError = std::move(message);
            }
            return false;
        };
        if (!evidence.IsComplete() || evidence.samples.empty() ||
            host.runId.empty() || host.adapterName.empty() ||
            host.driverVersion.empty() || host.osBuild.empty() ||
            host.capabilityHash.empty() || manifest.captureTicks.empty() ||
            options.qualificationPerformancePath.empty() ||
            options.qualificationPerformanceBaselineIdentity.empty() ||
            !options.captureTickResolved || options.captureTick == 0 ||
            evidence.hardware.capabilityReportSha256 != host.capabilityHash)
        {
            return fail(
                "GFX24 performance evidence or frozen host provenance is incomplete");
        }
        if (options.common.width != 2560U || options.common.height != 1440U)
        {
            return fail(
                "GFX24 performance qualification requires the exact 2560x1440 extent");
        }

        const RenderQualityPerformanceReceiptBinding& firstBinding =
            evidence.samples.front().binding;
        if (!firstBinding.IsValid() ||
            firstBinding.backend != evidence.hardware.backend)
        {
            return fail(
                "GFX24 performance evidence has invalid frozen build or backend provenance");
        }

        RenderQualityPerformanceWriteRequest request;
        request.outputPath = options.qualificationPerformancePath;
        request.sourceCommit = firstBinding.sourceCommit;
        request.runId = host.runId;
        request.preset = firstBinding.preset;
        request.qualificationIdentity = {
            .sampleId = "render-quality-lab",
            .pipeline = GetRenderPipelineRecipeName(firstBinding.recipe),
            .quality = GetRenderQualityTierName(firstBinding.quality),
            .backend = firstBinding.backend,
            .view = options.viewBookmarkId,
            .qualificationWidth = options.common.width,
            .qualificationHeight = options.common.height,
            .captureTick = options.captureTick,
            .visualContractVersion = manifest.visualContractVersion};
        request.hardwareIdentity = {
            .backend = evidence.hardware.backend,
            .adapterName = host.adapterName,
            .driverVersion = host.driverVersion,
            .osBuild = host.osBuild,
            .capabilityHash = evidence.hardware.capabilityReportSha256};
        request.telemetryCoverage = {
            .schemaVersion =
                RVX_RENDER_QUALITY_PERFORMANCE_TELEMETRY_COVERAGE_SCHEMA_VERSION,
            .trackedUploadCoverageMask =
                RVX_RENDER_QUALITY_PERFORMANCE_REQUIRED_UPLOAD_COVERAGE,
            .trackedEstimatedFootprintCoverageMask =
                RVX_RENDER_QUALITY_PERFORMANCE_REQUIRED_FOOTPRINT_COVERAGE};
        request.baselineIdentity =
            options.qualificationPerformanceBaselineIdentity;
        request.completedWarmupFrames = evidence.completedWarmupSamples;
        request.samples.reserve(evidence.samples.size());

        for (const RenderQualityPerformanceSample& source : evidence.samples)
        {
            if (!source.IsValid() ||
                source.binding.sourceCommit != firstBinding.sourceCommit ||
                source.binding.preset != firstBinding.preset ||
                source.binding.backend != firstBinding.backend ||
                source.binding.recipe != firstBinding.recipe ||
                source.binding.quality != firstBinding.quality ||
                source.binding.viewIdentity != firstBinding.viewIdentity ||
                !source.cpu.extraction.available ||
                !source.cpu.visibilityAndDrawPlanning.available ||
                !source.cpu.graphCompile.available ||
                !source.cpu.frameEndSubmit.available)
            {
                return fail(
                    "GFX24 performance samples are not uniformly frozen by one Render session");
            }

            RenderQualityPerformanceReportSample target;
            target.frameSequence = source.binding.frameIdentity.frameSequence;
            target.submittedFrame = source.submittedFrame;
            target.completedFrame = source.completedFrame;
            target.renderExecutionReceiptSha256 = Hash::FormatSHA256Digest(
                source.binding.receiptDigest);
            target.completionOwned = true;
            target.extractionMilliseconds =
                NanosecondsToMilliseconds(source.cpu.extraction);
            target.visibilityMilliseconds = NanosecondsToMilliseconds(
                source.cpu.visibilityAndDrawPlanning);
            target.graphCompileMilliseconds = NanosecondsToMilliseconds(
                source.cpu.graphCompile);
            target.submissionMilliseconds = NanosecondsToMilliseconds(
                source.cpu.frameEndSubmit);
            // RenderGraph's terminal critical path can be shorter than an
            // independent pass-envelope branch. The policy-owned value is
            // therefore the conservative maximum of both completion-owned
            // spans, never a whole-frame, CPU-submit, or Present duration.
            target.graphicsTerminalCommandSpanMilliseconds =
                source.graphicsTerminalCommandSpanMilliseconds;
            target.renderGraphPassEnvelopeMilliseconds =
                source.graphSpanMilliseconds;
            target.graphicsQualificationSpanMilliseconds = std::max(
                source.graphicsTerminalCommandSpanMilliseconds,
                source.graphSpanMilliseconds);
            target.trackedUploadBytes = source.trackedUploadBytes;
            target.trackedUploadCoverageMask =
                source.trackedUploadCoverageMask;
            target.trackedEstimatedFootprint = {
                .schemaVersion =
                    source.trackedEstimatedFootprint.schemaVersion,
                .coverageMask =
                    source.trackedEstimatedFootprint.coverageMask,
                .transientPoolPhysicalEstimatedBytes =
                    source.trackedEstimatedFootprint
                        .transientPoolPhysicalEstimatedBytes,
                .importedPersistentEstimatedBytes =
                    source.trackedEstimatedFootprint
                        .importedPersistentEstimatedBytes,
                .importedHistoryEstimatedBytes =
                    source.trackedEstimatedFootprint
                        .importedHistoryEstimatedBytes,
                .resourceRegistryResidentEstimatedBytes =
                    source.trackedEstimatedFootprint
                        .resourceRegistryResidentEstimatedBytes};
            target.resourceCountsSchemaVersion =
                source.resourceCounts.schemaVersion;
            target.resourceCounts = {
                {"stableImportedBuffers",
                 source.resourceCounts.stableImportedBufferCount},
                {"stableImportedTextures",
                 source.resourceCounts.stableImportedTextureCount},
                {"residentMaterials", source.resourceCounts.residentMaterialCount},
                {"residentMeshes", source.resourceCounts.residentMeshCount},
                {"residentTextures", source.resourceCounts.residentTextureCount},
                {"transientBuffers", source.resourceCounts.transientBufferCount},
                {"transientTextures", source.resourceCounts.transientTextureCount}};
            for (const RenderQualityPerformancePassTiming& pass :
                 source.passTimings)
            {
                target.passGpuTimings.push_back(
                    {.executionIndex = pass.executionIndex,
                     .name = pass.passName,
                     .durationMilliseconds = pass.durationMilliseconds});
            }
            request.samples.push_back(std::move(target));
        }

        outRequest = std::move(request);
        return true;
    }
} // namespace

    bool HasRequiredGPUCullingQualificationComparison(
        const SampleRenderDiagnostics& diagnostics) noexcept
    {
        const auto compared = [](const SampleGPUSceneCullingQualification& lane)
        {
            return !lane.required ||
                (lane.requested && lane.submissionAccepted &&
                 lane.completionObserved && lane.compared &&
                 lane.inputCoverageCompared &&
                 lane.directVisibilityCoverageCompared &&
                 lane.cullOutputsCompared && lane.indirectArgumentsCompared &&
                 (lane.capturedTier != "IndirectGrouped" ||
                  (lane.rasterPayloadCompared && lane.tierOneRasterTranscriptCompared)));
        };
        const bool hasRequiredLane =
            diagnostics.gpuSceneDepthQualification.required ||
            diagnostics.gpuSceneOpaqueQualification.required;
        return hasRequiredLane &&
            compared(diagnostics.gpuSceneDepthQualification) &&
            compared(diagnostics.gpuSceneOpaqueQualification);
    }

    bool HasRequiredGPUCullingQualificationMatch(
        const SampleRenderDiagnostics& diagnostics) noexcept
    {
        const auto matched = [](const SampleGPUSceneCullingQualification& lane)
        {
            return !lane.required ||
                (lane.requested && lane.submissionAccepted &&
                 lane.completionObserved && lane.compared && lane.matched &&
                 lane.inputCoverageCompared && lane.inputCoverageMatched &&
                 lane.directVisibilityCoverageCompared &&
                 lane.directVisibilityCoverageMatched &&
                 lane.cullOutputsCompared && lane.cullOutputsMatched &&
                 lane.indirectArgumentsCompared &&
                 lane.indirectArgumentsMatched &&
                 (lane.capturedTier != "IndirectGrouped" ||
                  (lane.rasterPayloadCompared && lane.rasterPayloadMatched &&
                   lane.tierOneRasterTranscriptCompared && lane.tierOneRasterTranscriptMatched)));
        };
        const bool hasRequiredLane =
            diagnostics.gpuSceneDepthQualification.required ||
            diagnostics.gpuSceneOpaqueQualification.required;
        return hasRequiredLane &&
            matched(diagnostics.gpuSceneDepthQualification) &&
            matched(diagnostics.gpuSceneOpaqueQualification);
    }

    bool HasDirectRasterReadbackQualificationComparison(
        const SampleRenderDiagnostics& diagnostics) noexcept
    {
        const SampleDirectRasterReadbackQualification& capture =
            diagnostics.directOpaqueRasterReadbackQualification;
        return capture.required && capture.requested && capture.identity &&
               capture.allDirectDrawsInstanced && capture.readbackAllocated &&
               capture.copyRecorded && capture.submissionAccepted &&
               capture.completionObserved && capture.compared;
    }

    bool HasDirectRasterReadbackQualificationMatch(
        const SampleRenderDiagnostics& diagnostics) noexcept
    {
        return HasDirectRasterReadbackQualificationComparison(diagnostics) &&
               diagnostics.directOpaqueRasterReadbackQualification.matched;
    }

    namespace
    {
        [[nodiscard]] bool RequiredGPUCullingQualificationMatchesFrame(
            const SampleRenderDiagnostics& diagnostics,
            uint64 targetFrameSequence) noexcept
        {
            if (targetFrameSequence == 0)
            {
                return false;
            }
            const auto matches = [targetFrameSequence](
                                     const SampleGPUSceneCullingQualification& lane)
            {
                return !lane.required ||
                    lane.frameSequence == targetFrameSequence;
            };
            const bool hasRequiredLane =
                diagnostics.gpuSceneDepthQualification.required ||
                diagnostics.gpuSceneOpaqueQualification.required;
            return hasRequiredLane &&
                matches(diagnostics.gpuSceneDepthQualification) &&
                matches(diagnostics.gpuSceneOpaqueQualification);
        }

        [[nodiscard]] bool DirectRasterReadbackQualificationMatchesFrame(
            const SampleRenderDiagnostics& diagnostics,
            uint64 targetFrameSequence) noexcept
        {
            return targetFrameSequence != 0 &&
                   diagnostics.directOpaqueRasterReadbackQualification.required &&
                   diagnostics.directOpaqueRasterReadbackQualification
                           .frameSequence == targetFrameSequence;
        }

        [[nodiscard]] SampleRenderUploadWorkDiagnostics
            CopyRenderUploadWorkDiagnostics(
                const RenderUploadWorkDiagnostics& source)
        {
            SampleRenderUploadWorkDiagnostics result;
            result.cpuCopiedPayloadBytes = source.cpuCopiedPayloadBytes;
            result.committedPayloadBytes = source.committedPayloadBytes;
            result.mappedRangeCount = source.mappedRangeCount;
            result.committedRangeCount = source.committedRangeCount;
            result.hostVisibilitySynchronizedBytes =
                source.hostVisibilitySynchronizedBytes;
            result.hostVisibilitySynchronizationScopeRangeCounts =
                source.hostVisibilitySynchronizationScopeRangeCounts;
            result.hostVisibilitySynchronizationScopeBytes =
                source.hostVisibilitySynchronizationScopeBytes;
            result.gpuCopyBytes = source.gpuCopyBytes;
            result.gpuCopyRangeCount = source.gpuCopyRangeCount;
            return result;
        }

        std::string ResolveActualRenderPath(
            SampleRenderPath requestedPath,
            const SampleRenderDiagnostics& diagnostics)
        {
            if (!diagnostics.renderPolicyRequestAvailable ||
                !diagnostics.renderPolicyPlanAvailable ||
                !diagnostics.renderPolicyReportAvailable ||
                diagnostics.renderPolicyRequestFrameSequence == 0 ||
                diagnostics.renderPolicyRequestFrameSequence !=
                    diagnostics.renderPolicyPlanFrameSequence ||
                diagnostics.renderPolicyRequestFrameSequence !=
                    diagnostics.renderPolicyReportFrameSequence ||
                diagnostics.renderPolicyRequestFrameSequence !=
                    diagnostics.completedPresentedFrameSequence ||
                diagnostics.renderPolicyExecutionStatus != "Completed")
            {
                return "unavailable";
            }

            std::string_view resolved;
            if (diagnostics.renderPolicyExecutedTier == "Direct")
            {
                resolved = "direct";
            }
            else if (diagnostics.renderPolicyExecutedTier == "IndirectGrouped" ||
                     diagnostics.renderPolicyExecutedTier == "GPUResidentScene")
            {
                resolved = "gpu-driven";
            }
            else
            {
                return "unavailable";
            }

            const char* const expectedRequest =
                requestedPath == SampleRenderPath::Direct
                    ? "ForceDisabled"
                    : requestedPath == SampleRenderPath::GPUDriven
                          ? "ForceEnabled"
                          : "Auto";
            if (diagnostics.renderPolicyRequestedMode != expectedRequest)
            {
                return "unavailable";
            }
            if ((requestedPath == SampleRenderPath::Direct &&
                resolved != "direct") ||
                (requestedPath == SampleRenderPath::GPUDriven &&
                 resolved != "gpu-driven"))
            {
                return "unavailable";
            }
            return std::string(resolved);
        }

        constexpr uint64 BenchmarkWarmupFrames = 60;

        // Advance simulation once, but hold its immutable candidate outside
        // transport until the exact previous Present has been observed.
        class PreviousPresentation final : public IFramePublicationGate
        {
        public:
            PreviousPresentation(RuntimeFrameDriver& driver, const RuntimeFrameWaitRequest& request,
                                 std::chrono::steady_clock::time_point deadline)
                : m_driver(driver), m_request(request), m_deadline(deadline) {}

            bool BeforePublish(uint64 candidate) noexcept override
            {
                candidateSequence = candidate;
                if (called || m_request.advanceEngine || !m_request.pumpRenderProgressOnly ||
                    !m_request.requireExactPresentation || m_request.captureRequestId ||
                    !m_request.minimumPresentedSequence ||
                    candidate - 1 != m_request.minimumPresentedSequence)
                    return false;
                called = true;
                const auto start = std::chrono::steady_clock::now();
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(m_deadline - start);
                if (remaining.count() <= 0)
                    return false;
                m_request.timeout = std::min(m_request.timeout, remaining);
                try
                {
                    result = m_driver.WaitFor(m_request);
                    waitReturned = true;
                }
                catch (...)
                {
                    return false;
                }
                waitNs = static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start).count());
                return result.Reached() &&
                    result.diagnostics.lastPublishedFrameSequence == m_request.minimumPresentedSequence &&
                    result.diagnostics.lastSubmittedFrameSequence == m_request.minimumPresentedSequence;
            }

            RuntimeFrameWaitResult result;
            uint64 candidateSequence = 0;
            uint64 waitNs = 0;
            bool called = false;
            bool waitReturned = false;

        private:
            RuntimeFrameDriver& m_driver;
            RuntimeFrameWaitRequest m_request;
            std::chrono::steady_clock::time_point m_deadline;
        };

        struct PreparedTourTick
        {
            uint64 sequence = 0;
            uint64 updateNs = 0;
            uint64 activeTickNs = 0;
            std::chrono::steady_clock::time_point begin{};
        };

        struct SampleBenchmarkFrame
        {
            bool preparedAhead = false;
            uint64 tick = 0;
            uint64 sequence = 0;
            RenderCpuFramePhaseDurations cpu;
            std::optional<RenderGpuFrameTimingSample> gpu;
            bool gpuReadbackFailed = false;
            uint64 presentIntervalNs = 0;
            std::shared_ptr<const RenderSetupTiming> graphSetup;
            uint32 visibleObjects = 0;
            uint64 packetReferenceCount = 0;
            std::optional<uint32> opaqueDraws;
            std::string executedTier;
            std::string selectedTier;
            std::string tierFallbackReason;
            uint32 directOpaqueDraws = 0;
            uint32 indirectOpaqueBatches = 0;
            uint32 virtualGeometryBatches = 0;
            uint32 virtualGeometryCommands = 0;
            uint32 indirectSourcePackets = 0;
            DeferredDirectInstancingDiagnostics deferredInstancing{};
            uint32 directionalShadowDraws = 0;
            uint32 localShadowDraws = 0;
            uint64 gpuSceneAllocationBytes = 0;
            uint64 gpuSceneUploadBytes = 0;
            uint64 deviceLocalBudgetBytes = 0;
            uint64 deviceLocalUsageBytes = 0;
            uint64 memoryQueryNanoseconds = 0;
            bool memoryQuerySupported = false;
            uint64 sampleUpdateNs = 0;
            uint64 engineTickNs = 0;
            uint64 frameWaitNs = 0;
            uint64 extractionNs = 0;
            uint64 hostToSampleNs = 0;
        };

        [[nodiscard]] nlohmann::json SerializeGraphSetup(const RenderSetupTiming& profile)
        {
            static constexpr std::array names{
                "buffer", "texture", "textureView", "sampler", "descriptorSet",
                "descriptorSetLayout", "pipelineLayout", "graphicsPipeline", "computePipeline", "shader"};
            static_assert(names.size() == static_cast<size_t>(RHICreationKind::Count));
            nlohmann::json events = nlohmann::json::array();
            for (const RenderSetupMeasurement& event : profile.measurements)
            {
                auto creations = nlohmann::json::object();
                for (size_t i = 0; i < names.size(); ++i)
                {
                    const auto& value = event.creations.byKind[i];
                    if (value.calls != 0)
                    {
                        creations[names[i]] = {{"calls", value.calls}, {"ns", value.nanoseconds},
                                               {"requestedBytes", value.requestedBytes}};
                    }
                }
                const char* type = event.scope == RenderSetupScope::Phase ? "phase" :
                    event.scope == RenderSetupScope::Feature ? "feature" :
                    event.scope == RenderSetupScope::Record ? "record" : "pass";
                events.push_back({{"scope", type}, {"name", event.name}, {"ns", event.nanoseconds},
                                  {"create", std::move(creations)}});
            }
            nlohmann::json result{{"sequence", profile.sourceFrameSequence}, {"events", std::move(events)}};
            if (profile.worker.front().available)
            {
                static constexpr std::array points{"apply", "prepare", "policy", "build", "record", "end"};
                static_assert(points.size() == static_cast<size_t>(RenderSetupWorkerPoint::Count));
                auto& worker = result["worker"];
                worker["requested"] = profile.performanceClassSelected ? "performance" :
                    profile.normalPriorityRequested ? "normal" : "default";
                for (size_t i = 0; i < points.size(); ++i)
                {
                    const auto& position = profile.worker[i];
                    worker["points"][points[i]] = {
                        {"available", position.available}, {"threadCycles", position.threadCycles},
                        {"group", position.processorGroup}, {"processor", position.processorNumber},
                        {"priority", position.nativePriority}, {"efficiencyClass", position.efficiencyClass}};
                }
            }
            return result;
        }

        void RecordBenchmarkGpuTiming(
            std::vector<SampleBenchmarkFrame>& frames,
            const std::shared_ptr<const RenderGpuFrameTimingSampleBatch>& recent)
        {
            if (!recent)
            {
                return;
            }

            for (uint32 index = 0; index < recent->failureCount; ++index)
            {
                const uint64 source = recent->failures[index].sourceFrameSequence;
                const auto found = std::lower_bound(frames.begin(), frames.end(), source,
                    [](const SampleBenchmarkFrame& value, uint64 sequence)
                    { return value.sequence < sequence; });
                if (found != frames.end() && found->sequence == source)
                {
                    found->gpuReadbackFailed = true;
                    found->gpu.reset();
                }
            }
            for (uint32 index = 0; index < recent->count; ++index)
            {
                const RenderGpuFrameTimingSample& sample = recent->samples[index];
                const auto frame = std::lower_bound(
                    frames.begin(), frames.end(), sample.sourceFrameSequence,
                    [](const SampleBenchmarkFrame& value, uint64 sequence)
                    {
                        return value.sequence < sequence;
                    });
                if (frame != frames.end() &&
                    frame->sequence == sample.sourceFrameSequence && !frame->gpu && !frame->gpuReadbackFailed)
                {
                    frame->gpu = sample;
                }
            }
        }

        [[nodiscard]] bool WriteBenchmarkFrameSeries(
            const SampleRunnerCLIOptions& options,
            uint64 surfaceGeneration,
            const std::vector<SampleBenchmarkFrame>& frames)
        {
            nlohmann::json rows = nlohmann::json::array();
            size_t gpuSampleCount = 0;
            for (const SampleBenchmarkFrame& frame : frames)
            {
                const RenderCpuFramePhaseDurations& cpu = frame.cpu;
                nlohmann::json gpuRow = nullptr;
                if (frame.gpu)
                {
                    const RenderGpuFrameTimingSample& gpu = *frame.gpu;
                    gpuRow = {
                        {"terminalCriticalPathMs", gpu.terminalCriticalPathMilliseconds},
                        {"completionValue", gpu.completionValue},
                        {"startTimestamp", gpu.startTimestamp},
                        {"endTimestamp", gpu.endTimestamp},
                        {"elapsedTimestampTicks", gpu.elapsedTimestampTicks},
                        {"timestampFrequency", gpu.timestampFrequency},
                        {"timestampValidBits", gpu.timestampValidBits},
                    };
                    ++gpuSampleCount;
                }
                rows.push_back({
                    {"tick", frame.tick},
                    {"sourceFrameSequence", frame.sequence},
                    {"cpuNs", {
                        {"accepted", cpu.acceptedFrameTotal},
                        {"visibility", cpu.visibilityAndDrawPlanning},
                        {"prepare", cpu.renderPrepare},
                        {"policy", cpu.policy},
                        {"graphBuild", cpu.graphBuild},
                        {"graphCompile", cpu.graphCompile},
                        {"graphRecord", cpu.graphRealizeRecord},
                        {"submit", cpu.frameEndSubmit},
                        {"present", cpu.present},
                    }},
                    {"gpu", std::move(gpuRow)},
                });
                if (frame.preparedAhead)
                    rows.back()["preparedAhead"] = true;
                if (options.showcaseProfile != SampleShowcaseProfile::Legacy)
                {
                    rows.back()["presentIntervalNs"] = frame.presentIntervalNs;
                    rows.back()["cpuNs"]["frameApply"] = cpu.frameApply;
                    rows.back()["cpuNs"]["frameBeginAcquire"] = cpu.frameBeginAcquire;
                    rows.back()["work"] = {
                        {"visibleObjects", frame.visibleObjects},
                        {"packetReferenceCount", frame.packetReferenceCount},
                        {"packetReferenceBytes", frame.packetReferenceCount * sizeof(RenderDrawPacketReference)},
                        {"opaqueDraws", frame.opaqueDraws ? nlohmann::json(*frame.opaqueDraws) : nlohmann::json(nullptr)},
                        {"directionalShadowDraws", frame.directionalShadowDraws},
                        {"localShadowDraws", frame.localShadowDraws},
                        {"gpuSceneAllocationBytes", frame.gpuSceneAllocationBytes},
                        {"gpuSceneUploadBytes", frame.gpuSceneUploadBytes},
                    };
                    rows.back()["submission"] = {
                        {"selectedTier", frame.selectedTier},
                        {"executedTier", frame.executedTier},
                        {"tierFallbackReason", frame.tierFallbackReason},
                        {"directOpaqueDraws", frame.directOpaqueDraws},
                        {"indirectOpaqueBatches", frame.indirectOpaqueBatches},
                        {"indirectSourcePackets", frame.indirectSourcePackets},
                    };
                    if (!options.virtualGeometryDescriptor.empty())
                    {
                        rows.back()["submission"]["virtualGeometryBatches"] = frame.virtualGeometryBatches;
                        rows.back()["submission"]["virtualGeometryCommands"] = frame.virtualGeometryCommands;
                    }
                    if (options.deferredDirectInstancing)
                    {
                        rows.back()["deferredInstancing"] = SerializeDeferredDirectWork(frame.deferredInstancing);
                    }
                    rows.back()["memoryQuerySupported"] = frame.memoryQuerySupported;
                    if (frame.memoryQuerySupported && frame.sequence % 30u == 0u)
                    {
                        rows.back()["deviceLocalMemory"] = {
                            {"budgetBytes", frame.deviceLocalBudgetBytes},
                            {"usageBytes", frame.deviceLocalUsageBytes},
                            {"queryNs", frame.memoryQueryNanoseconds},
                        };
                    }
                    if (frame.graphSetup)
                    {
                        rows.back()["graphSetup"] = SerializeGraphSetup(*frame.graphSetup);
                        if (frame.cpu.handoff)
                        {
                            rows.back()["handoffNs"] = {
                                {"publishToAcquire", frame.cpu.handoff->publishToAcquireNs},
                                {"acquireToConsume", frame.cpu.handoff->acquireToConsumeNs},
                            };
                        }
                        rows.back()["hostNs"] = {
                            {"sampleUpdate", frame.sampleUpdateNs}, {"engineTick", frame.engineTickNs},
                            {"frameWait", frame.frameWaitNs}, {"toMeasurement", frame.hostToSampleNs},
                            {"extractionWithinTick", frame.extractionNs},
                        };
                    }
                }
            }
            nlohmann::json report{
                {"schema", "RVX.SampleBenchmarkFrameSeries"},
                {"schemaVersion", 1},
                {"runId", ReadEnvironmentString("RVX_VALIDATION_RUN_ID")},
                {"sample", options.sampleId},
                {"view", options.viewBookmarkId},
                {"renderPath", GetSampleRenderPathName(options.renderPath)},
                {"surfaceGeneration", surfaceGeneration},
                {"warmupFrames", BenchmarkWarmupFrames},
                {"requestedMeasuredFrames", options.common.frames},
                {"cpuSampleCount", frames.size()},
                {"gpuSampleCount", gpuSampleCount},
                {"rows", std::move(rows)},
            };
            if (options.showcaseProfile != SampleShowcaseProfile::Legacy)
            {
                report["showcaseProfile"] = GetSampleShowcaseProfileName(options.showcaseProfile);
                report["presentIntervalClock"] = "render-steady-clock-present-return";
            }
            std::error_code fileError;
            if (std::filesystem::exists(options.benchmarkFrameSeriesPath, fileError) || fileError)
            {
                return false;
            }
            std::ofstream output(options.benchmarkFrameSeriesPath, std::ios::binary);
            output << report.dump(2) << '\n';
            output.close();
            return output.good();
        }

        [[nodiscard]] bool HasGPUSceneCullingQualificationComparison(
            const SampleRenderDiagnostics& diagnostics) noexcept
        {
            return HasRequiredGPUCullingQualificationComparison(diagnostics);
        }

        [[nodiscard]] bool HasMatchedGPUSceneCullingQualification(
            const SampleRenderDiagnostics& diagnostics) noexcept
        {
            return HasRequiredGPUCullingQualificationMatch(diagnostics);
        }

        [[nodiscard]] const char* GetPhysicsBackendName(
            Physics::PhysicsBackendType backend)
        {
            switch (backend)
            {
                case Physics::PhysicsBackendType::Auto:
                    return "auto";
                case Physics::PhysicsBackendType::BuiltIn:
                    return "built-in";
                case Physics::PhysicsBackendType::Jolt:
                    return "jolt";
            }
            return "unavailable";
        }

        [[nodiscard]] SampleEcsRuntimeDiagnostics MakeEcsRuntimeDiagnostics(
            const SceneECS::SceneEcsDiagnosticsSnapshot& scene,
            const WorldEcsRuntimeServicesDiagnostics& services)
        {
            SampleEcsRuntimeDiagnostics result;
            result.available = services.available && services.initialized &&
                scene.sceneRuntimeId.IsValid() &&
                scene.sceneRuntimeId.GetValue() == services.sceneRuntimeId;
            result.sceneRuntimeId = scene.sceneRuntimeId.GetValue();
            result.sceneFrameSequence = scene.frameSequence;
            result.sceneFixedStepSequence = scene.fixedStepSequence;
            result.sceneSnapshotRevision = scene.sceneSnapshotRevision;
            result.entityCount = scene.entityCount;
            result.pendingDestroyEntityCount = scene.pendingDestroyCount;
            result.cleanupRequiredEntityCount = scene.cleanupRequiredCount;
            result.retiringEntityCount = scene.retiringCount;
            result.recyclableEntityCount = scene.recyclableCount;
            result.spatialEntryCount = scene.spatialEntryCount;
            result.nextStructuralJournalSequence = scene.nextStructuralSequence;
            result.nextCleanupJournalSequence = scene.nextCleanupSequence;
            result.cleanupJournalContinuityLossCount =
                scene.cleanupContinuityLossCount;
            result.queuedCommandBufferCount = scene.queuedCommandBufferCount;
            result.appliedCommandBufferCount = scene.appliedCommandBufferCount;
            result.rejectedCommandBufferCount = scene.rejectedCommandBufferCount;
            result.localTransformWriteVersion = scene.localTransformWriteVersion;
            result.renderWorldTransformWriteVersion =
                scene.renderWorldTransformWriteVersion;
            result.physicsBodySideTableEntryCount =
                services.physicsBridgeBindingSideTableEntryCount;
            result.animationBindingSideTableEntryCount =
                services.animationBindingSideTableEntryCount;
            result.resourceAnimationPlaybackSideTableEntryCount =
                services.resourceAnimationPlaybackSideTableEntryCount;
            result.audioPlaybackSideTableEntryCount =
                services.audioPlaybackSideTableEntryCount;
            result.scriptInstanceSideTableEntryCount =
                services.scriptInstanceSideTableEntryCount;
            result.particleFeatureSnapshotCount =
                services.particleFeatureSnapshotCount;
            result.waterFeatureSnapshotCount = services.waterFeatureSnapshotCount;
            result.terrainFeatureSnapshotCount =
                services.terrainFeatureSnapshotCount;
            result.trackedModelRequestCount = services.trackedModelRequestCount;
            result.trackedEnvironmentRequestCount =
                services.trackedEnvironmentRequestCount;
            result.trackedAnimationRequestCount =
                services.trackedAnimationRequestCount;
            result.legacyFallbackCount = 0;
            return result;
        }

        void SetError(std::string* outError, std::string error)
        {
            if (outError)
            {
                *outError = std::move(error);
            }
        }

        AssessmentMetricValue MakeAssessmentMetric(
            const char* code,
            const char* unit,
            const char* description,
            AssessmentScalar value)
        {
            return {{AssessmentCode(code), unit, description},
                    DiagnosticValue<AssessmentScalar>::Available(
                        std::move(value))};
        }

        AssessmentMetricValue MakeUnavailableAssessmentMetric(
            const char* code,
            const char* unit,
            const char* description,
            std::string reason)
        {
            return {{AssessmentCode(code), unit, description},
                    DiagnosticValue<AssessmentScalar>::Unavailable(
                        std::move(reason))};
        }

        void AppendFrameTimingAssessmentMetrics(
            FrameworkAssessmentSession& session,
            AssessmentSnapshot& snapshot,
            const RenderDiagnosticsSnapshot* diagnostics,
            bool requireGpuTiming,
            bool includeCpuTiming,
            bool includeGpuCapabilityObservation,
            bool includeGpuLossFinding)
        {
            constexpr const char* CpuUnavailableReason =
                "No successfully presented frame CPU timing sample is available.";
            constexpr const char* GpuUnavailableReason =
                "No completion-owned Graphics frame timing sample is available.";

            const RenderCpuFrameTimingDiagnostics* cpu =
                diagnostics != nullptr ? &diagnostics->cpuFrameTiming : nullptr;
            const RenderGpuFrameTimingDiagnostics* gpu =
                diagnostics != nullptr ? &diagnostics->gpuFrameTiming : nullptr;

            bool cpuTimingMatchesCompletedScene = false;
            std::string cpuTimingReason = CpuUnavailableReason;
            if (cpu == nullptr)
            {
                cpuTimingReason =
                    "Render diagnostics are unavailable for CPU timing provenance.";
            }
            else if (!cpu->phases.IsAvailable())
            {
                cpuTimingReason = cpu->phases.GetReason();
                if (cpuTimingReason.empty())
                {
                    cpuTimingReason = CpuUnavailableReason;
                }
            }
            else if (diagnostics == nullptr || !diagnostics->sceneValues.available)
            {
                cpuTimingReason =
                    "CPU timing cannot be matched because completed RenderScene values are unavailable.";
            }
            else if (cpu->sourceFrameSequence ==
                         diagnostics->lastPresentedFrameSequence &&
                     cpu->requiredSceneRevision ==
                         diagnostics->sceneValues.requiredSceneRevision &&
                     cpu->appliedSceneRevision ==
                         diagnostics->sceneValues.appliedSceneRevision)
            {
                cpuTimingMatchesCompletedScene = true;
            }
            else
            {
                cpuTimingReason =
                    "CPU timing provenance mismatch with the completed RenderScene snapshot: source=" +
                    std::to_string(cpu->sourceFrameSequence) +
                    ", presented=" +
                    std::to_string(diagnostics->lastPresentedFrameSequence) +
                    ", required=" +
                    std::to_string(cpu->requiredSceneRevision) +
                    ", sceneRequired=" +
                    std::to_string(diagnostics->sceneValues.requiredSceneRevision) +
                    ", applied=" +
                    std::to_string(cpu->appliedSceneRevision) +
                    ", sceneApplied=" +
                    std::to_string(diagnostics->sceneValues.appliedSceneRevision) +
                    ".";
            }

            const auto appendCpu = [&snapshot, cpu, cpuTimingMatchesCompletedScene,
                                    &cpuTimingReason, includeCpuTiming](
                                       const char* code,
                                       const char* description,
                                       uint64 RenderCpuFramePhaseDurations::*member)
            {
                if (!includeCpuTiming)
                {
                    return;
                }
                if (cpuTimingMatchesCompletedScene)
                {
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        code, "ns", description,
                        (*cpu->phases.GetValue()).*member));
                    return;
                }
                snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                    code, "ns", description, cpuTimingReason));
            };
            appendCpu("RENDER.CPU.FRAME_APPLY_NS",
                      "CPU duration of persistent RenderScene frame application.",
                      &RenderCpuFramePhaseDurations::frameApply);
            appendCpu("RENDER.CPU.FRAME_BEGIN_ACQUIRE_NS",
                      "CPU duration of the complete frame-slot acquire and begin call.",
                      &RenderCpuFramePhaseDurations::frameBeginAcquire);
            appendCpu("RENDER.CPU.RENDER_PREPARE_NS",
                      "CPU duration of SceneRenderer frame preparation.",
                      &RenderCpuFramePhaseDurations::renderPrepare);
            appendCpu("RENDER.CPU.POLICY_NS",
                      "CPU duration of render policy configuration and resolution.",
                      &RenderCpuFramePhaseDurations::policy);
            appendCpu("RENDER.CPU.GRAPH_BUILD_NS",
                      "CPU duration of RenderGraph definition construction.",
                      &RenderCpuFramePhaseDurations::graphBuild);
            appendCpu("RENDER.CPU.GRAPH_COMPILE_NS",
                      "CPU duration of immutable RenderGraph plan compilation.",
                      &RenderCpuFramePhaseDurations::graphCompile);
            appendCpu("RENDER.CPU.GRAPH_REALIZE_RECORD_NS",
                      "CPU duration of graph realization and command recording.",
                      &RenderCpuFramePhaseDurations::graphRealizeRecord);
            appendCpu("RENDER.CPU.FRAME_END_SUBMIT_NS",
                      "CPU duration of the complete frame submission call.",
                      &RenderCpuFramePhaseDurations::frameEndSubmit);
            appendCpu("RENDER.CPU.PRESENT_NS",
                      "CPU duration of the presentation call.",
                      &RenderCpuFramePhaseDurations::present);
            appendCpu("RENDER.CPU.ACCEPTED_FRAME_TOTAL_NS",
                      "CPU duration of the complete successful ConsumeFrameV5 call.",
                      &RenderCpuFramePhaseDurations::acceptedFrameTotal);

            const auto appendCpuProvenance = [&snapshot, cpu,
                                              cpuTimingMatchesCompletedScene,
                                              &cpuTimingReason,
                                              includeCpuTiming](
                                                 const char* code,
                                                 const char* description,
                                                 uint64 value)
            {
                if (!includeCpuTiming)
                {
                    return;
                }
                if (cpuTimingMatchesCompletedScene)
                {
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        code, "provenance", description, value));
                    return;
                }
                snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                    code, "provenance", description, cpuTimingReason));
            };
            appendCpuProvenance("RENDER.CPU.SOURCE_FRAME_SEQUENCE",
                                "Source frame sequence owning this CPU timing sample.",
                                cpu != nullptr ? cpu->sourceFrameSequence : 0);
            appendCpuProvenance("RENDER.CPU.REQUIRED_SCENE_REVISION",
                                "Scene revision required by the CPU timing sample.",
                                cpu != nullptr ? cpu->requiredSceneRevision : 0);
            appendCpuProvenance("RENDER.CPU.APPLIED_SCENE_REVISION",
                                "Scene revision applied by the CPU timing sample.",
                                cpu != nullptr ? cpu->appliedSceneRevision : 0);

            const bool gpuSupported =
                gpu != nullptr && gpu->timestampFrequency != 0;
            if (includeGpuCapabilityObservation)
            {
                AssessmentCapability gpuCapability;
                gpuCapability.code =
                    AssessmentCode("RENDER.GPU.GRAPHICS_TIMESTAMP");
                gpuCapability.description =
                    "Completion-owned Graphics timestamp timing can be observed.";
                gpuCapability.gating = false;

                AssessmentCapabilityObservation capabilityObservation;
                capabilityObservation.capability = std::move(gpuCapability);
                capabilityObservation.checkpoint =
                    AssessmentCheckpoints::ScenarioStable;
                capabilityObservation.value =
                    DiagnosticValue<bool>::Available(gpuSupported);
                capabilityObservation.reason = gpuSupported
                    ? "The startup RHI capability snapshot exposes Graphics timestamp timing."
                    : (gpu != nullptr &&
                       !gpu->terminalCriticalPathMilliseconds.GetReason().empty()
                           ? gpu->terminalCriticalPathMilliseconds.GetReason()
                           : GpuUnavailableReason);
                static_cast<void>(session.RecordCapabilityObservation(
                    std::move(capabilityObservation)));
            }

            const auto appendGpu = [&snapshot, gpu](
                                       const char* code,
                                       const char* unit,
                                       const char* description,
                                       auto value)
            {
                if (gpu != nullptr &&
                    gpu->terminalCriticalPathMilliseconds.IsAvailable() &&
                    value != 0)
                {
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        code, unit, description, value));
                    return;
                }
                const std::string reason =
                    gpu != nullptr
                        ? (gpu->terminalCriticalPathMilliseconds.IsAvailable()
                               ? "Completion-owned Graphics timing did not retain non-zero provenance."
                               : gpu->terminalCriticalPathMilliseconds.GetReason())
                        : GpuUnavailableReason;
                snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                    code, unit, description, reason));
            };
            if (gpu != nullptr &&
                gpu->terminalCriticalPathMilliseconds.IsAvailable())
            {
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "RENDER.GPU.TERMINAL_CRITICAL_PATH_MS", "ms",
                    "Completion-owned Graphics prelude-to-terminal critical path.",
                    *gpu->terminalCriticalPathMilliseconds.GetValue()));
            }
            else
            {
                snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                    "RENDER.GPU.TERMINAL_CRITICAL_PATH_MS", "ms",
                    "Completion-owned Graphics prelude-to-terminal critical path.",
                    gpu != nullptr
                        ? gpu->terminalCriticalPathMilliseconds.GetReason()
                        : GpuUnavailableReason));
            }
            appendGpu("RENDER.GPU.SOURCE_FRAME_SEQUENCE", "provenance",
                      "Source frame sequence explicitly bound to this GPU timing sample.",
                      gpu != nullptr ? gpu->sourceFrameSequence : uint64{0});
            appendGpu("RENDER.GPU.COMPLETION_VALUE", "provenance",
                      "Exact Graphics completion value that made this GPU sample readable.",
                      gpu != nullptr ? gpu->completionValue : uint64{0});

            if (includeGpuLossFinding && gpuSupported && gpu != nullptr &&
                (gpu->lostSampleCount != 0 || gpu->droppedSampleCount != 0))
            {
                Finding finding;
                finding.code = AssessmentCode("RENDER.GPU.TIMING.SAMPLE_LOSS");
                finding.subsystemCode = AssessmentCode("RENDER.GPU");
                finding.invariantCode =
                    AssessmentCode("RENDER.GPU.TIMING.COMPLETION_INTEGRITY");
                finding.checkpoint = AssessmentCheckpoints::ScenarioStable;
                finding.classification = FindingClass::InstrumentationGap;
                finding.severity = requireGpuTiming ? FindingSeverity::Error
                                                    : FindingSeverity::Warning;
                finding.confidence = FindingConfidence::Confirmed;
                finding.summary =
                    "Completion-owned Graphics timing lost or dropped one or more samples.";
                finding.expected = "0 lost and 0 dropped Graphics timing samples.";
                finding.observed = "lost=" +
                    std::to_string(gpu->lostSampleCount) + ", dropped=" +
                    std::to_string(gpu->droppedSampleCount);
                finding.gating = requireGpuTiming;
                if (requireGpuTiming)
                {
                    finding.blockingReason =
                        "Required Graphics timing provenance is incomplete.";
                }
                static_cast<void>(session.RecordFinding(std::move(finding)));
            }
        }

        void AddAssessmentContractMetric(SampleAssessmentContract& contract,
                                         const char* code,
                                         const char* unit,
                                         const char* description)
        {
            const AssessmentCode assessmentCode(code);
            const auto existing = std::find_if(
                contract.metrics.begin(), contract.metrics.end(),
                [&assessmentCode](const AssessmentMetric& metric)
                {
                    return metric.code == assessmentCode;
                });
            if (existing == contract.metrics.end())
            {
                contract.metrics.push_back(
                    {assessmentCode, unit, description});
            }
        }

        void ExtendAssessmentContractWithTiming(
            SampleAssessmentContract& contract,
            SampleAssessmentProfile profile,
            bool graphicsTimestampSupported)
        {
            if (contract.revision.find("timing-v1") == std::string::npos)
            {
                contract.revision += contract.revision.empty() ? "timing-v1"
                                                               : "+timing-v1";
            }

            const AssessmentCode capabilityCode(
                "RENDER.GPU.GRAPHICS_TIMESTAMP");
            const auto capability = std::find_if(
                contract.capabilities.begin(), contract.capabilities.end(),
                [&capabilityCode](const AssessmentCapability& candidate)
                {
                    return candidate.code == capabilityCode;
                });
            if (capability == contract.capabilities.end())
            {
                contract.capabilities.push_back(
                    {capabilityCode,
                     "Completion-owned Graphics timestamp timing can be observed.",
                     false,
                     {}});
            }

            if (profile == SampleAssessmentProfile::Smoke)
            {
                return;
            }

            static constexpr std::array<std::tuple<const char*, const char*, const char*>, 13>
                CpuMetrics{{
                    {"RENDER.CPU.FRAME_APPLY_NS", "ns", "CPU duration of persistent RenderScene frame application."},
                    {"RENDER.CPU.FRAME_BEGIN_ACQUIRE_NS", "ns", "CPU duration of the complete frame-slot acquire and begin call."},
                    {"RENDER.CPU.RENDER_PREPARE_NS", "ns", "CPU duration of SceneRenderer frame preparation."},
                    {"RENDER.CPU.POLICY_NS", "ns", "CPU duration of render policy configuration and resolution."},
                    {"RENDER.CPU.GRAPH_BUILD_NS", "ns", "CPU duration of RenderGraph definition construction."},
                    {"RENDER.CPU.GRAPH_COMPILE_NS", "ns", "CPU duration of immutable RenderGraph plan compilation."},
                    {"RENDER.CPU.GRAPH_REALIZE_RECORD_NS", "ns", "CPU duration of graph realization and command recording."},
                    {"RENDER.CPU.FRAME_END_SUBMIT_NS", "ns", "CPU duration of the complete frame submission call."},
                    {"RENDER.CPU.PRESENT_NS", "ns", "CPU duration of the presentation call."},
                    {"RENDER.CPU.ACCEPTED_FRAME_TOTAL_NS", "ns", "CPU duration of the complete successful ConsumeFrameV5 call."},
                    {"RENDER.CPU.SOURCE_FRAME_SEQUENCE", "provenance", "Source frame sequence owning this CPU timing sample."},
                    {"RENDER.CPU.REQUIRED_SCENE_REVISION", "provenance", "Scene revision required by the CPU timing sample."},
                    {"RENDER.CPU.APPLIED_SCENE_REVISION", "provenance", "Scene revision applied by the CPU timing sample."},
                }};
            for (const auto& [code, unit, description] : CpuMetrics)
            {
                AddAssessmentContractMetric(contract, code, unit, description);
            }

            if (graphicsTimestampSupported)
            {
                AddAssessmentContractMetric(
                    contract, "RENDER.GPU.TERMINAL_CRITICAL_PATH_MS", "ms",
                    "Completion-owned Graphics prelude-to-terminal critical path.");
                AddAssessmentContractMetric(
                    contract, "RENDER.GPU.SOURCE_FRAME_SEQUENCE", "provenance",
                    "Source frame sequence explicitly bound to this GPU timing sample.");
                AddAssessmentContractMetric(
                    contract, "RENDER.GPU.COMPLETION_VALUE", "provenance",
                    "Exact Graphics completion value that made this GPU sample readable.");
            }
        }

        void AppendRenderUploadWorkAssessmentMetrics(
            AssessmentSnapshot& snapshot,
            const char* codePrefix,
            const RenderUploadWorkDiagnostics& diagnostics)
        {
            const std::string prefix(codePrefix);
            snapshot.metrics.push_back(MakeAssessmentMetric(
                (prefix + ".CPU_COPIED_BYTES").c_str(), "bytes",
                "CPU payload bytes copied through mapped upload ranges.",
                diagnostics.cpuCopiedPayloadBytes));
            snapshot.metrics.push_back(MakeAssessmentMetric(
                (prefix + ".COMMITTED_BYTES").c_str(), "bytes",
                "Payload bytes with a successful mapped-write receipt.",
                diagnostics.committedPayloadBytes));
            snapshot.metrics.push_back(MakeAssessmentMetric(
                (prefix + ".MAPPED_RANGE_COUNT").c_str(), "count",
                "Contiguous mapped upload ranges attempted.",
                static_cast<uint64>(diagnostics.mappedRangeCount)));
            snapshot.metrics.push_back(MakeAssessmentMetric(
                (prefix + ".COMMITTED_RANGE_COUNT").c_str(), "count",
                "Contiguous mapped upload ranges with a successful receipt.",
                static_cast<uint64>(diagnostics.committedRangeCount)));
            snapshot.metrics.push_back(MakeAssessmentMetric(
                (prefix + ".GPU_COPY_BYTES").c_str(), "bytes",
                "GPU copy bytes associated with a valid submission token.",
                diagnostics.gpuCopyBytes));
            snapshot.metrics.push_back(MakeAssessmentMetric(
                (prefix + ".GPU_COPY_RANGE_COUNT").c_str(), "count",
                "GPU copy ranges associated with a valid submission token.",
                static_cast<uint64>(diagnostics.gpuCopyRangeCount)));
            if (diagnostics.hostVisibilitySynchronizedBytes.IsAvailable())
            {
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    (prefix + ".HOST_VISIBILITY_SYNCHRONIZED_BYTES").c_str(),
                    "bytes",
                    "Host-visible bytes evidenced by mapped-write receipts.",
                    *diagnostics.hostVisibilitySynchronizedBytes.GetValue()));
            }
            else
            {
                snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                    (prefix + ".HOST_VISIBILITY_SYNCHRONIZED_BYTES").c_str(),
                    "bytes",
                    "Host-visible bytes evidenced by mapped-write receipts.",
                    diagnostics.hostVisibilitySynchronizedBytes.GetReason()));
            }
        }

        void AppendResourceDiagnosticMetric(
            AssessmentSnapshot& snapshot,
            const char* code,
            const char* unit,
            const char* description,
            const DiagnosticValue<uint64>& value)
        {
            if (value.IsAvailable())
            {
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    code, unit, description, *value.GetValue()));
                return;
            }

            snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                code, unit, description, value.GetReason()));
        }

        void AppendResourceDiagnosticsMetrics(
            AssessmentSnapshot& snapshot,
            const ResourceDiagnosticsSnapshot& diagnostics)
        {
            const auto appendCount =
                [&snapshot](const char* code,
                            const char* description,
                            uint64 value)
                {
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        code, "count", description, value));
                };
            const auto appendBytes =
                [&snapshot](const char* code,
                            const char* description,
                            uint64 value)
                {
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        code, "bytes", description, value));
                };

            appendCount("RESOURCE.ACTIVE_OPERATIONS",
                        "Active coalesced resource operations.",
                        diagnostics.activeOperations);
            appendCount("RESOURCE.ACTIVE_SUBSCRIBERS",
                        "Active resource request subscribers.",
                        diagnostics.activeSubscribers);
            appendCount("RESOURCE.PENDING_ASYNC_JOBS",
                        "Worker resource jobs that have not completed.",
                        diagnostics.pendingAsyncJobs);
            appendCount("RESOURCE.PENDING_ASYNC_COMPLETIONS",
                        "Worker completions awaiting owner-thread publication.",
                        diagnostics.pendingAsyncCompletions);

            appendCount("RESOURCE.CACHE_ENTRY_COUNT",
                        "Resource cache entry count.",
                        diagnostics.cacheEntryCount);
            appendBytes("RESOURCE.CACHE_CPU_BYTES",
                        "CPU bytes retained by the resource cache.",
                        diagnostics.cacheCPUBytes);
            appendBytes("RESOURCE.CACHE_GPU_BYTES",
                        "GPU-byte accounting retained by the resource cache.",
                        diagnostics.cacheGPUBytes);
            appendCount("RESOURCE.CACHE_HITS",
                        "Resource cache hits.", diagnostics.cacheHits);
            appendCount("RESOURCE.CACHE_MISSES",
                        "Resource cache misses.", diagnostics.cacheMisses);
            AppendResourceDiagnosticMetric(
                snapshot,
                "RESOURCE.SOURCE_READ_OPERATIONS",
                "count",
                "Measured source-read operations.",
                diagnostics.sourceReadOperationCount);
            AppendResourceDiagnosticMetric(
                snapshot,
                "RESOURCE.SOURCE_READ_BYTES",
                "bytes",
                "Measured source bytes read.",
                diagnostics.sourceReadBytes);
            appendCount("RESOURCE.CANCELLED_LOADS",
                        "Cancelled resource load operations.",
                        diagnostics.cancelledLoadCount);

            appendCount("RESOURCE.DECODE_QUEUED",
                        "Texture decodes queued under the decoded-byte budget.",
                        diagnostics.decodeQueuedCount);
            appendCount("RESOURCE.DECODE_ACTIVE",
                        "Texture decodes currently executing.",
                        diagnostics.decodeActiveCount);
            appendCount("RESOURCE.DECODE_COMPLETED",
                        "Completed texture decodes.",
                        diagnostics.decodeCompletedCount);
            appendCount("RESOURCE.DECODE_FAILED",
                        "Failed texture decodes.",
                        diagnostics.decodeFailedCount);
            appendCount("RESOURCE.DECODE_CANCELLED",
                        "Cancelled texture decodes.",
                        diagnostics.decodeCancelledCount);
            appendBytes("RESOURCE.DECODE_COMPLETED_BYTES",
                        "Decoded texture bytes completed by streaming.",
                        diagnostics.decodeCompletedBytes);
            appendBytes("RESOURCE.DECODE_RESERVED_BYTES",
                        "Decoded-byte budget currently reserved.",
                        diagnostics.decodeReservedBytes);
            appendBytes("RESOURCE.DECODE_PEAK_RESERVED_BYTES",
                        "Peak decoded-byte budget reservation.",
                        diagnostics.decodePeakReservedBytes);
            appendBytes("RESOURCE.DECODE_BUDGET_BYTES",
                        "Configured decoded-byte budget.",
                        diagnostics.decodeBudgetBytes);

            appendCount("RESOURCE.PENDING_PUBLICATIONS",
                        "Prepared bundles awaiting owner publication.",
                        diagnostics.pendingPublicationCount);
            appendCount("RESOURCE.PENDING_UPLOADS",
                        "Resource uploads not yet terminal.",
                        diagnostics.pendingUploadCount);
            appendCount("RESOURCE.PENDING_REPLACEMENTS",
                        "Transactional content replacements not yet terminal.",
                        diagnostics.pendingReplacementCount);
            appendCount("RESOURCE.PENDING_ROLLBACKS",
                        "Local terminal upload requests awaiting rollback cleanup.",
                        diagnostics.pendingRollbackCount);
            appendCount("RESOURCE.PENDING_RETIREMENTS",
                        "Resource retirements awaiting GPU completion.",
                        diagnostics.pendingRetirementCount);

            appendCount("RESOURCE.ACTIVE_LEASES",
                        "Active asset residency leases.",
                        diagnostics.activeLeaseCount);
            appendCount("RESOURCE.PROTECTED_RESOURCES",
                        "Resources protected from eviction by residency leases.",
                        diagnostics.protectedResourceCount);
            appendCount("RESOURCE.QUEUED_LEASE_UNLOADS",
                        "Unload requests deferred by residency leases.",
                        diagnostics.queuedLeaseUnloadCount);
            appendCount("RESOURCE.LEASE_BLOCKED_EVICTIONS",
                        "Evictions blocked by residency leases.",
                        diagnostics.leaseBlockedEvictionCount);

            appendCount("RESOURCE.CLOSURE_UNLOAD_REQUESTS",
                        "Exact AssetKey closure-unload requests.",
                        diagnostics.closureUnloadRequestCount);
            appendCount("RESOURCE.CLOSURE_UNLOADED_RESOURCES",
                        "Resources released by exact closure unload.",
                        diagnostics.closureUnloadedResourceCount);
            appendCount("RESOURCE.CLOSURE_RETAINED_RESOURCES",
                        "Dependency resources retained by another owner.",
                        diagnostics.closureRetainedResourceCount);
            appendCount("RESOURCE.CLOSURE_UNLOAD_REJECTED",
                        "Rejected exact closure-unload requests.",
                        diagnostics.closureUnloadRejectedCount);
        }

        void AppendUnavailableResourceDiagnosticsMetrics(
            AssessmentSnapshot& snapshot,
            std::string reason)
        {
            constexpr std::array<std::tuple<const char*, const char*, const char*>, 34>
                Metrics = {{
                    {"RESOURCE.ACTIVE_OPERATIONS", "count", "Active coalesced resource operations."},
                    {"RESOURCE.ACTIVE_SUBSCRIBERS", "count", "Active resource request subscribers."},
                    {"RESOURCE.PENDING_ASYNC_JOBS", "count", "Worker resource jobs that have not completed."},
                    {"RESOURCE.PENDING_ASYNC_COMPLETIONS", "count", "Worker completions awaiting owner-thread publication."},
                    {"RESOURCE.CACHE_ENTRY_COUNT", "count", "Resource cache entry count."},
                    {"RESOURCE.CACHE_CPU_BYTES", "bytes", "CPU bytes retained by the resource cache."},
                    {"RESOURCE.CACHE_GPU_BYTES", "bytes", "GPU-byte accounting retained by the resource cache."},
                    {"RESOURCE.CACHE_HITS", "count", "Resource cache hits."},
                    {"RESOURCE.CACHE_MISSES", "count", "Resource cache misses."},
                    {"RESOURCE.SOURCE_READ_OPERATIONS", "count", "Measured source-read operations."},
                    {"RESOURCE.SOURCE_READ_BYTES", "bytes", "Measured source bytes read."},
                    {"RESOURCE.CANCELLED_LOADS", "count", "Cancelled resource load operations."},
                    {"RESOURCE.DECODE_QUEUED", "count", "Texture decodes queued under the decoded-byte budget."},
                    {"RESOURCE.DECODE_ACTIVE", "count", "Texture decodes currently executing."},
                    {"RESOURCE.DECODE_COMPLETED", "count", "Completed texture decodes."},
                    {"RESOURCE.DECODE_FAILED", "count", "Failed texture decodes."},
                    {"RESOURCE.DECODE_CANCELLED", "count", "Cancelled texture decodes."},
                    {"RESOURCE.DECODE_COMPLETED_BYTES", "bytes", "Decoded texture bytes completed by streaming."},
                    {"RESOURCE.DECODE_RESERVED_BYTES", "bytes", "Decoded-byte budget currently reserved."},
                    {"RESOURCE.DECODE_PEAK_RESERVED_BYTES", "bytes", "Peak decoded-byte budget reservation."},
                    {"RESOURCE.DECODE_BUDGET_BYTES", "bytes", "Configured decoded-byte budget."},
                    {"RESOURCE.PENDING_PUBLICATIONS", "count", "Prepared bundles awaiting owner publication."},
                    {"RESOURCE.PENDING_UPLOADS", "count", "Resource uploads not yet terminal."},
                    {"RESOURCE.PENDING_REPLACEMENTS", "count", "Transactional content replacements not yet terminal."},
                    {"RESOURCE.PENDING_ROLLBACKS", "count", "Local terminal upload requests awaiting rollback cleanup."},
                    {"RESOURCE.PENDING_RETIREMENTS", "count", "Resource retirements awaiting GPU completion."},
                    {"RESOURCE.ACTIVE_LEASES", "count", "Active asset residency leases."},
                    {"RESOURCE.PROTECTED_RESOURCES", "count", "Resources protected from eviction by residency leases."},
                    {"RESOURCE.QUEUED_LEASE_UNLOADS", "count", "Unload requests deferred by residency leases."},
                    {"RESOURCE.LEASE_BLOCKED_EVICTIONS", "count", "Evictions blocked by residency leases."},
                    {"RESOURCE.CLOSURE_UNLOAD_REQUESTS", "count", "Exact AssetKey closure-unload requests."},
                    {"RESOURCE.CLOSURE_UNLOADED_RESOURCES", "count", "Resources released by exact closure unload."},
                    {"RESOURCE.CLOSURE_RETAINED_RESOURCES", "count", "Dependency resources retained by another owner."},
                    {"RESOURCE.CLOSURE_UNLOAD_REJECTED", "count", "Rejected exact closure-unload requests."},
                }};
            for (const auto& [code, unit, description] : Metrics)
            {
                snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                    code, unit, description, reason));
            }
        }

        bool RecordRuntimeAssessmentSnapshot(
            FrameworkAssessmentSession& session,
            bool physicsRequested,
            const AssessmentCheckpoint& checkpoint,
            const SceneECS::SceneEcsRuntime* scene,
            const Resource::IResourceDiagnosticsView* resourceDiagnostics,
            const IWorldEcsRuntimeServices* runtimeServices,
            const RenderDiagnosticsSnapshot* renderDiagnostics,
            const Engine* engine,
            uint64 worldCount,
            bool requireGpuTiming)
        {
            AssessmentSnapshot snapshot;
            snapshot.checkpoint = checkpoint;

            if (scene != nullptr)
            {
                const SceneECS::SceneEcsDiagnosticsSnapshot diagnostics =
                    scene->GetDiagnosticsSnapshot();
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "SCENE.ENTITY_COUNT", "count", "Live ECS entity count.",
                    static_cast<uint64>(diagnostics.entityCount)));
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "SCENE.PENDING_DESTROY_COUNT", "count",
                    "ECS entities awaiting cleanup.",
                    static_cast<uint64>(diagnostics.pendingDestroyCount)));
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "SCENE.CLEANUP_REQUIRED_COUNT", "count",
                    "ECS entities waiting for external cleanup.",
                    static_cast<uint64>(diagnostics.cleanupRequiredCount)));
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "SCENE.RETIRING_COUNT", "count",
                    "ECS entities waiting for retirement proof.",
                    static_cast<uint64>(diagnostics.retiringCount)));
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "SCENE.RECYCLABLE_COUNT", "count",
                    "ECS entities ready for generation recycle.",
                    static_cast<uint64>(diagnostics.recyclableCount)));
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "SCENE.SNAPSHOT_REVISION", "revision",
                    "Frozen ECS scene snapshot revision.",
                    diagnostics.sceneSnapshotRevision));
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "SCENE.STRUCTURAL_SEQUENCE", "sequence",
                    "Next ECS structural journal sequence.",
                    diagnostics.nextStructuralSequence));
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "SCENE.COMMAND_BUFFER_QUEUED", "count",
                    "Queued ECS command buffers.",
                    static_cast<uint64>(diagnostics.queuedCommandBufferCount)));
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "SCENE.COMMAND_BUFFER_APPLIED", "count",
                    "Applied ECS command buffers.", diagnostics.appliedCommandBufferCount));
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "SCENE.COMMAND_BUFFER_REJECTED", "count",
                    "Rejected ECS command buffers.", diagnostics.rejectedCommandBufferCount));
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "SCENE.CLEANUP_CONTINUITY_LOSS", "count",
                    "ECS cleanup journal continuity losses.",
                    diagnostics.cleanupContinuityLossCount));
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "SCENE.LOCAL_TRANSFORM_WRITE_VERSION", "version",
                    "Local transform fragment write version.",
                    diagnostics.localTransformWriteVersion));
            }
            else
            {
                constexpr const char* Reason =
                    "ECS scene runtime is unavailable at this lifecycle checkpoint.";
                static constexpr std::array<std::tuple<const char*, const char*, const char*>, 12>
                    Metrics{{
                        {"SCENE.ENTITY_COUNT", "count", "Live ECS entity count."},
                        {"SCENE.PENDING_DESTROY_COUNT", "count", "ECS entities awaiting cleanup."},
                        {"SCENE.CLEANUP_REQUIRED_COUNT", "count", "ECS entities waiting for external cleanup."},
                        {"SCENE.RETIRING_COUNT", "count", "ECS entities waiting for retirement proof."},
                        {"SCENE.RECYCLABLE_COUNT", "count", "ECS entities ready for generation recycle."},
                        {"SCENE.SNAPSHOT_REVISION", "revision", "Frozen ECS scene snapshot revision."},
                        {"SCENE.STRUCTURAL_SEQUENCE", "sequence", "Next ECS structural journal sequence."},
                        {"SCENE.COMMAND_BUFFER_QUEUED", "count", "Queued ECS command buffers."},
                        {"SCENE.COMMAND_BUFFER_APPLIED", "count", "Applied ECS command buffers."},
                        {"SCENE.COMMAND_BUFFER_REJECTED", "count", "Rejected ECS command buffers."},
                        {"SCENE.CLEANUP_CONTINUITY_LOSS", "count", "ECS cleanup journal continuity losses."},
                        {"SCENE.LOCAL_TRANSFORM_WRITE_VERSION", "version", "Local transform fragment write version."},
                    }};
                for (const auto& [code, unit, description] : Metrics)
                {
                    snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                        code, unit, description, Reason));
                }
            }

            if (resourceDiagnostics != nullptr)
            {
                const Resource::ResourceDiagnosticsQueryResult result =
                    resourceDiagnostics->QueryResourceDiagnostics();
                if (result.IsAvailable())
                {
                    AppendResourceDiagnosticsMetrics(
                        snapshot, *result.snapshot.GetValue());
                }
                else
                {
                    AppendUnavailableResourceDiagnosticsMetrics(
                        snapshot, result.snapshot.GetReason());
                }
            }
            else
            {
                AppendUnavailableResourceDiagnosticsMetrics(
                    snapshot,
                    "Resource subsystem diagnostics view is unavailable.");
            }

            if (!physicsRequested)
            {
                // Omitted physics must be observed in a live World. A
                // missing diagnostics service cannot satisfy the contract.
                const auto observed = runtimeServices != nullptr
                    ? runtimeServices->GetRuntimeDiagnostics()
                    : WorldEcsRuntimeServicesDiagnostics{};
                constexpr const char* Description =
                    "The initialized World has no physics runtime or bodies.";
                if (observed.available && observed.initialized && !observed.physicsInitialized &&
                    observed.activePhysicsBodyCount == 0 && observed.physicsFixedStepSequence == 0)
                {
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        "WORLD.PHYSICS_DISABLED", "boolean", Description, true));
                }
                else
                {
                    snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                        "WORLD.PHYSICS_DISABLED", "boolean", Description,
                        "No live World diagnostic confirms the requested physics-free configuration."));
                }
            }
            else if (runtimeServices != nullptr)
            {
                const WorldEcsRuntimeServicesDiagnostics diagnostics =
                    runtimeServices->GetRuntimeDiagnostics();
                if (diagnostics.available && diagnostics.physicsInitialized)
                {
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        "PHYSICS.BODY_COUNT", "count", "Physics body count.",
                        static_cast<uint64>(diagnostics.activePhysicsBodyCount)));
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        "PHYSICS.FIXED_STEPS", "count",
                        "Completed fixed physics steps.",
                        diagnostics.executedFixedStepCount));
                }
                else
                {
                    constexpr const char* Reason =
                        "The ECS Physics runtime is unavailable.";
                    snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                        "PHYSICS.BODY_COUNT", "count", "Physics body count.",
                        Reason));
                    snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                        "PHYSICS.FIXED_STEPS", "count",
                        "Completed fixed physics steps.", Reason));
                }
            }
            else
            {
                constexpr const char* Reason =
                    "The ECS World runtime service is unavailable.";
                snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                    "PHYSICS.BODY_COUNT", "count", "Physics body count.",
                    Reason));
                snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                    "PHYSICS.FIXED_STEPS", "count",
                    "Completed fixed physics steps.", Reason));
            }

            if (renderDiagnostics != nullptr)
            {
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "RENDER.SUBMITTED_SEQUENCE", "sequence",
                    "Latest submitted render frame sequence.",
                    renderDiagnostics->lastSubmittedFrameSequence));
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "RENDER.PRESENTED_SEQUENCE", "sequence",
                    "Latest presented render frame sequence.",
                    renderDiagnostics->lastPresentedFrameSequence));
                snapshot.metrics.push_back(MakeAssessmentMetric(
                    "RENDER.PENDING_UPLOADS", "count",
                    "Render-side pending uploads.",
                    static_cast<uint64>(
                        renderDiagnostics->frameFeatures.pendingUploadCount)));
                const RenderGPUDrivenCullingDiagnostics& culling =
                    renderDiagnostics->frameFeatures.gpuDrivenCulling;
                AppendRenderUploadWorkAssessmentMetrics(
                    snapshot,
                    "RENDER.UPLOAD.GPU_DRIVEN.CANONICAL_INSTANCE",
                    culling.canonicalInstanceUploadWork);
                AppendRenderUploadWorkAssessmentMetrics(
                    snapshot,
                    "RENDER.UPLOAD.GPU_DRIVEN.CANONICAL_CANDIDATE",
                    culling.canonicalCandidateUploadWork);
                AppendRenderUploadWorkAssessmentMetrics(
                    snapshot,
                    "RENDER.UPLOAD.GPU_DRIVEN.CANONICAL_ACTIVE_ROW",
                    culling.canonicalActiveRowUploadWork);
                AppendRenderUploadWorkAssessmentMetrics(
                    snapshot,
                    "RENDER.UPLOAD.DIRECT_RASTER.INSTANCE",
                    culling.directRasterInstanceUploadWork);
                AppendRenderUploadWorkAssessmentMetrics(
                    snapshot,
                    "RENDER.UPLOAD.DIRECT_RASTER.INDEX",
                    culling.directRasterIndexUploadWork);
                AppendRenderUploadWorkAssessmentMetrics(
                    snapshot,
                    "RENDER.UPLOAD.GPU_SCENE",
                    renderDiagnostics->frameFeatures.gpuScene.uploadWork);
                static constexpr std::array<const char*,
                                             GPU_SCENE_DIAGNOSTICS_TABLE_COUNT>
                    GPUSceneUploadMetricPrefixes{{
                        "RENDER.UPLOAD.GPU_SCENE.PRIMITIVES",
                        "RENDER.UPLOAD.GPU_SCENE.BOUNDS",
                        "RENDER.UPLOAD.GPU_SCENE.TRANSFORMS",
                        "RENDER.UPLOAD.GPU_SCENE.MATERIALS",
                        "RENDER.UPLOAD.GPU_SCENE.GEOMETRIES",
                        "RENDER.UPLOAD.GPU_SCENE.DRAWS"}};
                for (uint32 tableIndex = 0;
                     tableIndex < GPU_SCENE_DIAGNOSTICS_TABLE_COUNT;
                     ++tableIndex)
                {
                    AppendRenderUploadWorkAssessmentMetrics(
                        snapshot,
                        GPUSceneUploadMetricPrefixes[tableIndex],
                        renderDiagnostics->frameFeatures.gpuScene
                            .tables[tableIndex].uploadWork);
                }
                if (renderDiagnostics->sceneValues.available)
                {
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        "RENDER.SCENE_APPLIED_REVISION", "revision",
                        "Persistent RenderScene revision consumed by the renderer.",
                        renderDiagnostics->sceneValues.appliedSceneRevision));
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        "RENDER.SCENE_REQUIRED_REVISION", "revision",
                        "Scene revision required by the consumed frame packet.",
                        renderDiagnostics->sceneValues.requiredSceneRevision));
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        "RENDER.SCENE_LIGHT_STATE_HASH", "hash",
                        "Deterministic retained RenderScene light-state hash.",
                        renderDiagnostics->sceneValues.lightStateHash));
                }
                else
                {
                    constexpr const char* SceneReason =
                        "No RenderScene frame has completed consumption at this checkpoint.";
                    snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                        "RENDER.SCENE_APPLIED_REVISION", "revision",
                        "Persistent RenderScene revision consumed by the renderer.",
                        SceneReason));
                    snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                        "RENDER.SCENE_REQUIRED_REVISION", "revision",
                        "Scene revision required by the consumed frame packet.",
                        SceneReason));
                    snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                        "RENDER.SCENE_LIGHT_STATE_HASH", "hash",
                        "Deterministic retained RenderScene light-state hash.",
                        SceneReason));
                }
            }
            else
            {
                constexpr const char* Reason =
                    "Render diagnostics are unavailable at this checkpoint.";
                snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                    "RENDER.SUBMITTED_SEQUENCE", "sequence",
                    "Latest submitted render frame sequence.", Reason));
                snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                    "RENDER.PRESENTED_SEQUENCE", "sequence",
                    "Latest presented render frame sequence.", Reason));
                snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                    "RENDER.SCENE_APPLIED_REVISION", "revision",
                    "Persistent RenderScene revision consumed by the renderer.",
                    Reason));
                snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                    "RENDER.SCENE_REQUIRED_REVISION", "revision",
                    "Scene revision required by the consumed frame packet.",
                    Reason));
            }

            const bool isStableTimingCheckpoint =
                checkpoint.code == AssessmentCheckpoints::ScenarioStable.code;
            const bool isFinalGpuTimingCheckpoint =
                checkpoint.code ==
                AssessmentCheckpoints::TeardownRenderDrained.code;
            if (isStableTimingCheckpoint || isFinalGpuTimingCheckpoint)
            {
                // CPU phases belong to the exact stable presented frame. GPU
                // samples are delayed completion-owned values: retain the
                // stable observation, then re-observe after the normal Render
                // drain so a valid last-frame sample cannot be lost merely
                // because its fence completed after readiness was latched.
                AppendFrameTimingAssessmentMetrics(
                    session,
                    snapshot,
                    renderDiagnostics,
                    requireGpuTiming,
                    isStableTimingCheckpoint,
                    isStableTimingCheckpoint,
                    isFinalGpuTimingCheckpoint);
            }

            if (engine != nullptr)
            {
                const EngineRenderRuntimeDiagnostics engineDiagnostics =
                    engine->GetRenderRuntimeDiagnostics();
                if (engineDiagnostics.available)
                {
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        "ENGINE.REQUIRED_SCENE_REVISION", "revision",
                        "Latest Scene revision accepted for render publication.",
                        engineDiagnostics.requiredSceneRevision));
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        "ENGINE.TEMPORAL_EPOCH", "epoch",
                        "Current temporal-history epoch.",
                        engineDiagnostics.temporalEpoch));
                    snapshot.metrics.push_back(MakeAssessmentMetric(
                        "ENGINE.CAMERA_CUT_REVISION", "revision",
                        "Observed active ECS camera cut revision.",
                        engineDiagnostics.cameraCutRevision));
                }
                else
                {
                    constexpr const char* EngineReason =
                        "Engine render composition is unavailable at this checkpoint.";
                    snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                        "ENGINE.REQUIRED_SCENE_REVISION", "revision",
                        "Latest Scene revision accepted for render publication.",
                        EngineReason));
                    snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                        "ENGINE.TEMPORAL_EPOCH", "epoch",
                        "Current temporal-history epoch.", EngineReason));
                    snapshot.metrics.push_back(MakeUnavailableAssessmentMetric(
                        "ENGINE.CAMERA_CUT_REVISION", "revision",
                        "Observed active ECS camera cut revision.",
                        EngineReason));
                }
            }

            snapshot.metrics.push_back(MakeAssessmentMetric(
                "ENGINE.WORLD_COUNT", "count",
                "World count at the checkpoint.", worldCount));
            return session.RecordSnapshot(std::move(snapshot));
        }

        Finding MakeHostFinding(const char* code,
                                const char* subsystem,
                                const char* invariant,
                                const AssessmentCheckpoint& checkpoint,
                                FindingClass classification,
                                FindingSeverity severity,
                                FindingConfidence confidence,
                                std::string summary,
                                std::string expected,
                                std::string observed,
                                bool gating,
                                std::string blockingReason = {})
        {
            Finding finding;
            finding.code = AssessmentCode(code);
            finding.subsystemCode = AssessmentCode(subsystem);
            finding.invariantCode = AssessmentCode(invariant);
            finding.checkpoint = checkpoint;
            finding.classification = classification;
            finding.severity = severity;
            finding.confidence = confidence;
            finding.summary = std::move(summary);
            finding.expected = std::move(expected);
            finding.observed = std::move(observed);
            finding.gating = gating;
            finding.blockingReason = std::move(blockingReason);
            return finding;
        }

        std::string GetAssessmentPlatformFingerprint();

        bool WriteEarlyFailureAssessment(
            const std::filesystem::path& reportPath,
            const ISample* sample,
            std::string_view sampleId,
            RHIBackendType requestedBackend,
            const char* findingCode,
            const char* subsystemCode,
            const AssessmentCheckpoint& checkpoint,
            std::string summary,
            std::string observed)
        {
            if (reportPath.empty())
            {
                return true;
            }

            SampleAssessmentContract contract =
                sample != nullptr ? sample->GetAssessmentContract()
                                  : MakeDefaultSampleAssessmentContract();
            AssessmentMetadata metadata;
            metadata.fingerprint.sampleId =
                sampleId.empty() ? "unavailable" : std::string(sampleId);
            metadata.fingerprint.sampleRevision =
                contract.revision.empty() ? "unavailable" : contract.revision;
            metadata.fingerprint.engineBuild =
                std::string(__DATE__) + 'T' + __TIME__;
            metadata.fingerprint.backend =
                GetSampleBackendName(requestedBackend);
            metadata.fingerprint.device = "unavailable";
            metadata.fingerprint.renderConfiguration =
                "startup-failure";
            metadata.fingerprint.assetSet = "unavailable";
            metadata.fingerprint.platform = GetAssessmentPlatformFingerprint();
            metadata.values.emplace("terminalState", "startup-failure");

            FrameworkAssessmentSession session(std::move(contract),
                                                std::move(metadata));
            static_cast<void>(session.RecordFinding(MakeHostFinding(
                findingCode,
                subsystemCode,
                "SAMPLE.HOST.INITIALIZED",
                checkpoint,
                FindingClass::ContractViolation,
                FindingSeverity::Fatal,
                FindingConfidence::Confirmed,
                std::move(summary),
                "The Sample host reaches the first assessment checkpoint.",
                std::move(observed),
                true,
                "The host could not establish a valid assessment runtime.")));
            const SampleAssessmentReport report = session.Finalize();
            std::string writeError;
            if (!FrameworkAssessmentJsonWriter::WriteFile(
                    reportPath, report, &writeError))
            {
                std::cerr << writeError << '\n';
                return false;
            }
            return true;
        }

        std::string GetAssessmentPlatformFingerprint()
        {
#if defined(_WIN32)
            constexpr const char* Platform = "windows";
#elif defined(__APPLE__)
            constexpr const char* Platform = "apple";
#elif defined(__linux__)
            constexpr const char* Platform = "linux";
#else
            constexpr const char* Platform = "unknown-os";
#endif
#if defined(_M_X64) || defined(__x86_64__)
            constexpr const char* Architecture = "x64";
#elif defined(_M_ARM64) || defined(__aarch64__)
            constexpr const char* Architecture = "arm64";
#else
            constexpr const char* Architecture = "unknown-arch";
#endif
            return std::string(Platform) + '-' + Architecture;
        }

        std::optional<AssessmentFingerprint> ReadAssessmentFingerprint(
            const std::filesystem::path& path,
            std::string& outError)
        {
            std::ifstream stream(path);
            if (!stream)
            {
                outError = "Failed to open assessment baseline: " +
                           path.string();
                return std::nullopt;
            }
            try
            {
                const nlohmann::json root = nlohmann::json::parse(stream);
                if (!root.is_object() ||
                    root.value("schema", std::string{}) !=
                        std::string(FrameworkAssessmentJsonWriter::SchemaName) ||
                    root.value("schemaVersion", 0u) !=
                        FrameworkAssessmentJsonWriter::SchemaVersion)
                {
                    outError =
                        "Assessment baseline must use RVX.FrameworkAssessmentReport schema v2";
                    return std::nullopt;
                }
                const nlohmann::json& fingerprint =
                    root.at("metadata").at("fingerprint");
                AssessmentFingerprint result;
                result.sampleId = fingerprint.at("sampleId").get<std::string>();
                result.sampleRevision =
                    fingerprint.at("sampleRevision").get<std::string>();
                result.engineBuild =
                    fingerprint.at("engineBuild").get<std::string>();
                result.backend = fingerprint.at("backend").get<std::string>();
                result.device = fingerprint.at("device").get<std::string>();
                result.renderConfiguration =
                    fingerprint.at("renderConfiguration").get<std::string>();
                result.assetSet = fingerprint.at("assetSet").get<std::string>();
                result.platform = fingerprint.at("platform").get<std::string>();
                if (!result.IsComplete())
                {
                    outError = "Assessment baseline fingerprint is incomplete";
                    return std::nullopt;
                }
                return result;
            }
            catch (const std::exception& exception)
            {
                outError = "Failed to parse assessment baseline: " +
                           std::string(exception.what());
                return std::nullopt;
            }
        }

        bool ParsePositiveRunnerUInt(std::string_view text, uint32& output)
        {
            if (text.empty())
            {
                return false;
            }
            uint32 value = 0;
            const std::from_chars_result result = std::from_chars(
                text.data(), text.data() + text.size(), value);
            if (result.ec != std::errc{} ||
                result.ptr != text.data() + text.size() || value == 0)
            {
                return false;
            }
            output = value;
            return true;
        }

        bool ParsePositiveRunnerUInt64(std::string_view text, uint64& output)
        {
            if (text.empty())
            {
                return false;
            }
            uint64 value = 0;
            const std::from_chars_result result = std::from_chars(
                text.data(), text.data() + text.size(), value);
            if (result.ec != std::errc{} ||
                result.ptr != text.data() + text.size() || value == 0)
            {
                return false;
            }
            output = value;
            return true;
        }

        bool ParsePositiveRunnerFloat64(std::string_view text,
                                        float64& output)
        {
            if (text.empty())
            {
                return false;
            }
            float64 value = 0.0;
            const std::from_chars_result result = std::from_chars(
                text.data(),
                text.data() + text.size(),
                value,
                std::chars_format::general);
            if (result.ec != std::errc{} ||
                result.ptr != text.data() + text.size() ||
                !std::isfinite(value) || value <= 0.0 || value > 1.0)
            {
                return false;
            }
            output = value;
            return true;
        }

        bool ParseRunnerRenderPath(std::string_view text,
                                   SampleRenderPath& output)
        {
            if (text == "auto")
            {
                output = SampleRenderPath::Auto;
                return true;
            }
            if (text == "direct")
            {
                output = SampleRenderPath::Direct;
                return true;
            }
            if (text == "gpu-driven")
            {
                output = SampleRenderPath::GPUDriven;
                return true;
            }
            return false;
        }

        bool ParseRunnerInstancingMode(std::string_view text,
                                       RenderInstancingMode& output)
        {
            if (text == "disabled")
            {
                output = RenderInstancingMode::Disabled;
                return true;
            }
            if (text == "auto")
            {
                output = RenderInstancingMode::Auto;
                return true;
            }
            return false;
        }

        bool ParseAssessmentProfile(std::string_view text,
                                    SampleAssessmentProfile& output)
        {
            if (text == "smoke")
            {
                output = SampleAssessmentProfile::Smoke;
                return true;
            }
            if (text == "qualification")
            {
                output = SampleAssessmentProfile::Qualification;
                return true;
            }
            if (text == "benchmark")
            {
                output = SampleAssessmentProfile::Benchmark;
                return true;
            }
            return false;
        }

        std::string DescribeFrameWait(
            const RuntimeFrameWaitResult& result,
            uint64 requestedTargetSequence)
        {
            std::ostringstream stream;
            stream << "waitCode=" << static_cast<uint32>(result.code)
                   << ", ticks=" << result.ticks
                   << ", requestedTarget=" << requestedTargetSequence
                   << ", published="
                   << result.diagnostics.lastPublishedFrameSequence
                   << ", acquired="
                   << result.diagnostics.lastAcquiredFrameSequence
                   << ", applied="
                   << result.diagnostics.lastAppliedFrameSequence
                   << ", submitted="
                   << result.diagnostics.lastSubmittedFrameSequence
                   << ", presented="
                   << result.diagnostics.lastPresentedFrameSequence
                   << ", lastUnpresented="
                   << result.diagnostics.lastUnpresentedFrameSequence
                   << ", frameTransportUsage="
                   << result.diagnostics.frameTransport.currentUsage
                   << ", frameTransportHighWater="
                   << result.diagnostics.frameTransport.highWaterMark
                   << ", frameTransportReplacements="
                   << result.diagnostics.frameTransport.replacements
                   << ", captureCode="
                   << static_cast<uint32>(
                          result.diagnostics.lastCapture.code)
                   << ", captureFrame="
                   << result.diagnostics.lastCapture.frameSequence
                   << ", captureBytes="
                   << result.diagnostics.lastCapture.bytes.size();
            if (result.code == RuntimeFrameWaitCode::TargetPresentationSkipped)
            {
                stream << ", reason=target frame did not reach swap-chain presentation";
            }
            else if (result.code == RuntimeFrameWaitCode::TargetPresentationSuperseded)
            {
                stream << ", reason=a newer frame was presented before the exact wait completed";
            }
            else if (result.code == RuntimeFrameWaitCode::SurfaceSuspended)
            {
                stream << ", reason=native window framebuffer has zero extent before target publication";
            }
            if (result.diagnostics.lastFailure.available)
            {
                stream << ", failureCode="
                       << static_cast<uint32>(
                              result.diagnostics.lastFailure.runtime.code)
                       << ", failureClass="
                       << static_cast<uint32>(
                              result.diagnostics.lastFailure.runtime.resultClass)
                       << ", failureMessage="
                       << result.diagnostics.lastFailure.runtime.message
                       << ", failureContext="
                       << result.diagnostics.lastFailure.context;
            }
            return stream.str();
        }

        bool RequiresRunnerValue(std::string_view argument)
        {
            return argument == "--sample" || argument == "--asset" ||
                   argument == "--model" || argument == "--catalog" ||
                   argument == "--asset-root" ||
                   argument == "--cooked-shader-root" ||
                   argument == "--environment" ||
                   argument == "--environment-file" ||
                   argument == "--pipeline" ||
                   argument == "--showcase-profile" ||
                   argument == "--room-exposure-ev100" ||
                   argument == "--room-gi-point" ||
                   argument == "--room-gi-lights" ||
                   argument == "--room-gi-samples" ||
                   argument == "--scene-gi" ||
                   argument == "--scene-gi-mask" ||
                   argument == "--scene-gi-screen" ||
                   argument == "--scene-gi-surface" ||
                   argument == "--scene-gi-radiance" ||
                   argument == "--scene-gi-adaptive" ||
                   argument == "--scene-gi-samples" ||
                   argument == "--room-gi-seed" ||
                   argument == "--room-gi-view" ||
                   argument == "--view" ||
                   argument == "--fixed-delta" ||
                   argument == "--capture-tick" ||
                   argument == "--capture-window" ||
                   argument == "--display-study" ||
                   argument == "--medium-study" ||
                   argument == "--local-shadow-study" ||
                   argument == "--virtual-geometry" ||
                   argument == "--render-budget-mib" ||
                   argument == "--render-path" ||
                   argument == "--workload-scale" ||
                   argument == "--instancing" ||
                   argument == "--ready-timeout-ms" ||
                   argument == "--ready-max-frames" ||
                   argument == "--startup-report" ||
                   argument == "--lifetime-report" ||
                   argument == "--assessment-report" ||
                   argument == "--assessment-profile" ||
                   argument == "--assessment-baseline" ||
                   argument == "--benchmark-frame-series" ||
                   argument == "--showcase-gpu-pass-report" ||
                   argument == "--qualification-bundle" ||
                   argument == "--qualification-series" ||
                   argument == "--qualification-performance" ||
                   argument == "--qualification-performance-baseline" ||
                   argument == "--lifetime-warmup-frames" ||
                   argument == "--lifetime-observation-frames" ||
                   argument == "--lifetime-min-duration-ms" ||
                   argument == "--lifetime-resize-interval" ||
                   argument == "--lifetime-resize-settle-frames";
        }

        struct ResolvedSampleAsset
        {
            SampleAssetEntry entry;
            std::filesystem::path catalogPath;
            std::filesystem::path assetRoot;
            std::optional<SampleCookedAssetAdmissionReceipt> cookAdmission;
            bool selected = false;
        };

        struct ResolvedSampleAssets
        {
            ResolvedSampleAsset model;
            std::vector<ResolvedSampleAsset> additionalModels;
            ResolvedSampleAsset environment;
            std::vector<ResolvedSampleAsset> animations;
            std::vector<ResolvedSampleAsset> effects;
        };

        struct AssetContentVerificationSummary
        {
            std::string assetSet;
            bool allSelectedAssetsVerified = false;
        };

        class StartupTimelineReporter final
        {
        public:
            explicit StartupTimelineReporter(std::filesystem::path path)
                : m_path(std::move(path))
            {
                if (m_path.empty())
                {
                    return;
                }

                Diagnostics::TraceSessionConfig config;
                config.enabled = true;
                config.name = "sample-startup";
                config.metadata.emplace("build", "RenderVerseX");
                m_session = Diagnostics::TraceSession::Create(std::move(config));
                m_rootContext = m_session->CreateRootContext();
                m_session->RecordInstant("ProcessStart", m_rootContext);
                m_rootSpan = m_session->BeginSpan("Sample.Startup",
                                                  m_rootContext);
            }

            ~StartupTimelineReporter()
            {
                static_cast<void>(Finalize());
            }

            StartupTimelineReporter(const StartupTimelineReporter&) = delete;
            StartupTimelineReporter& operator=(const StartupTimelineReporter&) = delete;

            [[nodiscard]] Diagnostics::TraceContext GetContext() const
            {
                return m_rootSpan.GetChildContext();
            }

            void SetMetadata(std::string name,
                             Diagnostics::TraceAttributeValue value)
            {
                if (m_session != nullptr)
                {
                    m_session->SetMetadata(std::move(name), std::move(value));
                }
            }

            [[nodiscard]] bool Finalize()
            {
                if (m_finalized)
                {
                    return m_written;
                }
                m_finalized = true;
                if (m_session == nullptr)
                {
                    m_written = true;
                    return true;
                }

                m_rootSpan.End();
                m_written = m_session->SaveJson(m_path);
                return m_written;
            }

        private:
            std::filesystem::path m_path;
            std::shared_ptr<Diagnostics::TraceSession> m_session;
            Diagnostics::TraceContext m_rootContext;
            Diagnostics::TraceSpan m_rootSpan;
            bool m_finalized = false;
            bool m_written = false;
        };

        std::filesystem::path GetExecutableDirectory(const char* argv0)
        {
#ifdef _WIN32
            char path[MAX_PATH] = {};
            const DWORD length = GetModuleFileNameA(nullptr, path, MAX_PATH);
            if (length > 0 && length < MAX_PATH)
            {
                return std::filesystem::path(path).parent_path();
            }
#endif
            if (argv0 && argv0[0] != '\0')
            {
                std::error_code error;
                const std::filesystem::path executable =
                    std::filesystem::absolute(argv0, error);
                if (!error)
                {
                    return executable.parent_path();
                }
            }
            return std::filesystem::current_path();
        }

        bool NormalizeExistingAssetPath(const std::filesystem::path& input,
                                        const char* label,
                                        std::filesystem::path& output,
                                        std::string& outError)
        {
            std::error_code error;
            const std::filesystem::path absolute = input.is_absolute()
                                                       ? input
                                                       : std::filesystem::absolute(input, error);
            if (error)
            {
                outError = std::string("Failed to resolve ") + label +
                           " path: " + error.message();
                return false;
            }
            output = std::filesystem::weakly_canonical(absolute, error);
            if (error || !std::filesystem::is_regular_file(output, error) || error)
            {
                outError = std::string(label) + " file does not exist: " +
                           input.string();
                return false;
            }
            return true;
        }

        void SetExplicitAsset(const std::filesystem::path& path,
                              SampleAssetKind kind,
                              const char* label,
                              ResolvedSampleAsset& output)
        {
            output.selected = true;
            output.entry.kind = kind;
            output.entry.resolvedPath = path;
            output.entry.source.name =
                std::string("Explicit command-line ") + label;
            output.entry.source.uri = path.string();
            output.entry.source.author = "Unknown";
            output.entry.attribution =
                "License and redistribution status are supplied by the user.";
            output.entry.redistributable = false;
        }

        bool ResolveCatalogAsset(const SampleAssetCatalog& catalog,
                                 std::string_view id,
                                 SampleAssetKind expectedKind,
                                 const char* role,
                                 bool smoke,
                                 ResolvedSampleAsset& output,
                                 std::string& outError)
        {
            const SampleAssetEntry* entry = catalog.Find(id);
            if (!entry)
            {
                outError = std::string("Unknown ") + role +
                           " asset id: " + std::string(id);
                return false;
            }
            if (entry->kind != expectedKind)
            {
                outError = std::string("Sample requires a ") + role +
                           " asset, but catalog entry '" + std::string(id) +
                           "' is " + GetSampleAssetKindName(entry->kind);
                return false;
            }
            if (smoke && !entry->redistributable)
            {
                outError = std::string("Smoke validation requires a redistributable ") +
                           role + " asset: " + std::string(id);
                return false;
            }

            output.entry = *entry;
            output.catalogPath = catalog.GetCatalogPath();
            output.assetRoot = catalog.GetAssetRoot();
            output.selected = true;
            return true;
        }

        std::vector<SampleModelExpectedContentIdentity>
        MakeModelContentIdentityRegistry(const ResolvedSampleAssets& assets)
        {
            std::vector<SampleModelExpectedContentIdentity> result;
            const auto append = [&result](const ResolvedSampleAsset& asset)
            {
                if (asset.selected &&
                    asset.entry.kind == SampleAssetKind::Model &&
                    asset.entry.contentIdentity.IsValid())
                {
                    result.push_back({asset.entry.resolvedPath,
                                      asset.entry.contentIdentity});
                }
            };
            append(assets.model);
            for (const ResolvedSampleAsset& additional : assets.additionalModels)
            {
                append(additional);
            }
            return result;
        }

        SampleAssetRegistry MakeSampleAssetRegistry(
            const ResolvedSampleAssets& assets,
            const bool runtimeOnlyComposition)
        {
            std::vector<SampleAssetRegistryEntry> entries;
            const auto append = [&entries, runtimeOnlyComposition](
                                    const ResolvedSampleAsset& asset)
            {
                // Explicit paths intentionally have no catalog id and are not
                // visible to catalog-id loader requests.
                if (!asset.selected || asset.entry.id.empty() ||
                    asset.entry.resolvedPath.empty())
                {
                    return;
                }

                SampleAssetRegistryEntry entry;
                entry.id = asset.entry.id;
                entry.kind = asset.entry.kind;
                entry.resolvedPath = asset.entry.resolvedPath;
                entry.contentIdentity = asset.entry.contentIdentity;
                entry.assetContentId = asset.entry.assetContentId;
                entry.packageOnly = asset.entry.cook.packageOnly;
                entry.requiresCookedResourcePath = runtimeOnlyComposition;
                if (runtimeOnlyComposition && entry.packageOnly)
                {
                    const std::string logicalPath =
                        asset.entry.path.lexically_normal().generic_string();
                    const std::string cookedPath = "cooked://" + logicalPath;
                    if (IsStrictSampleCookedResourcePath(cookedPath))
                    {
                        entry.resourcePath = cookedPath;
                    }
                }
                entries.push_back(std::move(entry));
            };
            append(assets.model);
            for (const ResolvedSampleAsset& additional : assets.additionalModels)
            {
                append(additional);
            }
            append(assets.environment);
            for (const ResolvedSampleAsset& animation : assets.animations)
            {
                append(animation);
            }
            for (const ResolvedSampleAsset& effect : assets.effects)
            {
                append(effect);
            }
            return SampleAssetRegistry(std::move(entries));
        }

        std::string FormatContentIdentity(
            const Resource::ResourceContentIdentity& identity)
        {
            if (!identity.IsValid())
            {
                return "unavailable";
            }
            return std::string(Resource::GetResourceContentIdentityDomainName(
                                   identity.domain)) +
                   ':' +
                   Resource::GetResourceContentIdentityScopeName(identity.scope) +
                   ':' +
                   Resource::GetResourceContentHashAlgorithmName(identity.algorithm) +
                   ':' + identity.digest + ":bytes=" +
                   std::to_string(identity.byteCount) + ":files=" +
                   std::to_string(identity.fileCount);
        }

        std::optional<Resource::ResourceContentVerificationReceipt>
        GetModelContentVerificationReceipt(
            const SampleModelLoader& models,
            const ResolvedSampleAsset& asset)
        {
            return asset.selected && asset.entry.kind == SampleAssetKind::Model
                       ? models.GetContentVerificationReceipt(
                             asset.entry.resolvedPath)
                       : std::nullopt;
        }

        std::optional<Resource::ResourceContentVerificationReceipt>
        GetEnvironmentContentVerificationReceipt(
            const SampleEnvironmentLoader& environments,
            const ResolvedSampleAsset& asset)
        {
            return asset.selected && asset.entry.kind == SampleAssetKind::Environment
                       ? environments.GetContentVerificationReceipt(
                             asset.entry.resolvedPath)
                       : std::nullopt;
        }

        std::optional<Resource::ResourceContentVerificationReceipt>
        GetAnimationContentVerificationReceipt(
            const SampleAnimationLoader& animations,
            const ResolvedSampleAsset& asset)
        {
            return asset.selected && asset.entry.kind == SampleAssetKind::Animation
                       ? animations.GetContentVerificationReceipt(
                             asset.entry.resolvedPath)
                       : std::nullopt;
        }

        std::optional<Resource::ResourceContentVerificationReceipt>
        GetEffectContentVerificationReceipt(
            const SampleParticleEffectLoader& effects,
            const ResolvedSampleAsset& asset)
        {
            return asset.selected && asset.entry.kind == SampleAssetKind::Effect
                ? effects.GetContentVerificationReceipt(asset.entry.resolvedPath)
                : std::nullopt;
        }

        AssetContentVerificationSummary BuildAssetContentVerificationSummary(
            const ResolvedSampleAssets& assets,
            const SampleModelLoader& models,
            const SampleEnvironmentLoader& environments,
            const SampleAnimationLoader& animations,
            const SampleParticleEffectLoader& effects,
            FrameworkAssessmentSession& assessmentSession)
        {
            struct AssetEvidence
            {
                std::string kind;
                std::string id;
                Resource::ResourceContentIdentity expected;
                Resource::ResourceContentVerificationReceipt receipt;
                bool hasReceipt = false;
            };

            std::map<std::pair<std::string, std::string>, AssetEvidence> evidence;
            const auto append = [&evidence, &models, &environments, &animations,
                                 &effects](
                                    const ResolvedSampleAsset& asset)
            {
                if (!asset.selected)
                {
                    return;
                }

                AssetEvidence value;
                value.kind = GetSampleAssetKindName(asset.entry.kind);
                value.id = asset.entry.id;
                value.expected = asset.entry.contentIdentity;
                if (asset.entry.kind == SampleAssetKind::Model)
                {
                    const std::optional<Resource::ResourceContentVerificationReceipt>
                        receipt = GetModelContentVerificationReceipt(models, asset);
                    if (receipt.has_value())
                    {
                        value.receipt = *receipt;
                        value.hasReceipt = true;
                    }
                }
                else if (asset.entry.kind == SampleAssetKind::Environment)
                {
                    const std::optional<Resource::ResourceContentVerificationReceipt>
                        receipt = GetEnvironmentContentVerificationReceipt(
                            environments, asset);
                    if (receipt.has_value())
                    {
                        value.receipt = *receipt;
                        value.hasReceipt = true;
                    }
                }
                else if (asset.entry.kind == SampleAssetKind::Animation)
                {
                    const std::optional<Resource::ResourceContentVerificationReceipt>
                        receipt = GetAnimationContentVerificationReceipt(
                            animations, asset);
                    if (receipt.has_value())
                    {
                        value.receipt = *receipt;
                        value.hasReceipt = true;
                    }
                }
                else if (asset.entry.kind == SampleAssetKind::Effect)
                {
                    const std::optional<Resource::ResourceContentVerificationReceipt>
                        receipt = GetEffectContentVerificationReceipt(
                            effects, asset);
                    if (receipt.has_value())
                    {
                        value.receipt = *receipt;
                        value.hasReceipt = true;
                    }
                }

                // Catalog ids are the portable logical identity. An explicit
                // path intentionally has no id and cannot enter assetSet.
                evidence.try_emplace(
                    std::make_pair(value.kind, value.id), std::move(value));
            };
            append(assets.model);
            for (const ResolvedSampleAsset& additional : assets.additionalModels)
            {
                append(additional);
            }
            append(assets.environment);
            for (const ResolvedSampleAsset& animation : assets.animations)
            {
                append(animation);
            }
            for (const ResolvedSampleAsset& effect : assets.effects)
            {
                append(effect);
            }

            AssetContentVerificationSummary result;
            bool allVerified = !evidence.empty();
            std::ostringstream assetSet;
            assetSet << "rvx-asset-set-v1";
            for (const auto& [key, value] : evidence)
            {
                const bool verified = value.hasReceipt &&
                                      value.receipt.IsVerified() &&
                                      value.receipt.observed.IsValid() &&
                                      value.expected.IsValid() &&
                                      value.receipt.expected == value.expected;
                const std::string keyPrefix =
                    "assetContent." + value.kind + "." +
                    (value.id.empty() ? "explicit" : value.id);
                static_cast<void>(assessmentSession.RecordMetadata(
                    keyPrefix + ".expected",
                    FormatContentIdentity(value.expected)));
                static_cast<void>(assessmentSession.RecordMetadata(
                    keyPrefix + ".observed",
                    value.hasReceipt
                        ? FormatContentIdentity(value.receipt.observed)
                        : std::string("unavailable")));
                static_cast<void>(assessmentSession.RecordMetadata(
                    keyPrefix + ".status",
                    value.hasReceipt
                        ? Resource::GetResourceContentVerificationStatusName(
                              value.receipt.status)
                        : "not-requested"));

                if (!verified || value.id.empty())
                {
                    allVerified = false;
                    continue;
                }
                assetSet << '|' << value.kind << ':' << value.id << '@'
                         << FormatContentIdentity(value.receipt.observed);
            }

            result.allSelectedAssetsVerified = allVerified;
            if (allVerified)
            {
                result.assetSet = assetSet.str();
                static_cast<void>(assessmentSession.RecordMetadata(
                    "assetContent.assetSetStatus", "verified"));
            }
            else
            {
                static_cast<void>(assessmentSession.RecordMetadata(
                    "assetContent.assetSetStatus", "unavailable"));
            }
            return result;
        }

        bool ResolveSceneOptions(const SampleInfo& info,
                                 const SampleRunnerCLIOptions& options,
                                 const std::filesystem::path& executableDirectory,
                                 SampleSceneOptions& sceneOptions,
                                 ResolvedSampleAssets& resolvedAssets,
                                 std::string& outError)
        {
            const std::string selectedModelId = options.assetId.empty()
                                                    ? info.defaultAssetId
                                                    : options.assetId;
            const std::string selectedEnvironmentId =
                options.environmentId.empty() ? info.defaultEnvironmentId
                                              : options.environmentId;
            const std::vector<std::string>& declaredEffectIds =
                info.requiredEffectAssetIds;
            std::vector<std::string> selectedEffectIds = declaredEffectIds;
            if (selectedEffectIds.empty() && !info.defaultEffectAssetId.empty())
            {
                selectedEffectIds.push_back(info.defaultEffectAssetId);
            }
            if (!declaredEffectIds.empty() &&
                (info.defaultEffectAssetId.empty() ||
                 selectedEffectIds.front() != info.defaultEffectAssetId))
            {
                outError = "Sample multi-effect declaration must retain its first effect as defaultEffectAssetId: " +
                    info.id;
                return false;
            }
            sceneOptions.assetId = selectedModelId;
            sceneOptions.environmentAssetId = selectedEnvironmentId;
            sceneOptions.effectAssetId = selectedEffectIds.empty()
                ? std::string{}
                : selectedEffectIds.front();
            sceneOptions.width = options.common.width;
            sceneOptions.height = options.common.height;
            sceneOptions.quality = options.common.quality;
            sceneOptions.qualityTier = options.qualityTier;
            sceneOptions.pipelineRecipe = options.pipelineRecipe;
            sceneOptions.viewBookmarkId = options.viewBookmarkId;
            sceneOptions.showcaseProfile = options.showcaseProfile;
            sceneOptions.showcaseTour = options.showcaseTour;
            sceneOptions.internalMixedWorld = options.internalMixedWorld;
            sceneOptions.fixedTimeNumerator = options.fixedTimeNumerator;
            sceneOptions.fixedTimeDenominator = options.fixedTimeDenominator;
            sceneOptions.deterministicSeed = options.deterministicSeed;
            sceneOptions.roomGlobalIBL = options.roomGlobalIBL;
            sceneOptions.roomPointBounce = options.roomPointBounce;
            sceneOptions.roomGILights = options.roomGILights;
            sceneOptions.roomGILayers = options.roomGILayers;
            sceneOptions.roomGISamples = options.roomGISamples.value_or(4u);
            sceneOptions.roomGI = options.roomGI;
            sceneOptions.sceneGI = options.sceneGI;
            sceneOptions.sceneGISamples = options.sceneGISamples;
            sceneOptions.sceneGISampling = options.sceneGISampling;
            sceneOptions.roomGISsr = options.roomGISsr;
            sceneOptions.roomGIView = options.roomGIView;
            sceneOptions.roomExposureEV100 = options.roomExposureEV100;
            RenderPipelineRecipe validatedRecipe{};
            RenderQualityTier validatedQuality{};
            if (!TryMapSamplePipelineRecipe(
                    sceneOptions.pipelineRecipe, validatedRecipe) ||
                !TryMapSampleQualityTier(
                    sceneOptions.qualityTier, validatedQuality))
            {
                outError =
                    "Selected Sample pipeline recipe or quality profile is invalid";
                return false;
            }
            sceneOptions.renderPath = options.renderPathExplicit
                                          ? options.renderPath
                                          : info.defaultRenderPath;
            if (options.workloadScaleExplicit &&
                !info.supportsWorkloadScaleSelection)
            {
                outError = "Sample does not accept workload-scale selection: " +
                           info.id;
                return false;
            }
            if (info.supportsWorkloadScaleSelection)
            {
                const SampleWorkloadScale workloadScale =
                    options.workloadScaleExplicit
                        ? options.workloadScale
                        : info.defaultWorkloadScale;
                sceneOptions.workloadProfile =
                    BuildSampleWorkloadProfile(workloadScale);
            }
            else
            {
                sceneOptions.workloadProfile.reset();
            }
            sceneOptions.smoke = options.common.smoke;
            sceneOptions.diagnostics = options.common.diagnostics;
            sceneOptions.deterministicCameraOrbit =
                options.deterministicCameraOrbit;

            // This is a deliberately narrow qualification intent, not a
            // renderer control surface. The cooked GFX15 scenario consumes
            // its normal readiness receipt; unrelated Samples must not accept
            // the flag and accidentally advertise transparency evidence.
            if (options.common.translucencyQualificationProbeEnabled &&
                info.id != "transparent-materials")
            {
                outError =
                    "--translucency-qualification-probe requires the transparent-materials sample";
                return false;
            }
            if (options.common.hiZReflectionQualificationProbeEnabled &&
                info.id != "post-processing")
            {
                outError =
                    "--hiz-reflection-qualification-probe requires the post-processing sample";
                return false;
            }

            if (options.renderPathExplicit &&
                !info.supportsRenderPathSelection)
            {
                outError = "Sample does not accept render-path selection: " +
                           info.id;
                return false;
            }

            const bool environmentOverride = !options.environmentId.empty() ||
                                             !options.environmentPath.empty();
            if (info.environmentPolicy == SampleEnvironmentPolicy::None &&
                environmentOverride)
            {
                outError = "Sample does not accept environment overrides: " +
                           info.id;
                return false;
            }
            if (info.environmentPolicy == SampleEnvironmentPolicy::Required &&
                selectedEnvironmentId.empty() && options.environmentPath.empty())
            {
                outError = "Sample requires an environment asset: " + info.id;
                return false;
            }
            if (selectedModelId.empty() && options.modelPath.empty() &&
                selectedEffectIds.empty())
            {
                outError = "Sample has no default model or effect asset and --asset was not provided: " +
                           info.id;
                return false;
            }
            if (info.assetPolicy == SampleAssetPolicy::Fixed &&
                ((!options.modelPath.empty()) ||
                 selectedModelId != info.defaultAssetId))
            {
                outError = "Sample does not accept model asset overrides: " +
                           info.id;
                return false;
            }

            if (options.common.smoke &&
                (!options.modelPath.empty() || !options.environmentPath.empty()))
            {
                outError =
                    "Smoke validation requires catalog-backed redistributable assets";
                return false;
            }

            const bool modelUsesCatalog = options.modelPath.empty() &&
                                          !selectedModelId.empty();
            const bool environmentUsesCatalog = options.environmentPath.empty() &&
                                                !selectedEnvironmentId.empty();
            const bool animationsUseCatalog =
                !info.requiredAnimationAssetIds.empty();
            const bool effectsUseCatalog = !selectedEffectIds.empty();
            const bool cookedAdmissionUsesCatalog =
                !info.requiredCookedAssetIds.empty();

            std::filesystem::path catalogPath = options.catalogPath;
            std::filesystem::path assetRoot = options.assetRoot;
            SampleAssetCatalog catalog;
            if (modelUsesCatalog || environmentUsesCatalog ||
                animationsUseCatalog || effectsUseCatalog ||
                cookedAdmissionUsesCatalog)
            {
                if (catalogPath.empty() && assetRoot.empty())
                {
                    assetRoot = executableDirectory / "Assets/Samples";
                    catalogPath = assetRoot / "catalog.json";
                }
                else if (catalogPath.empty())
                {
                    catalogPath = assetRoot / "catalog.json";
                }
                else if (assetRoot.empty())
                {
                    assetRoot = catalogPath.parent_path();
                    if (assetRoot.empty())
                    {
                        assetRoot = std::filesystem::current_path();
                    }
                }

                if (!catalog.Load(catalogPath, assetRoot, &outError))
                {
                    return false;
                }
            }

            if (!options.modelPath.empty())
            {
                sceneOptions.assetId.clear();
                if (!NormalizeExistingAssetPath(options.modelPath,
                                                "Model",
                                                sceneOptions.modelPath,
                                                outError))
                {
                    return false;
                }
                SetExplicitAsset(sceneOptions.modelPath,
                                 SampleAssetKind::Model,
                                 "model",
                                 resolvedAssets.model);
            }
            else if (modelUsesCatalog)
            {
                if (!ResolveCatalogAsset(catalog,
                                         selectedModelId,
                                         SampleAssetKind::Model,
                                         "model",
                                         options.common.smoke,
                                         resolvedAssets.model,
                                         outError))
                {
                    return false;
                }
                sceneOptions.modelPath =
                    resolvedAssets.model.entry.resolvedPath;
            }
            if (!sceneOptions.assetId.empty())
            {
                sceneOptions.modelAssets.push_back({
                    sceneOptions.assetId,
                    sceneOptions.modelPath,
                });
                sceneOptions.modelAssetIds.push_back(sceneOptions.assetId);
            }

            const bool useDefaultAssetSet = options.assetId.empty() &&
                                            options.modelPath.empty();
            if (useDefaultAssetSet)
            {
                for (const std::string& additionalId :
                     info.additionalDefaultAssetIds)
                {
                    if (additionalId.empty() ||
                        additionalId == selectedModelId ||
                        std::any_of(
                            sceneOptions.modelAssets.begin(),
                            sceneOptions.modelAssets.end(),
                            [&additionalId](const SampleSceneModelAsset& asset)
                            {
                                return asset.id == additionalId;
                            }))
                    {
                        outError =
                            "Sample declares an invalid or duplicate additional asset id: " +
                            additionalId;
                        return false;
                    }

                    ResolvedSampleAsset additional;
                    if (!ResolveCatalogAsset(catalog,
                                             additionalId,
                                             SampleAssetKind::Model,
                                             "model",
                                             options.common.smoke,
                                             additional,
                                             outError))
                    {
                        return false;
                    }
                    sceneOptions.modelAssets.push_back({
                        additional.entry.id,
                        additional.entry.resolvedPath,
                    });
                    sceneOptions.modelAssetIds.push_back(additional.entry.id);
                    resolvedAssets.additionalModels.push_back(
                        std::move(additional));
                }
            }

            if (!options.environmentPath.empty())
            {
                sceneOptions.environmentAssetId.clear();
                if (!NormalizeExistingAssetPath(options.environmentPath,
                                                "Environment",
                                                sceneOptions.environmentPath,
                                                outError))
                {
                    return false;
                }
                SetExplicitAsset(sceneOptions.environmentPath,
                                 SampleAssetKind::Environment,
                                 "environment",
                                 resolvedAssets.environment);
            }
            else if (environmentUsesCatalog)
            {
                if (!ResolveCatalogAsset(catalog,
                                         selectedEnvironmentId,
                                         SampleAssetKind::Environment,
                                         "environment",
                                         options.common.smoke,
                                         resolvedAssets.environment,
                                         outError))
                {
                    return false;
                }
                sceneOptions.environmentPath =
                    resolvedAssets.environment.entry.resolvedPath;
            }
            if (resolvedAssets.environment.selected)
            {
                sceneOptions.environmentContentIdentity =
                    resolvedAssets.environment.entry.contentIdentity;
            }

            for (const std::string& animationId :
                 info.requiredAnimationAssetIds)
            {
                if (animationId.empty() ||
                    std::find(sceneOptions.animationAssetIds.begin(),
                              sceneOptions.animationAssetIds.end(),
                              animationId) !=
                        sceneOptions.animationAssetIds.end())
                {
                    outError =
                        "Sample declares an invalid or duplicate animation asset id: " +
                        animationId;
                    return false;
                }

                ResolvedSampleAsset animation;
                if (!ResolveCatalogAsset(catalog,
                                         animationId,
                                         SampleAssetKind::Animation,
                                         "animation",
                                         options.common.smoke,
                                         animation,
                                         outError))
                {
                    return false;
                }
                sceneOptions.animationAssetIds.push_back(animation.entry.id);
                resolvedAssets.animations.push_back(std::move(animation));
            }

            for (const std::string& selectedEffectId : selectedEffectIds)
            {
                if (selectedEffectId.empty() ||
                    std::find(sceneOptions.effectAssetIds.begin(),
                              sceneOptions.effectAssetIds.end(),
                              selectedEffectId) !=
                        sceneOptions.effectAssetIds.end())
                {
                    outError = "Sample declares an invalid or duplicate effect asset id: " +
                        selectedEffectId;
                    return false;
                }
                ResolvedSampleAsset effect;
                if (!ResolveCatalogAsset(catalog,
                                         selectedEffectId,
                                         SampleAssetKind::Effect,
                                         "effect",
                                         options.common.smoke,
                                         effect,
                                         outError))
                {
                    return false;
                }
                sceneOptions.effectAssetIds.push_back(effect.entry.id);
                resolvedAssets.effects.push_back(std::move(effect));
            }

            std::vector<std::string> admittedCookedIds;
            admittedCookedIds.reserve(info.requiredCookedAssetIds.size());
            for (const std::string& cookedId : info.requiredCookedAssetIds)
            {
                if (cookedId.empty() ||
                    std::find(admittedCookedIds.begin(),
                              admittedCookedIds.end(),
                              cookedId) != admittedCookedIds.end())
                {
                    outError =
                        "Sample declares an invalid or duplicate cooked asset id: " +
                        cookedId;
                    return false;
                }

                ResolvedSampleAsset* selectedAsset = nullptr;
                if (resolvedAssets.model.selected &&
                    resolvedAssets.model.entry.id == cookedId)
                {
                    selectedAsset = &resolvedAssets.model;
                }
                if (!selectedAsset)
                {
                    const auto additionalIt = std::find_if(
                        resolvedAssets.additionalModels.begin(),
                        resolvedAssets.additionalModels.end(),
                        [&cookedId](const ResolvedSampleAsset& asset)
                        {
                            return asset.entry.id == cookedId;
                        });
                    if (additionalIt != resolvedAssets.additionalModels.end())
                    {
                        selectedAsset = &*additionalIt;
                    }
                }
                if (!selectedAsset && resolvedAssets.environment.selected &&
                    resolvedAssets.environment.entry.id == cookedId)
                {
                    selectedAsset = &resolvedAssets.environment;
                }
                if (!selectedAsset)
                {
                    const auto animationIt = std::find_if(
                        resolvedAssets.animations.begin(),
                        resolvedAssets.animations.end(),
                        [&cookedId](const ResolvedSampleAsset& asset)
                        {
                            return asset.entry.id == cookedId;
                        });
                    if (animationIt != resolvedAssets.animations.end())
                    {
                        selectedAsset = &*animationIt;
                    }
                }
                if (!selectedAsset)
                {
                    const auto effectIt = std::find_if(
                        resolvedAssets.effects.begin(),
                        resolvedAssets.effects.end(),
                        [&cookedId](const ResolvedSampleAsset& asset)
                        {
                            return asset.entry.id == cookedId;
                        });
                    if (effectIt != resolvedAssets.effects.end())
                    {
                        selectedAsset = &*effectIt;
                    }
                }
                if (!selectedAsset)
                {
                    outError =
                        "Sample requires cooked admission for an asset that is not selected: " +
                        cookedId;
                    return false;
                }

                SampleCookedAssetAdmissionReceipt admission =
                    catalog.RequireCookedAdmission(cookedId);
                if (!admission.IsAccepted())
                {
                    outError =
                        "Cooked asset admission failed for '" + cookedId +
                        "' (" +
                        GetSampleCookedAssetAdmissionCodeName(admission.code) +
                        "): " + admission.detail;
                    return false;
                }
                selectedAsset->cookAdmission = std::move(admission);
                admittedCookedIds.push_back(cookedId);
            }
            return true;
        }

        SampleReportAsset MakeReportAsset(
            const char* role,
            const ResolvedSampleAsset& resolved,
            const std::optional<Resource::ResourceContentVerificationReceipt>&
                receipt = std::nullopt)
        {
            SampleReportAsset result;
            result.role = role;
            result.id = resolved.entry.id;
            result.path = resolved.entry.resolvedPath;
            result.kind = GetSampleAssetKindName(resolved.entry.kind);
            result.catalogPath = resolved.catalogPath;
            result.assetRoot = resolved.assetRoot;
            result.licenseSpdx = resolved.entry.license.spdxId;
            result.licenseFile = resolved.entry.license.resolvedFile;
            result.sourceName = resolved.entry.source.name;
            result.sourceUri = resolved.entry.source.uri;
            result.author = resolved.entry.source.author;
            result.attribution = resolved.entry.attribution;
            result.redistributable = resolved.entry.redistributable;
            // A scenario can still be pending after the concrete asset is
            // fully resident (for example while Render retires its final
            // submission). Asset residency must therefore not be inferred
            // from the aggregate scenario-ready bit. The owner-thread receipt
            // is populated only from the exact Model/Environment resource and
            // carries the verified immutable content identity.
            result.loaded = receipt.has_value() && receipt->IsVerified();
            result.sourceContentId = resolved.entry.assetContentId;
            result.packageContentId = resolved.entry.assetContentId;
            result.expectedContentIdentity = resolved.entry.contentIdentity;
            if (receipt.has_value())
            {
                result.observedContentIdentity = receipt->observed;
                result.verificationStatus = receipt->status;
                result.verified = receipt->IsVerified();
                switch (receipt->observed.domain)
                {
                    case Resource::ResourceContentIdentityDomain::Source:
                        result.actualLoadDomain = "SourceAsset";
                        break;
                    case Resource::ResourceContentIdentityDomain::CookedArtifact:
                        result.actualLoadDomain = "CookedArtifact";
                        break;
                    case Resource::ResourceContentIdentityDomain::CookManifest:
                        result.actualLoadDomain = "CookManifest";
                        break;
                    default:
                        result.actualLoadDomain = "Unknown";
                        break;
                }
            }
            result.cookedAdmissionRequired =
                resolved.cookAdmission.has_value();
            result.cookedAdmissionAccepted =
                resolved.cookAdmission.has_value() &&
                resolved.cookAdmission->IsAccepted();
            result.cookPackageOnly = resolved.entry.cook.declared &&
                resolved.entry.cook.packageOnly;
            if (resolved.entry.cook.declared)
            {
                result.cookManifestPath =
                    (resolved.assetRoot /
                     resolved.entry.cook.manifestPath).lexically_normal();
                result.cookedRoot =
                    (resolved.assetRoot /
                     resolved.entry.cook.cookedRoot).lexically_normal();
                result.declaredCookSourceContentIdentity =
                    resolved.entry.cook.sourceContentIdentity;
                result.declaredCookedContentIdentity =
                    resolved.entry.cook.cookedContentIdentity;
                result.declaredCookManifestContentIdentity =
                    resolved.entry.cook.manifestContentIdentity;
                result.cookSettingsHash =
                    resolved.entry.cook.cookSettingsHash;
                result.cookRecipeHash = resolved.entry.cook.recipeHash;
                result.cookToolName = resolved.entry.cook.toolName;
                result.cookToolVersion = resolved.entry.cook.toolVersion;
            }
            if (resolved.cookAdmission.has_value())
            {
                result.cookedAdmissionCode =
                    GetSampleCookedAssetAdmissionCodeName(
                        resolved.cookAdmission->code);
                result.cookedAdmissionDetail =
                    resolved.cookAdmission->detail;
                result.observedCookSourceContentIdentity =
                    resolved.cookAdmission->resourceReceipt
                        .observedSourceContentIdentity;
                result.observedCookedContentIdentity =
                    resolved.cookAdmission->resourceReceipt
                        .observedCookedContentIdentity;
                result.observedCookManifestContentIdentity =
                    resolved.cookAdmission->resourceReceipt
                        .observedManifestContentIdentity;
            }
            return result;
        }

        [[nodiscard]] SamplePostProcessExecutionDiagnostics
            MakeSamplePostProcessExecutionDiagnostics(
                const RenderDiagnosticsSnapshot& renderDiagnostics)
        {
            SamplePostProcessExecutionDiagnostics result;
            const RenderFrameFeatureDiagnostics& frameFeatures =
                renderDiagnostics.frameFeatures;
            const RenderExecutionReceipt& receipt =
                frameFeatures.executionReceipt;

            result.available = frameFeatures.available && receipt.available;
            result.executionReceiptSchemaVersion = receipt.schemaVersion;
            result.executionReceiptStructurallyValid =
                receipt.IsStructurallyValid();
            result.executionReceiptAvailable = receipt.available;
            result.executionReceiptGraphComposed = receipt.graphComposed;
            result.executionReceiptExecutionSucceeded =
                receipt.executionSucceeded;
            result.executionReceiptPresented = receipt.presented;
            result.executionReceiptSucceeded = receipt.succeeded;
            result.frameFeatureSequence = frameFeatures.frameSequence;
            result.receiptFrameSequence = receipt.frameIdentity.frameSequence;
            result.lastPresentedFrameSequence =
                renderDiagnostics.lastPresentedFrameSequence;
            result.presentedFrameAligned =
                result.frameFeatureSequence != 0 &&
                result.frameFeatureSequence == result.receiptFrameSequence &&
                result.receiptFrameSequence ==
                    result.lastPresentedFrameSequence;
            result.mainView = receipt.viewIdentity.role == ViewRole::Main &&
                receipt.viewIdentity.subViewIndex == 0;
            result.sceneRuntimeId = receipt.viewIdentity.sceneRuntimeId;
            result.cameraEntityPacked = receipt.viewIdentity.cameraEntityPacked;
            result.subViewIndex = receipt.viewIdentity.subViewIndex;

            const auto postProcessFeature = std::find_if(
                receipt.features.begin(), receipt.features.end(),
                [](const RenderFeatureExecutionReceipt& feature)
                {
                    return feature.featureId ==
                        BuiltinRenderFeatureIds::PostProcessPipeline;
                });
            if (postProcessFeature != receipt.features.end())
            {
                result.postProcessFeatureFound = true;
                result.postProcessFeatureSelected = postProcessFeature->selected;
                result.postProcessFeatureExecuted =
                    postProcessFeature->readiness.executed;
                result.postProcessFeatureFallbackUsed =
                    postProcessFeature->fallbackUsed;
                result.postProcessFeatureGraphPassCount =
                    postProcessFeature->graphPassCount;
                result.postProcessFeatureExecutedGraphPassCount =
                    postProcessFeature->executedGraphPassCount;
                result.diagnostic = postProcessFeature->diagnostic;
            }

            const RenderPostProcessExecutionReceipt& postProcess =
                receipt.postProcess;
            result.postProcessReceiptStructurallyValid =
                postProcess.IsStructurallyValid();
            result.planContentHash = postProcess.postProcessContentHash;
            // GFX12 integration point: this is a direct value projection of
            // renderer-owned receipt fields. Samples never derive exposure
            // execution from their requested lighting or post-process policy.
            result.exposureStateContentHash =
                postProcess.exposureStateContentHash;
            result.toneMapExposureStateHash =
                postProcess.toneMapExposureStateHash;
            result.bloomExposureStateHash =
                postProcess.bloomExposureStateHash;
            result.taaExposureStateHash = postProcess.taaExposureStateHash;
            result.exposureMode = postProcess.exposureMode;
            result.exposureRequested = postProcess.exposureRequested;
            result.exposurePipelineReady = postProcess.exposurePipelineReady;
            result.exposureInputsReady = postProcess.exposureInputsReady;
            result.exposureExecuted = postProcess.exposureExecuted;
            result.exposureHistogramPassCount =
                postProcess.exposureHistogramPassCount;
            result.exposureAdaptationPassCount =
                postProcess.exposureAdaptationPassCount;
            result.exposureHistoryAvailableBefore =
                postProcess.exposureHistoryAvailableBefore;
            result.exposureHistorySampled =
                postProcess.exposureHistorySampled;
            result.exposureHistoryCandidateProduced =
                postProcess.exposureHistoryCandidateProduced;
            result.exposureHistoryCommitted =
                postProcess.exposureHistoryCommitted;
            result.exposureHistoryAbandoned =
                postProcess.exposureHistoryAbandoned;
            result.exposureHistoryResetReasons =
                postProcess.exposureHistoryResetReasons;
            result.exposureProbeRequested = postProcess.exposureProbeRequested;
            result.exposureProbeReady = postProcess.exposureProbeReady;
            result.targetEV100 = postProcess.targetEV100;
            result.adaptedEV100 = postProcess.adaptedEV100;
            result.exposureScale = postProcess.exposureScale;
            result.preExposure = postProcess.preExposure;
            result.previousPreExposure = postProcess.previousPreExposure;
            result.toneMappingPassCount = postProcess.toneMapPassCount;
            result.bloomPassCount = postProcess.bloomPassCount;
            result.colorGradingPassCount =
                postProcess.colorGradingPassCount;
            result.fxaaPassCount = postProcess.fxaaPassCount;
            result.taaPassCount = postProcess.taaPassCount;
            result.antiAliasingMode = postProcess.antiAliasingMode;
            result.taaRequested = postProcess.taaRequested;
            result.taaPipelineReady = postProcess.taaPipelineReady;
            result.taaInputsReady = postProcess.taaInputsReady;
            result.taaExecuted = postProcess.taaExecuted;
            result.historyAvailableBefore =
                postProcess.historyAvailableBefore;
            result.historySampled = postProcess.historySampled;
            result.historyCandidateProduced =
                postProcess.historyCandidateProduced;
            result.historyCommitted = postProcess.historyCommitted;
            result.historyAbandoned = postProcess.historyAbandoned;
            result.historyResetReasons = postProcess.historyResetReasons;
            result.currentJitterPixels = postProcess.currentJitterPixels;
            result.previousJitterPixels = postProcess.previousJitterPixels;
            result.taaResolveGraphPassCount =
                postProcess.taaResolveGraphPassCount;
            result.taaHistoryStoreGraphPassCount =
                postProcess.taaHistoryStoreGraphPassCount;
            result.inputColorDomain = postProcess.inputColorDomain;
            result.plannedOutputColorDomain =
                postProcess.plannedOutputColorDomain;
            result.storedOutputColorDomain =
                postProcess.storedOutputColorDomain;
            result.finalOutputFormat = postProcess.finalOutputFormat;
            result.toneMappingTransfer = postProcess.toneMappingTransfer;
            result.presentationTransfer = postProcess.presentationTransfer;
            result.hdrInputReady = postProcess.hdrInputReady;
            result.displayLinearOutputReady =
                postProcess.displayLinearOutputReady;
            result.encodedOutputReady = postProcess.encodedOutputReady;
            result.fallbackUsed = postProcess.fallbackUsed;
            if (result.diagnostic.empty())
            {
                result.diagnostic = receipt.diagnostic;
            }
            return result;
        }

        [[nodiscard]] SampleAmbientOcclusionExecutionDiagnostics
            MakeSampleAmbientOcclusionExecutionDiagnostics(
                const RenderDiagnosticsSnapshot& renderDiagnostics)
        {
            SampleAmbientOcclusionExecutionDiagnostics result;
            const RenderFrameFeatureDiagnostics& frameFeatures =
                renderDiagnostics.frameFeatures;
            const RenderExecutionReceipt& receipt =
                frameFeatures.executionReceipt;

            result.available = frameFeatures.available && receipt.available;
            result.executionReceiptSchemaVersion = receipt.schemaVersion;
            result.executionReceiptStructurallyValid =
                receipt.IsStructurallyValid();
            result.executionReceiptAvailable = receipt.available;
            result.executionReceiptGraphComposed = receipt.graphComposed;
            result.executionReceiptExecutionSucceeded =
                receipt.executionSucceeded;
            result.executionReceiptPresented = receipt.presented;
            result.executionReceiptSucceeded = receipt.succeeded;
            result.frameFeatureSequence = frameFeatures.frameSequence;
            result.receiptFrameSequence = receipt.frameIdentity.frameSequence;
            result.lastPresentedFrameSequence =
                renderDiagnostics.lastPresentedFrameSequence;
            result.presentedFrameAligned =
                result.frameFeatureSequence != 0 &&
                result.frameFeatureSequence == result.receiptFrameSequence &&
                result.receiptFrameSequence ==
                    result.lastPresentedFrameSequence;
            result.mainView = receipt.viewIdentity.role == ViewRole::Main &&
                receipt.viewIdentity.subViewIndex == 0;
            result.sceneRuntimeId = receipt.viewIdentity.sceneRuntimeId;
            result.cameraEntityPacked = receipt.viewIdentity.cameraEntityPacked;
            result.subViewIndex = receipt.viewIdentity.subViewIndex;

            // GFX13 integration point: every field is a direct immutable
            // projection of the renderer-owned receipt. Samples never infer
            // GTAO execution, consumers, or temporal commits from settings.
            const RenderAmbientOcclusionExecutionReceipt& ambientOcclusion =
                receipt.ambientOcclusion;
            result.receiptStructurallyValid =
                ambientOcclusion.IsStructurallyValid();
            result.planContentHash = ambientOcclusion.planContentHash;
            result.requested = ambientOcclusion.requested;
            result.pipelineReady = ambientOcclusion.pipelineReady;
            result.inputsReady = ambientOcclusion.inputsReady;
            result.executed = ambientOcclusion.executed;
            result.lightingConsumerExecuted =
                ambientOcclusion.lightingConsumerExecuted;
            result.linearDepthInputReady =
                ambientOcclusion.linearDepthInputReady;
            result.worldNormalInputReady =
                ambientOcclusion.worldNormalInputReady;
            result.velocityInputReady = ambientOcclusion.velocityInputReady;
            result.velocityProducerExecuted =
                ambientOcclusion.velocityProducerExecuted;
            result.outputPublished = ambientOcclusion.outputPublished;
            result.outputFormat = ambientOcclusion.outputFormat;
            result.horizonSearchGraphPassCount =
                ambientOcclusion.horizonSearchGraphPassCount;
            result.bilateralDenoiseGraphPassCount =
                ambientOcclusion.bilateralDenoiseGraphPassCount;
            result.temporalResolveGraphPassCount =
                ambientOcclusion.temporalResolveGraphPassCount;
            result.historyAvailableBefore =
                ambientOcclusion.historyAvailableBefore;
            result.historySampled = ambientOcclusion.historySampled;
            result.motionReprojectionUsed =
                ambientOcclusion.motionReprojectionUsed;
            result.viewProjectionMotionObserved =
                ambientOcclusion.viewProjectionMotionObserved;
            result.historyCandidateProduced =
                ambientOcclusion.historyCandidateProduced;
            result.historyCommitted = ambientOcclusion.historyCommitted;
            result.historyAbandoned = ambientOcclusion.historyAbandoned;
            result.historyResetReasons = ambientOcclusion.historyResetReasons;
            result.aoFieldContentHash = ambientOcclusion.aoFieldContentHash;
            result.lightingAOFieldContentHash =
                ambientOcclusion.lightingAOFieldContentHash;
            result.velocityFieldIdentity =
                ambientOcclusion.velocityFieldIdentity;
            result.consumerMask =
                static_cast<uint32>(ambientOcclusion.consumerMask);
            result.probeRequested = ambientOcclusion.probeRequested;
            result.probeReady = ambientOcclusion.probeReady;
            result.probeSampleCount = ambientOcclusion.probeSampleCount;
            result.probeOccludedSampleCount =
                ambientOcclusion.probeOccludedSampleCount;
            if (result.probeReady)
            {
                result.probeMinVisibility = ambientOcclusion.probeMinVisibility;
                result.probeMeanVisibility =
                    ambientOcclusion.probeMeanVisibility;
                result.probeMaxVisibility = ambientOcclusion.probeMaxVisibility;
            }
            result.fallbackUsed = ambientOcclusion.fallbackUsed;
            result.diagnostic = ambientOcclusion.diagnostic;
            if (result.diagnostic.empty())
            {
                result.diagnostic = receipt.diagnostic;
            }
            return result;
        }

        [[nodiscard]] SampleHiZReflectionExecutionDiagnostics
            MakeSampleHiZReflectionExecutionDiagnostics(
                const RenderDiagnosticsSnapshot& renderDiagnostics)
        {
            SampleHiZReflectionExecutionDiagnostics result;
            const RenderFrameFeatureDiagnostics& frameFeatures =
                renderDiagnostics.frameFeatures;
            const RenderExecutionReceipt& receipt =
                frameFeatures.hiZReflectionQualificationReceipt;
            const RenderReflectionDiagnostics& reflection =
                frameFeatures.hiZReflectionQualification;

            result.available = reflection.available && receipt.available;
            result.executionReceiptSchemaVersion = receipt.schemaVersion;
            result.executionReceiptStructurallyValid =
                receipt.IsStructurallyValid();
            result.executionReceiptAvailable = receipt.available;
            result.executionReceiptGraphComposed = receipt.graphComposed;
            result.executionReceiptExecutionSucceeded =
                receipt.executionSucceeded;
            result.executionReceiptPresented = receipt.presented;
            result.executionReceiptSucceeded = receipt.succeeded;
            result.frameFeatureSequence = receipt.frameIdentity.frameSequence;
            result.receiptFrameSequence = receipt.frameIdentity.frameSequence;
            result.lastPresentedFrameSequence = receipt.presented
                ? receipt.frameIdentity.frameSequence
                : 0;
            result.presentedFrameAligned =
                result.frameFeatureSequence != 0 &&
                result.frameFeatureSequence == result.receiptFrameSequence &&
                result.receiptFrameSequence ==
                    result.lastPresentedFrameSequence &&
                reflection.frameSequence == result.receiptFrameSequence;
            result.mainView = receipt.viewIdentity.role == ViewRole::Main &&
                receipt.viewIdentity.subViewIndex == 0;

            // This is a one-to-one projection of the presentation-frozen
            // renderer receipt. No sample setting or graph registration is
            // allowed to synthesize SSR execution evidence.
            result.graphExecutionFinalized = reflection.graphExecutionFinalized;
            result.requested = reflection.requested;
            result.supported = reflection.supported;
            result.scheduled = reflection.scheduled;
            result.executed = reflection.executed;
            result.hiZBuilt = reflection.hiZBuilt;
            result.globalIBLReady = reflection.globalIBLReady;
            result.fallbackChainResolved = reflection.fallbackChainResolved;
            result.screenSpaceRequested = reflection.screenSpaceRequested;
            result.screenSpaceTraceInputsReady =
                reflection.screenSpaceTraceInputsReady;
            result.screenSpaceTraceScheduled =
                reflection.screenSpaceTraceScheduled;
            result.halfResolutionTrace = reflection.halfResolutionTrace;
            result.guidedUpscaleScheduled = reflection.guidedUpscaleScheduled;
            result.guidedUpscaleExecuted = reflection.guidedUpscaleExecuted;
            result.screenSpaceApplied = reflection.screenSpaceApplied;
            result.probesApplied = reflection.probesApplied;
            result.reflectionRouteEvidenceReady =
                reflection.reflectionRouteEvidenceReady;
            result.routeMaskRadianceSchemaVersion =
                reflection.routeMaskRadianceSchemaVersion;
            result.localProbeRadianceQualified =
                reflection.localProbeRadianceQualified;
            result.globalIBLRadianceQualified =
                reflection.globalIBLRadianceQualified;
            result.readyProbeCount = reflection.readyProbeCount;
            result.hiZMipCount = reflection.hiZMipCount;
            result.hiZGraphPassCount = reflection.hiZGraphPassCount;
            result.traceGraphPassCount = reflection.traceGraphPassCount;
            result.resolveGraphPassCount = reflection.resolveGraphPassCount;
            result.traceExtent = reflection.traceExtent;
            result.resolvedExtent = reflection.resolvedExtent;
            result.reflectionFrameSequence = reflection.frameSequence;
            result.reflectionPlanIdentity = reflection.reflectionPlanIdentity;
            result.lightingPlanIdentity = reflection.lightingPlanIdentity;
            result.configurationIdentity = reflection.configurationIdentity;
            result.pipelineIdentity = reflection.pipelineIdentity;
            result.depthPyramidIdentity = reflection.depthPyramidIdentity;
            result.reflectionSurfaceIdentity =
                reflection.reflectionSurfaceIdentity;
            result.exposureStateContentHash =
                reflection.exposureStateContentHash;
            result.screenSpaceHitPixelCount =
                reflection.screenSpaceHitPixelCount;
            result.localProbePixelCount = reflection.localProbePixelCount;
            result.globalIBLPixelCount = reflection.globalIBLPixelCount;
            result.reflectionReadbackSampleCount =
                reflection.reflectionReadbackSampleCount;
            result.reflectionRouteSampleCount =
                reflection.reflectionRouteSampleCount;
            result.backgroundPixelCount = reflection.backgroundPixelCount;
            result.nonReflectivePixelCount = reflection.nonReflectivePixelCount;
            result.fallbackReason = reflection.fallbackReason;
            return result;
        }

        [[nodiscard]] SampleWeightedBlendedOITExecutionDiagnostics
            MakeSampleWeightedBlendedOITExecutionDiagnostics(
                const RenderDiagnosticsSnapshot& renderDiagnostics)
        {
            constexpr std::string_view ClearPassName =
                "WeightedBlendedOITClear";
            constexpr std::string_view MeshWeightedPassName =
                "TransparentWeightedBlendedOIT";
            constexpr std::string_view ParticleWeightedPassName =
                "ParticleWeightedBlendedOIT";
            constexpr std::string_view CompositePassName =
                "WeightedBlendedOITComposite";

            SampleWeightedBlendedOITExecutionDiagnostics result;
            const RenderFrameFeatureDiagnostics& frameFeatures =
                renderDiagnostics.frameFeatures;
            const RenderExecutionReceipt& receipt =
                frameFeatures.executionReceipt;

            result.available = frameFeatures.available && receipt.available;
            result.executionReceiptSchemaVersion = receipt.schemaVersion;
            result.executionReceiptStructurallyValid =
                receipt.IsStructurallyValid();
            result.executionReceiptAvailable = receipt.available;
            result.executionReceiptGraphComposed = receipt.graphComposed;
            result.executionReceiptExecutionSucceeded =
                receipt.executionSucceeded;
            result.executionReceiptPresented = receipt.presented;
            result.executionReceiptSucceeded = receipt.succeeded;
            result.frameFeatureSequence = frameFeatures.frameSequence;
            result.receiptFrameSequence = receipt.frameIdentity.frameSequence;
            result.lastPresentedFrameSequence =
                renderDiagnostics.lastPresentedFrameSequence;
            result.presentedFrameAligned =
                result.frameFeatureSequence != 0 &&
                result.frameFeatureSequence == result.receiptFrameSequence &&
                result.receiptFrameSequence ==
                    result.lastPresentedFrameSequence;
            result.mainView = receipt.viewIdentity.role == ViewRole::Main &&
                receipt.viewIdentity.subViewIndex == 0;

            const auto feature = std::find_if(
                receipt.features.begin(), receipt.features.end(),
                [](const RenderFeatureExecutionReceipt& candidate)
                {
                    return candidate.featureId ==
                        BuiltinRenderFeatureIds::Translucency;
                });
            if (feature == receipt.features.end())
            {
                result.diagnostic = receipt.diagnostic.empty()
                    ? "Presented render receipt does not contain the translucent feature"
                    : receipt.diagnostic;
                return result;
            }

            result.featureFound = true;
            result.featureSelected = feature->selected;
            result.featureRequired =
                feature->requirement == RenderFeatureRequirement::Required;
            result.featureExecuted = feature->readiness.executed;
            result.featureFallbackUsed = feature->fallbackUsed;
            result.featureGraphPassCount = feature->graphPassCount;
            result.featureExecutedGraphPassCount =
                feature->executedGraphPassCount;
            result.allFeatureGraphPassesExecuted =
                result.featureGraphPassCount != 0 &&
                result.featureExecutedGraphPassCount ==
                    result.featureGraphPassCount;
            result.diagnostic = feature->diagnostic;

            uint32 clearIndex = std::numeric_limits<uint32>::max();
            uint32 firstWeightedIndex = std::numeric_limits<uint32>::max();
            uint32 lastWeightedIndex = 0;
            uint32 compositeIndex = std::numeric_limits<uint32>::max();
            for (uint32 index = 0;
                 index < static_cast<uint32>(feature->graphPassNames.size());
                 ++index)
            {
                const std::string& passName = feature->graphPassNames[index];
                if (passName == ClearPassName)
                {
                    ++result.clearGraphPassCount;
                    clearIndex = index;
                }
                else if (passName == MeshWeightedPassName)
                {
                    ++result.meshWeightedGraphPassCount;
                    firstWeightedIndex = std::min(firstWeightedIndex, index);
                    lastWeightedIndex = std::max(lastWeightedIndex, index);
                }
                else if (passName == ParticleWeightedPassName)
                {
                    ++result.particleWeightedGraphPassCount;
                    firstWeightedIndex = std::min(firstWeightedIndex, index);
                    lastWeightedIndex = std::max(lastWeightedIndex, index);
                }
                else if (passName == CompositePassName)
                {
                    ++result.compositeGraphPassCount;
                    compositeIndex = index;
                }
            }

            result.passOrderValid = result.clearGraphPassCount == 1 &&
                result.meshWeightedGraphPassCount +
                        result.particleWeightedGraphPassCount !=
                    0 &&
                result.compositeGraphPassCount == 1 &&
                clearIndex < firstWeightedIndex &&
                lastWeightedIndex < compositeIndex;
            if (result.diagnostic.empty() && !result.passOrderValid)
            {
                result.diagnostic =
                    "Translucent feature did not record clear, weighted accumulation, and composite in the required order";
            }
            return result;
        }

        SampleRenderDiagnostics MakeSampleRenderDiagnostics(
            const RenderDiagnosticsSnapshot& renderDiagnostics,
            const Engine& engine,
            const EngineRenderRuntimeDiagnostics* presentedEngine = nullptr)
        {
            SampleRenderDiagnostics result;
            const EngineRenderRuntimeDiagnostics engineDiagnostics = presentedEngine
                ? *presentedEngine : engine.GetRenderRuntimeDiagnostics();
            result.workBudget = renderDiagnostics.workBudget;
            result.virtualGeometryRequested = engine.GetRenderFrameSettings().enableVirtualGeometry;
            const RenderFrameFeatureDiagnostics& diagnostics =
                renderDiagnostics.frameFeatures;
            result.available = diagnostics.available;
            result.diffuseGIRequested = diagnostics.diffuseGIRequested;
            result.diffuseGIFailureMask = diagnostics.diffuseGI.failureMask;
            const uint64 completedGI = diagnostics.diffuseGI.frameSequence;
            if (diagnostics.diffuseGIRequested && diagnostics.diffuseGI.completed && completedGI &&
                completedGI == renderDiagnostics.lastSubmittedFrameSequence &&
                completedGI == renderDiagnostics.lastPresentedFrameSequence &&
                completedGI == diagnostics.frameSequence &&
                completedGI == diagnostics.executionReceipt.frameIdentity.frameSequence &&
                diagnostics.executionReceipt.presented && diagnostics.executionReceipt.succeeded)
                result.sceneGI = diagnostics.diffuseGI.sceneGI;
            result.pointBounce = diagnostics.diffuseGI.pointBounce;
            result.diffuseGICompleted = diagnostics.diffuseGI.completed;
            result.diffuseGIFrameSequence = diagnostics.diffuseGI.frameSequence;
            result.diffuseGIRays = diagnostics.diffuseGI.rays;
            result.diffuseGIInvalidSamples = diagnostics.diffuseGI.invalidSamples;
            result.pointLightsEnabled = diagnostics.diffuseGI.pointLightsEnabled;
            result.pointLightCount = diagnostics.diffuseGI.pointLightCount;
            result.pointLightRays = diagnostics.diffuseGI.pointLightRays;
            result.pointLightVisible = diagnostics.diffuseGI.pointLightVisible;
            result.pointLightTruncated = diagnostics.diffuseGI.pointLightTruncated;
            result.litReflectionRays = diagnostics.diffuseGI.reflectedRays;
            const auto& reflection = diagnostics.reflection;
            const auto& receipt = diagnostics.executionReceipt;
            result.presentedRiverSurface =
                HasSamplePresentedRiver(receipt, renderDiagnostics.lastPresentedFrameSequence);
            if (diagnostics.available && receipt.presented && receipt.executionSucceeded && receipt.succeeded &&
                diagnostics.frameSequence == receipt.frameIdentity.frameSequence &&
                diagnostics.frameSequence == renderDiagnostics.lastPresentedFrameSequence &&
                receipt.viewIdentity.role == ViewRole::Main && receipt.viewIdentity.subViewIndex == 0)
            {
                result.vegetationVelocityDraws = diagnostics.vegetationVelocityDraws;
            }
            result.presentedSSRTrace.frameSequence = reflection.frameSequence;
            result.presentedSSRTrace.presented = reflection.available && receipt.presented &&
                receipt.succeeded && receipt.executionSucceeded &&
                receipt.viewIdentity.role == ViewRole::Main && receipt.viewIdentity.subViewIndex == 0 &&
                receipt.frameIdentity.frameSequence == reflection.frameSequence &&
                renderDiagnostics.lastPresentedFrameSequence == reflection.frameSequence;
            result.presentedSSRTrace.graphExecutionFinalized = reflection.graphExecutionFinalized;
            result.presentedSSRTrace.executed = reflection.executed;
            result.presentedSSRTrace.hiZBuilt = reflection.hiZBuilt;
            result.presentedSSRTrace.traceScheduled = reflection.screenSpaceTraceScheduled;
            result.presentedSSRTrace.hiZMipCount = reflection.hiZMipCount;
            result.presentedSSRTrace.hiZPassCount = reflection.hiZGraphPassCount;
            result.presentedSSRTrace.tracePassCount = reflection.traceGraphPassCount;
            result.presentedSSRTrace.resolvePassCount = reflection.resolveGraphPassCount;
            result.diffuseGIHits = diagnostics.diffuseGI.hits;
            result.diffuseGITransmissionSegments = diagnostics.diffuseGI.transmissionSegments;
            result.diffuseGIHistoryFrameSequence = diagnostics.diffuseGI.historyFrameSequence;
            result.diffuseGIHistorySampled = diagnostics.diffuseGI.historySampled;
            result.diffuseGIHistoryCommitted = diagnostics.diffuseGI.historyCommitted;
            result.diffuseGIEnvironmentHistoryFrameSequence = diagnostics.diffuseGI.environmentHistoryFrameSequence;
            result.diffuseGIEnvironmentHistorySampled = diagnostics.diffuseGI.environmentHistorySampled;
            result.diffuseGIEnvironmentHistoryCommitted = diagnostics.diffuseGI.environmentHistoryCommitted;
            result.renderAttempted = diagnostics.renderAttempted;
            result.rendered = diagnostics.rendered;
            result.graphBuilt = diagnostics.graphBuilt;
            result.graphCompiled = diagnostics.graphCompiled;
            result.renderGraphTotalPasses = diagnostics.renderGraphTotalPasses;
            result.visibleObjectCount = diagnostics.visibleObjectCount;
            result.renderSceneLightCount = diagnostics.renderSceneLightCount;
            result.renderSceneValuesAvailable =
                renderDiagnostics.sceneValues.available;
            result.renderSceneFrameSequence =
                renderDiagnostics.sceneValues.frameSequence;
            result.renderSceneAppliedRevision =
                renderDiagnostics.sceneValues.appliedSceneRevision;
            result.renderSceneRequiredRevision =
                renderDiagnostics.sceneValues.requiredSceneRevision;
            result.renderSceneObjectCount =
                renderDiagnostics.sceneValues.objectCount;
            result.renderSceneValueLightCount =
                renderDiagnostics.sceneValues.lightCount;
            result.renderSceneLightStateHash =
                renderDiagnostics.sceneValues.lightStateHash;
            const RenderMutationEvidenceDiagnostics& mutationEvidence =
                renderDiagnostics.mutationEvidence;
            SampleRenderMutationEvidenceDiagnostics& sampleMutationEvidence =
                result.mutationEvidence;
            sampleMutationEvidence.available = mutationEvidence.completion.available;
            sampleMutationEvidence.saturated = mutationEvidence.completion.saturated;
            sampleMutationEvidence.evidenceEpoch =
                mutationEvidence.completion.evidenceEpoch;
            sampleMutationEvidence.completedPresentationCount =
                mutationEvidence.completion.completedPresentationCount;
            sampleMutationEvidence.completedFrameSequence =
                mutationEvidence.completion.completedFrameSequence;
            sampleMutationEvidence.requiredSceneRevision =
                mutationEvidence.completion.requiredSceneRevision;
            sampleMutationEvidence.appliedSceneRevision =
                mutationEvidence.completion.appliedSceneRevision;
            sampleMutationEvidence.sceneFullRebuildCount =
                mutationEvidence.scene.fullRebuildCount;
            sampleMutationEvidence.sceneIncrementalCommitCount =
                mutationEvidence.scene.incrementalCommitCount;
            sampleMutationEvidence.sceneRebuiltObjectCount =
                mutationEvidence.scene.rebuiltObjectCount;
            sampleMutationEvidence.sceneRemovedObjectCount =
                mutationEvidence.scene.removedObjectCount;
            sampleMutationEvidence.gpuSceneFullPublicationCount =
                mutationEvidence.gpuScenePublication.fullPublicationCount;
            sampleMutationEvidence.gpuSceneIncrementalPublicationCount =
                mutationEvidence.gpuScenePublication.incrementalPublicationCount;
            sampleMutationEvidence.gpuSceneIdentityOnlyPublicationCount =
                mutationEvidence.gpuScenePublication.identityOnlyPublicationCount;
            sampleMutationEvidence.gpuSceneMaterializedObjectCount =
                mutationEvidence.gpuScenePublication.materializedObjectCount;
            sampleMutationEvidence.gpuSceneAddCount =
                mutationEvidence.gpuScenePublication.addCount;
            sampleMutationEvidence.gpuSceneUpdateCount =
                mutationEvidence.gpuScenePublication.updateCount;
            sampleMutationEvidence.gpuSceneRemoveCount =
                mutationEvidence.gpuScenePublication.removeCount;
            sampleMutationEvidence.gpuSceneNoOpCount =
                mutationEvidence.gpuScenePublication.noOpCount;
            sampleMutationEvidence.gpuSceneSubmittedUploadCount =
                mutationEvidence.gpuSceneUpload.submittedUploadCount;
            sampleMutationEvidence.gpuSceneUploadBytes =
                mutationEvidence.gpuSceneUpload.uploadBytes;
            sampleMutationEvidence.gpuSceneUploadRangeCount =
                mutationEvidence.gpuSceneUpload.uploadRangeCount;
            sampleMutationEvidence.gpuSceneFullUploadCount =
                mutationEvidence.gpuSceneUpload.fullUploadCount;
            sampleMutationEvidence.gpuSceneSubmittedUploadedRowCount =
                mutationEvidence.gpuSceneUpload.submittedUploadedRowCount;
            sampleMutationEvidence.gpuCullingInstancePatchedRowCount =
                mutationEvidence.gpuCulling.instancePatchedRowCount;
            sampleMutationEvidence.gpuCullingCandidatePatchedRowCount =
                mutationEvidence.gpuCulling.candidatePatchedRowCount;
            sampleMutationEvidence.gpuCullingActiveRowPatchedRowCount =
                mutationEvidence.gpuCulling.activeRowPatchedRowCount;
            sampleMutationEvidence.gpuCullingInstanceUploadedRowCount =
                mutationEvidence.gpuCulling.instanceUploadedRowCount;
            sampleMutationEvidence.gpuCullingCandidateUploadedRowCount =
                mutationEvidence.gpuCulling.candidateUploadedRowCount;
            sampleMutationEvidence.gpuCullingActiveRowUploadedRowCount =
                mutationEvidence.gpuCulling.activeRowUploadedRowCount;
            sampleMutationEvidence.gpuCullingInstanceUploadBytes =
                mutationEvidence.gpuCulling.instanceUploadBytes;
            sampleMutationEvidence.gpuCullingCandidateUploadBytes =
                mutationEvidence.gpuCulling.candidateUploadBytes;
            sampleMutationEvidence.gpuCullingActiveRowUploadBytes =
                mutationEvidence.gpuCulling.activeRowUploadBytes;
            sampleMutationEvidence.gpuCullingInstanceFullMaterializationCount =
                mutationEvidence.gpuCulling.instanceFullMaterializationCount;
            sampleMutationEvidence.gpuCullingCandidateFullMaterializationCount =
                mutationEvidence.gpuCulling.candidateFullMaterializationCount;
            sampleMutationEvidence.gpuCullingActiveRowFullMaterializationCount =
                mutationEvidence.gpuCulling.activeRowFullMaterializationCount;
            sampleMutationEvidence.gpuCullingContinuityFullMaterializationCount =
                mutationEvidence.gpuCulling.continuityFullMaterializationCount;
            sampleMutationEvidence.gpuCullingCapacityFullMaterializationCount =
                mutationEvidence.gpuCulling.capacityFullMaterializationCount;
            sampleMutationEvidence.directRasterInstancePatchedRowCount =
                mutationEvidence.directRaster.instancePatchedRowCount;
            sampleMutationEvidence.directRasterIndexPatchedRowCount =
                mutationEvidence.directRaster.indexPatchedRowCount;
            sampleMutationEvidence.directRasterInstanceUploadBytes =
                mutationEvidence.directRaster.instanceUploadBytes;
            sampleMutationEvidence.directRasterIndexUploadBytes =
                mutationEvidence.directRaster.indexUploadBytes;
            sampleMutationEvidence.directRasterInstanceFullMaterializationCount =
                mutationEvidence.directRaster.instanceFullMaterializationCount;
            sampleMutationEvidence.directRasterIndexFullMaterializationCount =
                mutationEvidence.directRaster.indexFullMaterializationCount;
            sampleMutationEvidence.gpuCullingOwnerCount =
                mutationEvidence.gpuCullingOwnerCount;
            sampleMutationEvidence.directRasterOwnerCount =
                mutationEvidence.directRasterOwnerCount;
            result.engineRenderRuntimeAvailable = engineDiagnostics.available;
            result.engineRequiredSceneFrameSequence =
                engineDiagnostics.requiredSceneFrameSequence;
            result.engineRequiredSceneRevision =
                engineDiagnostics.requiredSceneRevision;
            result.temporalEpoch = engineDiagnostics.temporalEpoch;
            result.activeCameraIdentity = engineDiagnostics.cameraIdentity;
            result.activeCameraCutRevision =
                engineDiagnostics.cameraCutRevision;
            result.temporalResetCount = engineDiagnostics.temporalResetCount;
            result.acceptedExtractionDiagnosticsAvailable =
                engineDiagnostics.available;
            const AcceptedExtractionDiagnosticsSnapshot& acceptedExtraction =
                engineDiagnostics.acceptedExtractionDiagnostics;
            result.acceptedExtractionPublicationCount =
                acceptedExtraction.acceptedPublicationCount;
            result.acceptedExtractionLastSourceFrameSequence =
                acceptedExtraction.lastAcceptedSourceFrameSequence;
            result.acceptedExtractionLastSceneRevision =
                acceptedExtraction.lastAcceptedSceneRevision;
            result.acceptedExtractionCumulativeFullScanCount =
                acceptedExtraction.cumulativeFullScanCount;
            result.acceptedExtractionCumulativeChangeFeedChangeCount =
                acceptedExtraction.cumulativeChangeFeedChangeCount;
            result.acceptedExtractionCumulativeActorRebuildCount =
                acceptedExtraction.cumulativeActorRebuildCount;
            result.acceptedExtractionCumulativeProxyVisitCount =
                acceptedExtraction.cumulativeProxyVisitCount;
            result.acceptedExtractionCumulativeComponentVisitCount =
                acceptedExtraction.cumulativeComponentVisitCount;
            result.acceptedExtractionCumulativeFeatureProviderVisitCount =
                acceptedExtraction.cumulativeFeatureProviderVisitCount;
            result.acceptedExtractionContinuityLossCount =
                acceptedExtraction.continuityLossCount;
            if (engineDiagnostics.available)
            {
                // Sequence zero is an observed state before the first
                // application frame; it is not the same as a missing runtime
                // observation.
                result.lastSubmittedFrameSequence =
                    DiagnosticValue<uint64>::Available(
                        renderDiagnostics.lastSubmittedFrameSequence);
                result.lastPresentedFrameSequence =
                    DiagnosticValue<uint64>::Available(
                        renderDiagnostics.lastPresentedFrameSequence);
            }
            else
            {
                constexpr const char* RenderRuntimeUnavailable =
                    "Engine render-runtime composition is unavailable.";
                result.lastSubmittedFrameSequence =
                    DiagnosticValue<uint64>::Unavailable(
                        RenderRuntimeUnavailable);
                result.lastPresentedFrameSequence =
                    DiagnosticValue<uint64>::Unavailable(
                        RenderRuntimeUnavailable);
            }
            if (engine.IsInitialized())
            {
                result.engineUpdateTickCount =
                    DiagnosticValue<uint64>::Available(
                        engine.GetFrameNumber());
            }
            else
            {
                result.engineUpdateTickCount =
                    DiagnosticValue<uint64>::Unavailable(
                        "Engine is not initialized.");
            }
            const RenderNativeValidationDiagnostics& nativeValidation =
                renderDiagnostics.nativeValidation;
            result.nativeValidationAvailable = nativeValidation.available;
            result.nativeValidationEnabled = nativeValidation.enabled;
            result.nativeValidationReadComplete =
                nativeValidation.readComplete;
            result.nativeValidationWarningCount =
                nativeValidation.warningCount;
            result.nativeValidationErrorCount = nativeValidation.errorCount;
            result.nativeValidationCorruptionCount =
                nativeValidation.corruptionCount;
            result.requestedPostProcessEffectCount =
                diagnostics.requestedPostProcessEffectCount;
            result.enabledPostProcessEffectCount =
                diagnostics.enabledPostProcessEffectCount;
            result.unsupportedPostProcessSkippedCount =
                diagnostics.unsupportedPostProcessSkippedCount;
            result.postProcessGraphPassCount =
                diagnostics.postProcessGraphPassCount;
            result.postProcessActualExecution =
                MakeSamplePostProcessExecutionDiagnostics(renderDiagnostics);
            result.transparentTemporalExecutionQualified =
                renderDiagnostics.frameFeatures.available &&
                renderDiagnostics.frameFeatures.frameSequence == renderDiagnostics.lastPresentedFrameSequence &&
                renderDiagnostics.frameFeatures.executionReceipt.IsStructurallyValid() &&
                HasSampleTransparentTemporalExecution(
                    renderDiagnostics.frameFeatures.executionReceipt, renderDiagnostics.lastPresentedFrameSequence);
            result.ambientOcclusionActualExecution =
                MakeSampleAmbientOcclusionExecutionDiagnostics(renderDiagnostics);
            result.hizReflectionActualExecution =
                MakeSampleHiZReflectionExecutionDiagnostics(renderDiagnostics);
            result.toonLightingActualExecution =
                ProjectSampleToonLightingExecutionDiagnostics(
                    renderDiagnostics);
            result.toonOutlineActualExecution =
                ProjectSampleToonOutlineExecutionDiagnostics(
                    renderDiagnostics);
            result.particleVfxActualExecution =
                ProjectSampleParticleVfxExecutionDiagnostics(
                    renderDiagnostics);
            result.waterSurfaceActualExecution =
                ProjectSampleWaterSurfaceExecutionDiagnostics(
                    renderDiagnostics);
            result.weightedBlendedOITActualExecution =
                MakeSampleWeightedBlendedOITExecutionDiagnostics(
                    renderDiagnostics);
            result.transparentAlphaBlendDrawCount =
                diagnostics.transparent.alphaBlendDrawCount;
            result.transparentPremultipliedDrawCount =
                diagnostics.transparent.premultipliedDrawCount;
            result.transparentAdditiveDrawCount =
                diagnostics.transparent.additiveDrawCount;
            result.transparentThinTransmissionDrawCount =
                diagnostics.transparent.thinTransmissionDrawCount;
            result.transparentOpaqueSceneColorPyramidReady =
                diagnostics.transparent.opaqueSceneColorPyramidReady;
            result.transparentOpaqueSceneColorPyramidBuilt =
                diagnostics.transparent.opaqueSceneColorPyramidBuilt;
            result.transparentReactiveMaskAttachmentBound =
                diagnostics.transparent.reactiveMaskAttachmentBound;
            result.transparentReactiveMaskWriteDrawCount =
                diagnostics.transparent.reactiveMaskWriteDrawCount;
            result.transparentPriorityBucketCount =
                diagnostics.transparent.translucencyPriorityBucketCount;
            result.transparentFallbackCount =
                diagnostics.transparent.translucencyFallbackCount;
            const RenderFrameFeatureDiagnostics& frameFeatures =
                renderDiagnostics.frameFeatures;
            const RenderExecutionReceipt& executionReceipt =
                frameFeatures.executionReceipt;
            result.transparentFrameFeatureSequence = frameFeatures.frameSequence;
            result.transparentReceiptFrameSequence =
                executionReceipt.frameIdentity.frameSequence;
            result.transparentLastPresentedFrameSequence =
                renderDiagnostics.lastPresentedFrameSequence;
            result.transparentPresentedFrameAligned =
                frameFeatures.available &&
                executionReceipt.schemaVersion ==
                    RVX_RENDER_EXECUTION_RECEIPT_SCHEMA_VERSION &&
                executionReceipt.IsStructurallyValid() &&
                executionReceipt.available && executionReceipt.graphComposed &&
                executionReceipt.executionSucceeded && executionReceipt.presented &&
                executionReceipt.succeeded &&
                executionReceipt.viewIdentity.role == ViewRole::Main &&
                executionReceipt.viewIdentity.subViewIndex == 0 &&
                result.transparentFrameFeatureSequence != 0 &&
                result.transparentFrameFeatureSequence ==
                    result.transparentReceiptFrameSequence &&
                result.transparentReceiptFrameSequence ==
                    result.transparentLastPresentedFrameSequence;
            result.clusteredLightingInitialized =
                diagnostics.clusteredLightingInitialized;
            result.clusteredLightingActiveClusters =
                diagnostics.clusteredLightingActiveClusters;
            result.textureIBLEnabled = diagnostics.textureIBLEnabled;
            const auto& ibl = diagnostics.environmentIBL;
            result.localIrradianceRequested = ibl.localIrradianceRequested;
            result.localIrradianceReady = ibl.localIrradianceReady;
            result.localIrradianceExecutedFrame = ibl.localIrradianceExecutedFrame;
            if (diagnostics.available && receipt.presented && receipt.executionSucceeded &&
                receipt.succeeded && receipt.lighting.iblExecutionReady &&
                receipt.frameIdentity.frameSequence == diagnostics.frameSequence &&
                diagnostics.frameSequence == renderDiagnostics.lastPresentedFrameSequence &&
                receipt.viewIdentity.role == ViewRole::Main && receipt.viewIdentity.subViewIndex == 0)
            {
                result.localIrradiancePresentedFrame = ibl.localIrradiancePresentedFrame;
            }
            result.directionalShadowAvailable =
                diagnostics.directionalShadow.available;
            result.directionalShadowRequested =
                diagnostics.directionalShadow.requested;
            result.directionalShadowSupported =
                diagnostics.directionalShadow.supported;
            result.directionalShadowOutputReady =
                diagnostics.directionalShadow.outputReady;
            result.directionalShadowSamplingEnabled =
                diagnostics.directionalShadow.samplingEnabled;
            result.directionalShadowRequestedCascadeCount =
                diagnostics.directionalShadow.requestedCascadeCount;
            result.directionalShadowProducedCascadeCount =
                diagnostics.directionalShadow.producedCascadeCount;
            result.directionalShadowResolvedCascadeCount =
                diagnostics.directionalShadow.resolvedCascadeCount;
            result.directionalShadowMapSize =
                diagnostics.directionalShadow.shadowMapSize;
            result.directionalShadowCasterCount =
                diagnostics.directionalShadow.shadowCasterCount;
            result.directionalShadowDrawCount =
                diagnostics.directionalShadow.drawCount;
            result.directionalShadowReason =
                diagnostics.directionalShadow.reason;
            const RenderLocalLightingDiagnostics& localLighting =
                diagnostics.localLighting;
            result.localLightingAvailable = localLighting.available;
            result.pointLightRequestedCount =
                localLighting.pointLightRequested;
            result.pointLightAdmittedCount =
                localLighting.pointLightAdmitted;
            result.pointLightCapacity = localLighting.pointLightCapacity;
            result.pointLightOverflowCount =
                localLighting.pointLightOverflow;
            result.spotLightRequestedCount =
                localLighting.spotLightRequested;
            result.spotLightAdmittedCount =
                localLighting.spotLightAdmitted;
            result.spotLightCapacity = localLighting.spotLightCapacity;
            result.spotLightOverflowCount =
                localLighting.spotLightOverflow;
            result.pointShadowRequestedCount =
                localLighting.pointShadowRequested;
            result.pointShadowSupported =
                localLighting.pointShadowSupported;
            result.pointShadowReason = localLighting.pointShadowReason;
            result.spotShadowRequestedCount =
                localLighting.spotShadowRequested;
            result.spotShadowSupported = localLighting.spotShadowSupported;
            result.spotShadowReason = localLighting.spotShadowReason;
            result.localShadowRequestCount =
                localLighting.localShadowRequestCount;
            result.localShadowCasterDrawCount =
                localLighting.localShadowCasterDrawCount;
            result.localShadowAtlasReady =
                localLighting.localShadowAtlasReady;
            result.localShadowFallbackReason =
                localLighting.localShadowReason;
            result.hzbRequested = diagnostics.hzb.requested;
            result.hzbSupported = diagnostics.hzb.supported;
            result.hzbEnabled = diagnostics.hzb.enabled;
            result.hzbReason = diagnostics.hzb.reason;
            const RenderTransparentPassDiagnostics& transparent =
                diagnostics.transparent;
            result.transparentAvailable = transparent.available;
            result.transparentOrderValid = transparent.orderValid;
            result.transparentOrderHash = transparent.orderHash;
            result.transparentRejectedNonFiniteDepthCount =
                transparent.rejectedNonFiniteDepthCount;
            result.transparentCandidateDrawItemCount =
                transparent.candidateDrawItemCount;
            result.transparentPreparedDrawItemCount =
                transparent.preparedDrawItemCount;
            result.transparentExecutedPacketCount =
                transparent.executedPacketCount;
            result.transparentExecutedDrawCount =
                transparent.executedDrawCount;
            result.transparentSkippedMaterialBindingCount =
                transparent.skippedMaterialBindingCount;
            result.transparentSkippedResourceCount =
                transparent.skippedResourceCount;
            result.transparentSkippedExecutionDrawCount =
                transparent.skippedExecutionDrawCount;
            result.transparentMaterialBindingCount =
                transparent.materialBindingCount;
            result.transparentMaterialFallbackBindingCount =
                transparent.materialFallbackBindingCount;
            result.transparentMaterialTextureFlags =
                transparent.materialTextureFlags;
            result.transparentMaterialFallbackTextureFlags =
                transparent.materialFallbackTextureFlags;
            result.transparentNoWork = transparent.noWork;
            result.transparentPreflightFailed = transparent.preflightFailed;
            result.transparentExecutionFailed = transparent.executionFailed;
            result.materialReady = diagnostics.material.ready;
            result.materialUsedFallback = diagnostics.material.usedFallback;
            result.materialConstantsUpdated =
                diagnostics.material.constantsUpdated;
            result.materialDescriptorSetAvailable =
                diagnostics.material.descriptorSetAvailable;
            result.materialTextureFlags = diagnostics.material.textureFlags;
            result.presentedMaterialBindingsAvailable =
                diagnostics.material.presentedBindingsAvailable;
            result.presentedMaterialBindingsOverflow =
                diagnostics.material.presentedBindingsOverflow;
            result.presentedMaterialBindings.reserve(
                diagnostics.material.presentedBindings.size());
            for (const RenderPresentedMaterialBindingReceipt& receipt :
                 diagnostics.material.presentedBindings)
            {
                result.presentedMaterialBindings.push_back(
                    {receipt.material,
                     receipt.contentRevision,
                     receipt.descriptorContentKey,
                     receipt.descriptorRevision,
                     receipt.textureEntries,
                     receipt.fallbackUsed,
                     receipt.frameSequence,
                     receipt.presentationSequence,
                     receipt.parameterLayoutHash,
                     receipt.featureMask,
                     receipt.shadingModel,
                     receipt.surfacePathEligibility});
            }
            result.presentedSkinningPalettesAvailable =
                diagnostics.skinning.presentedReceiptsAvailable;
            result.presentedSkinningPalettesOverflow =
                diagnostics.skinning.presentedReceiptsOverflow;
            result.presentedSkinningPalettes.reserve(
                diagnostics.skinning.presentedReceipts.size());
            for (const RenderPresentedSkinningPaletteReceipt& receipt :
                 diagnostics.skinning.presentedReceipts)
            {
                result.presentedSkinningPalettes.push_back(
                    {receipt.providerComponentId,
                     receipt.sourceModelResourceId,
                     receipt.poseSequence,
                     receipt.paletteHash,
                     receipt.paletteCount,
                     receipt.lane,
                     receipt.frameSequence,
                     receipt.presentationSequence});
            }
            result.renderPendingUploadCount = diagnostics.pendingUploadCount;
            result.renderRetirementEntryCount =
                renderDiagnostics.retirement.entryCount;
            const RenderInstancingDiagnostics& instancing =
                diagnostics.instancing;
            result.instancingRequestedMode = GetRenderInstancingModeName(
                instancing.requestedMode);
            result.deferredInstancing = instancing.deferred;
            result.opaqueInstancingPlanAvailable =
                instancing.opaquePlanAvailable;
            result.opaqueInstancingPreflightSucceeded =
                instancing.opaquePreflightSucceeded;
            result.opaqueInstancingPlannedPacketCount =
                instancing.opaquePlannedPacketCount;
            result.opaqueInstancingPlannedDrawCount =
                instancing.opaquePlannedDrawCount;
            result.opaqueInstancingPlannedInstanceCount =
                instancing.opaquePlannedInstanceCount;
            result.opaqueInstancingPlannedBatchCount =
                instancing.opaquePlannedBatchCount;
            result.opaqueInstancingExecutedPacketCount =
                instancing.opaqueExecutedPacketCount;
            result.opaqueInstancingSubmittedDrawCount =
                instancing.opaqueSubmittedDrawCount;
            result.opaqueInstancingSubmittedInstanceCount =
                instancing.opaqueSubmittedInstanceCount;
            result.opaqueInstancingBatchCount =
                instancing.opaqueInstancedBatchCount;
            result.opaqueInstancingFallbackBatchCount =
                instancing.opaqueFallbackBatchCount;
            const RenderGPUDrivenCullingDiagnostics& gpuDriven =
                diagnostics.gpuDrivenCulling;
            const auto copyRasterTranscript =
                [](const RasterTranscriptDigest& source,
                   SampleRasterTranscript& destination)
            {
                destination.available = source.available;
                destination.entryCount = source.entryCount;
                destination.orderedIdentityHash = source.orderedIdentityHash;
                destination.consumedPayloadHash = source.consumedPayloadHash;
                destination.unorderedIdentityHash = source.unorderedIdentityHash;
                destination.unorderedIdentityHashSecondary =
                    source.unorderedIdentityHashSecondary;
                destination.unorderedConsumedPayloadHash =
                    source.unorderedConsumedPayloadHash;
                destination.unorderedConsumedPayloadHashSecondary =
                    source.unorderedConsumedPayloadHashSecondary;
            };
            const auto copyGPUSceneQualification =
                [&copyRasterTranscript](
                    const GPUSceneCullingQualificationDiagnostics& source,
                    SampleGPUSceneCullingQualification& destination)
            {
                destination.requested = source.requested;
                destination.required = source.required;
                destination.readbackAllocated = source.readbackAllocated;
                destination.copyRecorded = source.copyRecorded;
                destination.submissionAccepted = source.submissionAccepted;
                destination.completionObserved = source.completionObserved;
                destination.compared = source.compared;
                destination.matched = source.matched;
                destination.inputCoverageCompared = source.inputCoverageCompared;
                destination.inputCoverageMatched = source.inputCoverageMatched;
                destination.directVisibilityCoverageCompared =
                    source.directVisibilityCoverageCompared;
                destination.directVisibilityCoverageMatched =
                    source.directVisibilityCoverageMatched;
                destination.cullOutputsCompared = source.cullOutputsCompared;
                destination.cullOutputsMatched = source.cullOutputsMatched;
                destination.indirectArgumentsCompared =
                    source.indirectArgumentsCompared;
                destination.indirectArgumentsMatched =
                    source.indirectArgumentsMatched;
                destination.rasterPayloadCompared = source.rasterPayloadCompared;
                destination.rasterPayloadMatched = source.rasterPayloadMatched;
                destination.mismatch =
                    GetGPUSceneCullingQualificationMismatchName(source.mismatch);
                destination.activeRowCount = source.activeRowCount;
                destination.drawGroupCount = source.drawGroupCount;
                destination.expectedInputPacketCount =
                    source.expectedInputPacketCount;
                destination.expectedGPUInputPacketCount =
                    source.expectedGPUInputPacketCount;
                destination.observedGPUInputPacketCount =
                    source.observedGPUInputPacketCount;
                destination.expectedDirectVisiblePacketCount =
                    source.expectedDirectVisiblePacketCount;
                destination.observedGPUVisiblePacketCount =
                    source.observedGPUVisiblePacketCount;
                destination.missingDirectVisiblePacketCount =
                    source.missingDirectVisiblePacketCount;
                destination.gpuOnlyVisiblePacketCount =
                    source.gpuOnlyVisiblePacketCount;
                destination.directInputPacketCount = source.directInputPacketCount;
                destination.skippedInputPacketCount =
                    source.skippedInputPacketCount;
                destination.expectedVisibleInstanceCount =
                    source.expectedVisibleInstanceCount;
                destination.observedVisibleInstanceCount =
                    source.observedVisibleInstanceCount;
                destination.expectedSubmittedDrawCount =
                    source.expectedSubmittedDrawCount;
                destination.observedSubmittedDrawCount =
                    source.observedSubmittedDrawCount;
                destination.firstMismatchActiveRow = source.firstMismatchActiveRow;
                destination.firstMismatchDrawGroup = source.firstMismatchDrawGroup;
                destination.firstMismatchResidentRow =
                    source.firstMismatchResidentRow;
                destination.expectedValue = source.expectedValue;
                destination.observedValue = source.observedValue;
                destination.expectedGPUInputIdentityHash =
                    source.expectedGPUInputIdentityHash;
                destination.observedGPUInputIdentityHash =
                    source.observedGPUInputIdentityHash;
                destination.planPacketIdentityHash =
                    source.planPacketIdentityHash;
                destination.expectedDirectVisibleIdentityHash =
                    source.expectedDirectVisibleIdentityHash;
                destination.observedGPUVisibleIdentityHash =
                    source.observedGPUVisibleIdentityHash;
                destination.expectedRasterPayloadHash =
                    source.expectedRasterPayloadHash;
                destination.observedRasterPayloadHash =
                    source.observedRasterPayloadHash;
                destination.expectedIndirectArgumentsHash =
                    source.expectedIndirectArgumentsHash;
                destination.observedIndirectArgumentsHash =
                    source.observedIndirectArgumentsHash;
                copyRasterTranscript(source.tierOneRasterTranscript,
                                     destination.tierOneRasterTranscript);
                copyRasterTranscript(
                    source.tierOneRasterTranscriptReference,
                    destination.tierOneRasterTranscriptReference);
                destination.tierOneRasterTranscriptCompared =
                    source.tierOneRasterTranscriptCompared;
                destination.tierOneRasterTranscriptMatched =
                    source.tierOneRasterTranscriptMatched;
                destination.firstRasterTranscriptMismatchEntry =
                    source.firstRasterTranscriptMismatchEntry;
                destination.expectedRasterTranscriptIdentityHash =
                    source.expectedRasterTranscriptIdentityHash;
                destination.observedRasterTranscriptIdentityHash =
                    source.observedRasterTranscriptIdentityHash;
                destination.expectedRasterTranscriptPayloadHash =
                    source.expectedRasterTranscriptPayloadHash;
                destination.observedRasterTranscriptPayloadHash =
                    source.observedRasterTranscriptPayloadHash;
                destination.cpuPayloadBytes = source.cpuPayloadBytes;
                destination.capturedTier = GetGPUDrivenTierName(source.capturedTier);
                destination.frameSequence = source.frameSequence;
                destination.recordEpoch = source.recordEpoch;
                destination.gpuSceneLeaseVersion = source.gpuSceneLeaseVersion;
                destination.candidateVersion = source.candidateVersion;
                destination.activeRowVersion = source.activeRowVersion;
                destination.completionValue = source.completionValue;
            };
            copyGPUSceneQualification(
                gpuDriven.gpuSceneDepthQualification,
                result.gpuSceneDepthQualification);
            copyGPUSceneQualification(
                gpuDriven.gpuSceneOpaqueQualification,
                result.gpuSceneOpaqueQualification);
            const auto copyDirectRasterReadbackQualification =
                [&copyRasterTranscript](
                    const DirectRasterReadbackQualificationDiagnostics& source,
                    SampleDirectRasterReadbackQualification& destination)
            {
                destination.requested = source.requested;
                destination.required = source.required;
                destination.readbackAllocated = source.readbackAllocated;
                destination.copyRecorded = source.copyRecorded;
                destination.submissionAccepted = source.submissionAccepted;
                destination.completionObserved = source.completionObserved;
                destination.compared = source.compared;
                destination.matched = source.matched;
                destination.identity = source.identity;
                destination.allDirectDrawsInstanced =
                    source.allDirectDrawsInstanced;
                destination.mismatch =
                    GetDirectRasterReadbackQualificationMismatchName(
                        source.mismatch);
                destination.frameSequence = source.frameSequence;
                destination.recordEpoch = source.recordEpoch;
                destination.sourceFrameSlot = source.sourceFrameSlot;
                destination.firstMismatchIndex = source.firstMismatchIndex;
                destination.firstMismatchRow = source.firstMismatchRow;
                destination.cpuPayloadBytes = source.cpuPayloadBytes;
                destination.completionValue = source.completionValue;
                copyRasterTranscript(source.expectedTranscript,
                                     destination.expectedTranscript);
                copyRasterTranscript(source.observedTranscript,
                                     destination.observedTranscript);
            };
            copyDirectRasterReadbackQualification(
                gpuDriven.directOpaqueRasterReadbackQualification,
                result.directOpaqueRasterReadbackQualification);
            result.gpuDrivenPolicyDecisionAvailable =
                gpuDriven.policyDecisionAvailable;
            result.gpuDrivenRequestedMode = GetRenderGPUDrivenModeName(
                gpuDriven.policyDecision.requestedMode);
            result.gpuDrivenPolicyReason = GetGPUDrivenPolicyReasonName(
                gpuDriven.policyDecision.reason);
            result.gpuDrivenQualification =
                GetGPUDrivenQualificationLevelName(
                    gpuDriven.policyDecision.qualificationLevel);
            result.gpuDrivenBackendQualified =
                gpuDriven.policyDecision.backendQualified;
            result.gpuDrivenCapabilitiesReady =
                gpuDriven.policyDecision.capabilitiesReady;
            result.gpuDrivenPipelineReady =
                gpuDriven.policyDecision.pipelineReady;
            result.gpuDrivenEnabled = gpuDriven.enabled;
            result.gpuDrivenGraphPassAdded = gpuDriven.graphPassAdded;
            result.gpuDrivenGraphPassRecorded = gpuDriven.graphPassRecorded;
            result.gpuDrivenExecutionRecorded =
                gpuDriven.gpuExecutionRecorded;
            result.gpuDrivenInstanceUploadBytes =
                gpuDriven.instanceUploadBytes;
            result.gpuDrivenCandidateUploadBytes =
                gpuDriven.gpuSceneCandidateUploadBytes;
            result.gpuDrivenActiveRowUploadBytes =
                gpuDriven.activeRowUploadBytes;
            result.gpuDrivenActiveRowCount = gpuDriven.activeRowCount;
            result.gpuDrivenActiveRowHighWatermark =
                gpuDriven.activeRowHighWatermark;
            result.gpuDrivenInstancePatchedRowCount =
                gpuDriven.instancePatchedRowCount;
            result.gpuDrivenCandidatePatchedRowCount =
                gpuDriven.gpuSceneCandidatePatchedRowCount;
            result.gpuDrivenActiveRowPatchedRowCount =
                gpuDriven.activeRowPatchedRowCount;
            result.gpuDrivenInstanceFullMaterializationCount =
                gpuDriven.instanceFullMaterializationCount;
            result.gpuDrivenCandidateFullMaterializationCount =
                gpuDriven.gpuSceneCandidateFullMaterializationCount;
            result.gpuDrivenActiveRowFullMaterializationCount =
                gpuDriven.activeRowFullMaterializationCount;
            result.gpuDrivenContinuityFullMaterializationCount =
                gpuDriven.continuityFullMaterializationCount;
            result.gpuDrivenCapacityFullMaterializationCount =
                gpuDriven.capacityFullMaterializationCount;
            result.directRasterInstanceUploadBytes =
                gpuDriven.directRasterInstanceUploadBytes;
            result.directRasterInstanceIndexUploadBytes =
                gpuDriven.directRasterInstanceIndexUploadBytes;
            result.gpuDrivenCanonicalInstanceUploadWork =
                CopyRenderUploadWorkDiagnostics(
                    gpuDriven.canonicalInstanceUploadWork);
            result.gpuDrivenCanonicalCandidateUploadWork =
                CopyRenderUploadWorkDiagnostics(
                    gpuDriven.canonicalCandidateUploadWork);
            result.gpuDrivenCanonicalActiveRowUploadWork =
                CopyRenderUploadWorkDiagnostics(
                    gpuDriven.canonicalActiveRowUploadWork);
            result.directRasterInstanceUploadWork =
                CopyRenderUploadWorkDiagnostics(
                    gpuDriven.directRasterInstanceUploadWork);
            result.directRasterIndexUploadWork =
                CopyRenderUploadWorkDiagnostics(
                    gpuDriven.directRasterIndexUploadWork);
            result.directRasterInstancePatchedRowCount =
                gpuDriven.directRasterInstancePatchedRowCount;
            result.directRasterIndexPatchedRowCount =
                gpuDriven.directRasterIndexPatchedRowCount;
            result.directRasterActiveInstanceCount =
                gpuDriven.directRasterActiveInstanceCount;
            result.directRasterActiveInstanceCapacity =
                gpuDriven.directRasterActiveInstanceCapacity;
            result.directRasterInstanceFullMaterializationCount =
                gpuDriven.directRasterInstanceFullMaterializationCount;
            result.directRasterIndexFullMaterializationCount =
                gpuDriven.directRasterIndexFullMaterializationCount;
            const RenderExtractionDiagnostics& extraction =
                diagnostics.extraction;
            result.extractionAvailable =
                extraction.complete &&
                extraction.code == RenderExtractionCode::Complete;
            result.extractionFullScanCount = extraction.fullScanCount;
            result.extractionChangeFeedChangeCount =
                extraction.changeFeedChangeCount;
            result.extractionActorRebuildCount =
                extraction.actorRebuildCount;
            result.extractionProxyVisitCount = extraction.proxyVisitCount;
            result.extractionComponentVisitCount =
                extraction.componentVisitCount;
            result.extractionFeatureProviderVisitCount =
                extraction.featureProviderVisitCount;
            result.extractionContinuityLost = extraction.continuityLost;
            result.gpuDrivenGraphInputDrawItemCount =
                gpuDriven.graphInputDrawItemCount;
            result.gpuDrivenVisibilityCandidateCount =
                gpuDriven.visibilityCandidateCount;
            result.gpuDrivenVisibleCullableDrawItemCount =
                gpuDriven.visibleCullableDrawItemCount;
            result.gpuDrivenCpuReferenceVisibleCount =
                gpuDriven.cpuReferenceVisibleCullableDrawItemCount;
            result.gpuDrivenCpuReferenceCulledCount =
                gpuDriven.cpuReferenceCulledDrawItemCount;
            result.gpuDrivenOpaqueIndirectRequested =
                gpuDriven.opaqueIndirectRequested;
            result.gpuDrivenOpaqueIndirectEligible =
                gpuDriven.opaqueIndirectEligible;
            result.gpuDrivenOpaqueIndirectSubmitted =
                gpuDriven.opaqueIndirectSubmitted;
            result.gpuDrivenOpaqueDirectDrawCount =
                gpuDriven.opaqueDirectDrawCount;
            result.gpuDrivenOpaqueIndirectBatchCount =
                gpuDriven.opaqueGpuDrivenIndirectBatchCount;
            result.gpuDrivenOpaqueSubmittedSourcePacketCount =
                gpuDriven.opaqueGpuDrivenSubmittedSourcePacketCount;
            result.gpuDrivenOpaqueIndirectDrawUpperBound =
                gpuDriven.opaqueGpuDrivenIndirectSubmittedDrawUpperBound;
            result.gpuDrivenOpaqueFallbackReason =
                GetGPUDrivenDrawFallbackReasonName(
                    gpuDriven.opaqueFallbackReason);
            copyRasterTranscript(gpuDriven.directOpaqueRasterTranscript,
                                 result.directOpaqueRasterTranscript);

            const RenderSceneWorkDiagnostics& sceneWork =
                diagnostics.sceneWork;
            result.sceneWorkAvailable = sceneWork.available;
            result.sceneFullRebuildCount = sceneWork.fullRebuildCount;
            result.sceneIncrementalUpdateCount =
                sceneWork.incrementalUpdateCount;
            result.sceneStaticReuseCount = sceneWork.staticReuseCount;
            result.sceneAppliedRevision = sceneWork.appliedSceneRevision;
            result.sceneLastRebuiltObjectCount =
                sceneWork.lastRebuiltObjectCount;
            result.sceneLastRemovedObjectCount =
                sceneWork.lastRemovedObjectCount;
            result.drawPacketResolveCount = sceneWork.drawPacketResolveCount;
            result.drawPacketHitCount = sceneWork.drawPacketHitCount;
            result.drawPacketMissCount = sceneWork.drawPacketMissCount;
            result.drawPacketDynamicBypassCount =
                sceneWork.drawPacketDynamicBypassCount;
            result.drawPacketBuildCount = sceneWork.drawPacketBuildCount;
            result.drawPacketEntryCreationCount =
                sceneWork.drawPacketEntryCreationCount;
            result.drawPacketInvalidationCount =
                sceneWork.drawPacketInvalidationCount;
            result.drawPacketObjectRevisionInvalidationCount =
                sceneWork.drawPacketObjectRevisionInvalidationCount;
            result.drawPacketClearCount = sceneWork.drawPacketClearCount;
            result.drawPacketEntryCount = sceneWork.drawPacketEntryCount;

            const GPUSceneDiagnostics& gpuScene = diagnostics.gpuScene;
            result.gpuSceneAvailable = gpuScene.available;
            result.gpuScenePublicationAttempted =
                gpuScene.publicationAttempted;
            result.gpuScenePublicationPublished =
                gpuScene.publicationPublished;
            result.gpuScenePublicationFailed = gpuScene.publicationFailed;
            result.gpuScenePublicationComplete =
                gpuScene.publicationComplete;
            result.gpuSceneAttemptedObjectCount =
                gpuScene.attemptedObjectCount;
            result.gpuScenePublishedObjectCount =
                gpuScene.publishedObjectCount;
            result.gpuSceneAddCount = gpuScene.addCount;
            result.gpuSceneUpdateCount = gpuScene.updateCount;
            result.gpuSceneRemoveCount = gpuScene.removeCount;
            result.gpuSceneNoOpCount = gpuScene.noOpCount;
            result.gpuSceneCommittedVersion = gpuScene.committedVersion;
            result.gpuSceneResidentVersion = gpuScene.residentVersion;
            result.gpuSceneCpuPayloadBytes = gpuScene.cpuPayloadBytes;
            result.gpuSceneCpuReservedBytes = gpuScene.cpuReservedBytes;
            result.gpuSceneAllocationBytes = gpuScene.gpuAllocationBytes;
            result.gpuSceneBudget = gpuScene.budget;
            result.gpuSceneFrameUploadBytes = gpuScene.frameUploadBytes;
            result.gpuSceneCumulativeUploadBytes =
                gpuScene.cumulativeUploadBytes;
            result.gpuSceneFrameUploadRangeCount =
                gpuScene.frameUploadRangeCount;
            result.gpuSceneCurrentBufferSetCount =
                gpuScene.currentBufferSetCount;
            result.gpuScenePendingBufferSetCount =
                gpuScene.pendingBufferSetCount;
            result.gpuSceneInFlightBufferSetCount =
                gpuScene.inFlightBufferSetCount;
            result.gpuSceneFullUpload = gpuScene.fullUpload;
            result.gpuSceneUploadWork = CopyRenderUploadWorkDiagnostics(
                gpuScene.uploadWork);
            for (uint32 tableIndex = 0;
                 tableIndex < GPU_SCENE_DIAGNOSTICS_TABLE_COUNT;
                 ++tableIndex)
            {
                result.gpuSceneTableUploadWork[tableIndex] =
                    CopyRenderUploadWorkDiagnostics(
                        gpuScene.tables[tableIndex].uploadWork);
            }

            const RenderPolicyFrameSummary& policy = diagnostics.policy;
            result.renderPolicyRequestAvailable = policy.requestAvailable;
            result.renderPolicyPlanAvailable = policy.planAvailable;
            result.renderPolicyReportAvailable = policy.reportAvailable;
            result.renderPolicyRequestFrameSequence = policy.request.frameSequence;
            result.renderPolicyPlanFrameSequence =
                policy.selectedPlan.frameSequence;
            result.renderPolicyReportFrameSequence =
                policy.executionReport.frameSequence;
            result.completedPresentedFrameSequence =
                engineDiagnostics.available
                    ? renderDiagnostics.lastPresentedFrameSequence
                    : 0;
            result.renderPolicyRequestedMode = GetRenderGPUDrivenModeName(
                policy.request.gpuDrivenMode);
            result.renderPolicyExecutionStatus = GetRenderExecutionStatusName(
                policy.executionReport.status);
            result.renderPolicySelectedTier = GetGPUDrivenTierName(
                policy.selectedPlan.viewPolicy.selectedTier);
            result.renderPolicyExecutedTier = GetGPUDrivenTierName(
                policy.executionReport.executedTier);
            result.renderPolicyTierFallbackReason =
                GetRenderPolicyReasonName(
                    policy.executionReport.tierFallbackReason);
            for (const RenderPassExecutionReport& pass :
                 policy.executionReport.passes)
            {
                if (pass.pass != RenderPassKind::Opaque)
                {
                    continue;
                }
                result.opaqueExecutionCompleted =
                    pass.status == RenderExecutionStatus::Completed;
                result.opaqueMaterialBindingsAvailable =
                    pass.materialBindingsAvailable;
                result.opaqueMaterialBindingCount =
                    pass.materialBindingCount;
                result.opaqueMaterialFallbackBindingCount =
                    pass.materialFallbackBindingCount;
                result.opaqueMaterialTextureFlags =
                    pass.materialTextureFlags;
                result.opaqueMaterialFallbackTextureFlags =
                    pass.materialFallbackTextureFlags;
                result.virtualGeometryBatchCount = pass.virtualGeometryBatchCount;
                result.virtualGeometryCommandCount = pass.virtualGeometryCommandCount;
                if (SampleVirtualGeometry::Matches(renderDiagnostics.lastCapture,
                        result.completedPresentedFrameSequence, renderDiagnostics.lastCapture.requestId,
                        pass.virtualGeometryBatchCount, pass.virtualGeometryCommandCount))
                    result.virtualGeometry = renderDiagnostics.lastCapture.virtualGeometry;
                const auto count = pass.GetCompleteDrawCount();
                result.opaqueExecutedDrawCountAvailable = count.has_value();
                result.opaqueExecutedDrawCount = count.value_or(0);
                break;
            }
            return result;
        }

        SamplePixelProbeReport MakeSamplePixelProbeReport(
            const RenderFrameCaptureResult& capture)
        {
            SamplePixelProbeReport result;
            const RenderFramePixelProbeResult& probe = capture.pixelProbe;
            result.complete = capture.HasMatchingCompletedPixelProbe();
            result.resultCode = static_cast<uint32>(probe.code);
            result.requestId = probe.requestId;
            result.frameSequence = probe.frameSequence;
            result.requiredSceneRevision = probe.requiredSceneRevision;
            result.runtimeSurfaceGeneration = probe.runtimeSurfaceGeneration;
            result.x = probe.x;
            result.y = probe.y;
            result.message = probe.message;
            if (result.complete)
            {
                result.preToneRGBA16FloatBits = probe.preToneRGBA16FloatBits;
                result.finalBGRA8Bits = probe.finalBGRA8Bits;
            }
            return result;
        }

        [[nodiscard]] std::string SceneGITransportFailure(const RenderDiffuseGIStats& gi)
        {
            // A failed readback stays bound to the first failing frame, even
            // while a later presentation is waiting for its own counters.
            if (gi.invalidSamples || gi.failureMask)
                return "Scene GI frame " + std::to_string(gi.frameSequence) +
                    ": invalid samples=" + std::to_string(gi.invalidSamples) +
                    ", failure mask=" + std::to_string(gi.failureMask);
            if (gi.sceneGI && gi.sceneGI->shadowTruncated)
                return "Scene GI frame " + std::to_string(gi.frameSequence) + ": shadow traversal was truncated";
            return {};
        }

        void AppendRuntimeReport(const RenderDiagnosticsSnapshot& diagnostics,
                                 SampleFeatureReporter& reporter)
        {
            const RenderFrameFeatureDiagnostics& features =
                diagnostics.frameFeatures;
            if (features.graphCompiled)
            {
                reporter.Enable("RenderGraph");
            }
            if (features.rendered)
            {
                reporter.Enable("SceneRendering");
            }
            if (features.skybox.enabled)
            {
                reporter.Enable("SkyboxPass");
            }
            if (features.textureIBLEnabled)
            {
                reporter.Enable("TextureIBL");
            }
            if (features.directionalShadow.samplingEnabled)
            {
                reporter.Enable("DirectionalShadow");
            }
            if (features.enabledPostProcessEffectCount > 0 &&
                features.postProcessGraphPassCount > 0)
            {
                reporter.Enable("PostProcessRenderGraph");
            }
            if (features.gpuDrivenCulling.opaqueIndirectSubmitted)
            {
                reporter.Enable("GPUDrivenIndirectSubmission");
            }
            if (features.gpuDrivenCulling.opaqueDirectDrawCount > 0)
            {
                reporter.Enable("DirectDrawSubmission");
            }
            for (const std::string& feature : features.unsupportedFeatures)
            {
                reporter.Unsupported(feature);
            }
            for (const std::string& reason : features.fallbackReasons)
            {
                reporter.Fallback(reason);
            }
        }
    } // namespace

    const char* GetSampleAssessmentProfileName(
        SampleAssessmentProfile profile) noexcept
    {
        switch (profile)
        {
        case SampleAssessmentProfile::Smoke:
            return "smoke";
        case SampleAssessmentProfile::Qualification:
            return "qualification";
        case SampleAssessmentProfile::Benchmark:
            return "benchmark";
        default:
            return "invalid";
        }
    }

    SampleReadinessWaitBudget ResolveSampleReadinessWaitBudget(
        const SampleRunnerCLIOptions& options,
        const SampleWorkloadProfile* workload) noexcept
    {
        SampleReadinessWaitBudget budget{
            options.readyTimeoutMs,
            options.readyMaxFrames,
        };
        if (!options.RequiresReadinessWait() || workload == nullptr)
        {
            return budget;
        }

        switch (workload->scale)
        {
        case SampleWorkloadScale::PullRequest:
            if (!options.readyTimeoutExplicit)
            {
                budget.timeoutMs = 120000u;
            }
            if (!options.readyMaxFramesExplicit)
            {
                budget.maximumFrames = 600u;
            }
            break;
        case SampleWorkloadScale::Nightly:
            if (!options.readyTimeoutExplicit)
            {
                budget.timeoutMs = 900000u;
            }
            if (!options.readyMaxFramesExplicit)
            {
                budget.maximumFrames = 2000u;
            }
            break;
        case SampleWorkloadScale::Qualification:
            if (!options.readyTimeoutExplicit)
            {
                budget.timeoutMs = 3600000u;
            }
            if (!options.readyMaxFramesExplicit)
            {
                budget.maximumFrames = 10000u;
            }
            break;
        default:
            break;
        }
        return budget;
    }

    bool SampleRunner::RequiresSceneGIWindowCompletion(
        const SampleRunnerCLIOptions& options) noexcept
    {
        // The first image copy waits for its source frame. Build that frame's
        // history under the same completion rule on Vulkan. Ordinary play,
        // single shots and all timing sessions keep asynchronous readback.
        return options.sceneGI.has_value() && options.common.backend == RHIBackendType::Vulkan &&
               options.captureWindow > 1 && options.common.smoke &&
               !options.common.screenshotPath.empty() && options.common.frames > 0 &&
               options.assessmentProfile == SampleAssessmentProfile::Smoke &&
               options.benchmarkFrameSeriesPath.empty() && !options.HasPerformanceSession();
    }

    bool SampleRunner::ValidateSceneGIFrame(
        const RenderDiagnosticsSnapshot& diagnostics, uint64 target,
        bool lit, uint32 samplingFlags, RenderSceneGISurfaceMode surfaceMode,
        RenderSceneGIRadianceMode radianceMode, RenderSceneGIAdaptiveMode adaptiveMode,
        SceneGIFrameCheck check, std::string& error)
    {
        const auto fail = [&](const char* reason)
        {
            error = "Scene GI frame " + std::to_string(target) + ": " + reason;
            return false;
        };
        using Sampling = RenderSceneGISamplingSettings;
        if (!Sampling::ValidCacheModes(samplingFlags, surfaceMode, radianceMode, adaptiveMode) || (samplingFlags && lit))
            return fail("invalid scene GI sampling request");
        const bool probes = (samplingFlags & Sampling::RVX_SHARE_RECEIVERS) != 0;
        const bool gather = (samplingFlags & Sampling::RVX_GATHER_PROBES) != 0;
        const auto& frame = diagnostics.frameFeatures;
        const auto& gi = frame.diffuseGI;
        if (auto failure = SceneGITransportFailure(gi); !failure.empty())
        {
            error = std::move(failure);
            return false;
        }
        const auto& receipt = frame.executionReceipt;
        if (!target || diagnostics.lastSubmittedFrameSequence != target ||
            diagnostics.lastPresentedFrameSequence != target || frame.frameSequence != target ||
            receipt.frameIdentity.frameSequence != target || !frame.available || !frame.diffuseGIRequested ||
            !receipt.available || !receipt.graphComposed || !receipt.executionSucceeded ||
            !receipt.presented || !receipt.succeeded || receipt.requestedRecipe != RenderPipelineRecipe::DeferredQuality ||
            receipt.resolvedRecipe != RenderPipelineRecipe::DeferredQuality ||
            receipt.quality != RenderQualityTier::High)
            return fail("missing exact High Deferred submission or presentation");
        const auto& post = receipt.postProcess;
        if (!post.taaExecuted || !post.historyCommitted || post.historyAbandoned || post.fallbackUsed ||
            !post.exposureStateContentHash || post.exposureStateContentHash != post.taaExposureStateHash ||
            post.exposureStateContentHash != post.toneMapExposureStateHash || !receipt.lighting.iblExecutionReady)
            return fail("missing TAA, exposure or environment evidence");
        bool found = false;
        for (const auto& feature : receipt.features)
        {
            const bool owner = feature.featureId == BuiltinRenderFeatureIds::DiffuseGI;
            if (owner)
            {
                if (found || feature.phase != RenderFeaturePhase::Lighting || feature.featureSchemaVersion != 1 ||
                    feature.requirement != RenderFeatureRequirement::Required || !feature.selected ||
                    feature.fallbackUsed || !feature.readiness.IsReadyToExecute() || !feature.readiness.executed ||
                    feature.contractCompletedWithoutGraphWork || !feature.diagnostic.empty() ||
                    !feature.readiness.diagnostic.empty() ||
                    feature.graphPassCount != feature.graphPassNames.size() ||
                    feature.executedGraphPassCount != feature.graphPassCount)
                    return fail("incomplete or duplicate diffuse GI owner");
                found = true;
            }
            const auto& names = feature.graphPassNames;
            if (std::count(names.begin(), names.end(), "DiffuseGIProbeSelection") != (owner && probes ? 1 : 0))
                return fail("missing, misplaced or duplicate probe selection");
            if (samplingFlags && !owner && std::any_of(names.begin(), names.end(),
                [](const auto& name) { return name.starts_with("DiffuseGI"); }))
                return fail("scene GI sampling work belongs to a different feature");
            if (owner && gather)
            {
                const auto& required = RVX_SAMPLE_SCENE_GI_GATHER_PASSES;
                if (!std::equal(required.begin(), required.end(), names.begin(), names.end()))
                    return fail("incorrect scene GI gather pass sequence");
            }
            else if (owner && samplingFlags)
            {
                static constexpr std::array tail{
                    "RayTracedDiffuseGI", "DiffuseGISpatial1", "DiffuseGISpatial2",
                    "DiffuseGITemporalResolve", "DiffuseGIReplacement", "DiffuseGIDiagnosticReadback"};
                const size_t prefix = probes ? 2u : 1u;
                if (names.size() != prefix + tail.size() || names[0] != "DiffuseGICounterClear" ||
                    (probes && names[1] != "DiffuseGIProbeSelection") ||
                    !std::equal(tail.begin(), tail.end(), names.begin() + prefix))
                    return fail("incorrect scene GI sampling pass sequence");
            }
            else if (std::any_of(names.begin(), names.end(), [](const auto& name)
                { return name == "DiffuseGIProbePlan8" || name == "DiffuseGIProbeGather8"; }))
                return fail("unexpected scene GI gather work");
            for (const auto* name : {"RayTracedDiffuseGI", "DiffuseGITemporalResolve", "DiffuseGIReplacement"})
            {
                if (std::count(names.begin(), names.end(), name) != (owner ? 1 : 0))
                    return fail("missing, misplaced or duplicate transport passes");
            }
            if (lit && std::any_of(names.begin(), names.end(),
                                   [](const auto& name) { return name.starts_with("SSR"); }))
                return fail("lit reflections cannot share SSR");
        }
        if (!found)
            return fail("no diffuse GI execution receipt");
        const bool modeRequested = surfaceMode != RenderSceneGISurfaceMode::Disabled ||
                                   radianceMode != RenderSceneGIRadianceMode::Disabled ||
                                   adaptiveMode != RenderSceneGIAdaptiveMode::Disabled;
        const bool history = check == SceneGIFrameCheck::WindowHistory;
        if (history)
        {
            if (diagnostics.lifecycle != RenderLifecycleState::Running ||
                (diagnostics.lastFailure.available &&
                 diagnostics.lastFailure.runtime.resultClass >= RenderResultClass::FrameFatal) ||
                gi.frameSequence > target)
                return fail("lost the pending GI history frame");
            if (!gi.completed || gi.frameSequence != target)
                return true; // Exact presentation, still waiting for its counters.
            // An alpha-tested view can legitimately have no receiver. The
            // renderer discards its guide. Do not count it as a captured image.
            if (!gi.sceneGI && !gi.rays && !gi.hits && !gi.transmissionSegments &&
                !gi.reflectedRays && !gi.pointBounce && !gi.pointLightsEnabled &&
                !gi.pointLightCount && !gi.pointLightRays && !gi.pointLightVisible && !gi.pointLightTruncated)
                return (gi.historyCommitted && gi.historyFrameSequence == target) ||
                    fail("empty GI history frame was not committed");
        }
        if (check == SceneGIFrameCheck::Presentation && !(modeRequested && gi.completed && gi.frameSequence == target))
            return true;

        if (!gi.completed || gi.frameSequence != target || !gi.sceneGI ||
            !gi.historyCommitted || gi.historyFrameSequence != target ||
            gi.hits > gi.rays || gi.transmissionSegments > gi.hits ||
            gi.reflectedRays > gi.rays || (!lit && gi.reflectedRays) ||
            (lit && !history && !gi.reflectedRays))
            return fail("missing or invalid completed transport, reflection or history evidence");
        const auto& scene = *gi.sceneGI;
        if (!MatchesSampleSceneGISampling(scene, samplingFlags, diagnostics.surfaceWidth, diagnostics.surfaceHeight,
                                          surfaceMode, target, radianceMode, adaptiveMode,
                                          HasSampleSceneGIAdaptiveHistory(gi.historySampled, post)) ||
            (samplingFlags && !HasSampleSceneGISamplingBudget(scene, gi.rays, gi.hits, gi.transmissionSegments)))
            return fail("missing or mismatched scene GI sampling evidence");
        const uint64 directions = scene.sampling ? scene.sampling->DirectionCount() : scene.receivers;
        const uint64 reused = scene.sampling && scene.sampling->screen ? scene.sampling->screen->reused : 0u;
        const uint64 logicalRays = uint64{gi.rays} + reused;
        const uint64 logicalHits = uint64{gi.hits} + reused;
        const auto& lights = receipt.lighting;
        if (!scene.lightContentKey || !scene.receivers || !scene.materials || !scene.indexBuffers ||
            directions > logicalRays - gi.reflectedRays ||
            uint64{scene.lightEvaluations} + gi.transmissionSegments > logicalHits ||
            scene.pointCount > 256 || scene.spotCount > 128 ||
            scene.litReflections != lit || scene.shadowVisible > scene.shadowRays ||
            uint64{scene.shadowVisible} + scene.shadowTruncated > scene.lightEvaluations ||
            uint64{gi.hits} + scene.shadowVisible > gi.rays ||
            uint64{scene.lightEvaluations} + scene.shadowRays > logicalHits + scene.shadowVisible ||
            directions + scene.shadowRays > logicalRays ||
            scene.directionalCount != (lights.primaryDirectionalLightId ? 1u : 0u) ||
            scene.pointCount != lights.pointLightAdmittedCount || scene.spotCount != lights.spotLightAdmittedCount ||
            lights.pointLightOverflowCount || lights.spotLightOverflowCount ||
            (!(scene.directionalCount || scene.pointCount || scene.spotCount) &&
             (scene.lightEvaluations || scene.shadowRays)))
            return fail("scene tables or traced lights disagree with the presented lighting plan");
        return true;
    }

    bool ParseSampleRunnerCLI(int argc,
                              const char* const* argv,
                              SampleRunnerCLIOptions& options,
                              std::string* outError)
    {
        bool validationExplicit = false;
        bool validationDisabled = false;
        bool pointCone = false;
        bool repeatedRoomGI = false;
        bool roomGIViewExplicit = false;
        bool sceneGISamplesExplicit = false;
        bool sceneGIProbesExplicit = false;
        bool sceneGIMaskAuditExplicit = false;
        bool repeatedRoomGIView = false;
        bool instancingExplicit = false;
        bool framesExplicit = false;
        bool qualificationArgument = false;
        bool roomOverride = false;
        std::vector<const char*> commonArguments;
        commonArguments.reserve(static_cast<size_t>(std::max(argc, 1)));
        commonArguments.push_back(argc > 0 && argv[0] ? argv[0]
                                                        : "RenderVerseSamples");

        for (int i = 1; i < argc; ++i)
        {
            const std::string_view argument = argv[i] ? argv[i] : "";
            if (argument == "--list")
            {
                options.listSamples = true;
                continue;
            }
            validationExplicit |= argument == "--validation";
            validationDisabled |= argument == "--no-validation";
            framesExplicit |= argument == "--frames";
            roomOverride |= argument.starts_with("--room-");
            qualificationArgument |= argument.starts_with("--lifetime-") ||
                argument.starts_with("--qualification-");
            if (argument == "--wait-ready")
            {
                options.waitReady = true;
                continue;
            }
            if (argument == "--scene-gi-graphics-only")
            {
                if (options.sceneGIGraphicsOnly)
                {
                    SetError(outError, "Select --scene-gi-graphics-only only once");
                    return false;
                }
                options.sceneGIGraphicsOnly = true;
                continue;
            }
            if (argument == "--scene-gi-probes" || argument == "--scene-gi-mask-audit" ||
                argument == "--scene-gi-gather")
            {
                auto& sampling = options.sceneGISampling;
                bool& enabled = argument == "--scene-gi-probes" ? sampling.shareReceivers :
                                argument == "--scene-gi-gather" ? sampling.gatherProbes : sampling.auditMasks;
                if (enabled)
                {
                    SetError(outError, "Repeated Scene GI sampling option: " + std::string(argument));
                    return false;
                }
                enabled = true;
                sceneGIProbesExplicit |= argument == "--scene-gi-probes";
                sceneGIMaskAuditExplicit |= argument == "--scene-gi-mask-audit";
                continue;
            }
            if (argument == "--deterministic-orbit")
            {
                options.deterministicCameraOrbit = true;
                continue;
            }
            if (argument == "--runtime-only-composition")
            {
                options.runtimeOnlyComposition = true;
                continue;
            }
            if (argument == "--quality")
            {
                options.qualityExplicit = true;
            }
            if (argument == "--internal-mixed-world")
            {
                if (options.internalMixedWorld)
                {
                    SetError(outError, "Select --internal-mixed-world only once");
                    return false;
                }
                options.internalMixedWorld = true;
                continue;
            }
            if (argument == "--geometry-surfaces")
            {
                if (options.captureGeometrySurfaces)
                {
                    SetError(outError, "Select --geometry-surfaces only once");
                    return false;
                }
                options.captureGeometrySurfaces = true;
                continue;
            }
            if (argument == "--deferred-instancing")
            {
                if (options.deferredDirectInstancing)
                {
                    SetError(outError, "Select --deferred-instancing only once");
                    return false;
                }
                options.deferredDirectInstancing = true;
                continue;
            }
            if (argument == "--room-global-ibl")
            {
                if (options.roomGlobalIBL)
                {
                    SetError(outError, "Select --room-global-ibl only once");
                    return false;
                }
                options.roomGlobalIBL = true;
                continue;
            }
            if (argument == "--room-gi-point-cone")
            {
                if (pointCone)
                {
                    SetError(outError, "Select --room-gi-point-cone only once");
                    return false;
                }
                pointCone = true;
                continue;
            }
            if (argument == "--room-gi-layers")
            {
                if (options.roomGILayers)
                {
                    SetError(outError, "Select --room-gi-layers only once");
                    return false;
                }
                options.roomGILayers = true;
                continue;
            }
            if (argument == "--room-gi-ssr")
            {
                options.roomGISsr = true;
                continue;
            }
            repeatedRoomGI |= argument == "--room-gi" && options.roomGI;
            if (argument == "--room-gi")
            {
                options.roomGI = true;
                continue;
            }
            if (argument == "--showcase-tour")
            {
                options.showcaseTour = true;
                continue;
            }
            if (RequiresRunnerValue(argument))
            {
                if (i + 1 >= argc || !argv[i + 1])
                {
                    SetError(outError,
                             "Missing value for " + std::string(argument));
                    return false;
                }
                const char* value = argv[++i];
                if (argument == "--sample")
                {
                    options.sampleId = value;
                }
                else if (argument == "--asset")
                {
                    options.assetId = value;
                }
                else if (argument == "--model")
                {
                    options.modelPath = value;
                }
                else if (argument == "--environment")
                {
                    options.environmentId = value;
                }
                else if (argument == "--environment-file")
                {
                    options.environmentPath = value;
                }
                else if (argument == "--pipeline")
                {
                    if (!ParseSamplePipelineRecipe(value,
                                                   options.pipelineRecipe) ||
                        options.pipelineRecipe ==
                            SamplePipelineRecipe::Minimal ||
                        options.pipelineRecipe ==
                            SamplePipelineRecipe::Headless)
                    {
                        SetError(outError,
                                 "Invalid --pipeline value: " +
                                     std::string(value));
                        return false;
                    }
                    options.pipelineExplicit = true;
                }
                else if (argument == "--view")
                {
                    options.viewBookmarkId = value;
                    if (options.viewBookmarkId.empty())
                    {
                        SetError(outError, "--view must not be empty");
                        return false;
                    }
                    options.viewBookmarkExplicit = true;
                }
                else if (argument == "--showcase-profile")
                {
                    if (options.showcaseProfile != SampleShowcaseProfile::Legacy)
                    {
                        SetError(outError, "Select only one --showcase-profile");
                        return false;
                    }
                    if (std::string_view(value) == "realtime")
                    {
                        options.showcaseProfile = SampleShowcaseProfile::Realtime;
                    }
                    else if (std::string_view(value) == "cinematic")
                    {
                        options.showcaseProfile = SampleShowcaseProfile::Cinematic;
                    }
                    else
                    {
                        SetError(outError, "--showcase-profile requires realtime or cinematic");
                        return false;
                    }
                }
                else if (argument == "--room-exposure-ev100")
                {
                    const std::string_view text(value);
                    float32 exposure = 0.0f;
                    const auto parsed = std::from_chars(text.data(), text.data()+text.size(), exposure);
                    if (options.roomExposureEV100.has_value() || parsed.ec != std::errc{} ||
                        parsed.ptr != text.data()+text.size() || !std::isfinite(exposure) ||
                        exposure < -16.0f || exposure > 16.0f)
                    {
                        SetError(outError, "--room-exposure-ev100 requires one finite value in [-16,16]");
                        return false;
                    }
                    options.roomExposureEV100 = exposure;
                }
                else if (argument == "--scene-gi")
                {
                    if (options.sceneGI || (std::string_view(value) != "diffuse" && std::string_view(value) != "lit"))
                    {
                        SetError(outError, "--scene-gi accepts diffuse or lit once");
                        return false;
                    }
                    options.sceneGI = value;
                }
                else if (argument == "--scene-gi-adaptive")
                {
                    auto& selected = options.sceneGISampling.adaptiveMode;
                    const std::string_view mode = value;
                    if (selected != RenderSceneGIAdaptiveMode::Disabled || (mode != "observe" && mode != "reuse"))
                    {
                        SetError(outError, "--scene-gi-adaptive accepts observe or reuse once");
                        return false;
                    }
                    selected = mode == "observe" ? RenderSceneGIAdaptiveMode::Observe : RenderSceneGIAdaptiveMode::Reuse;
                }
                else if (argument == "--scene-gi-surface" || argument == "--scene-gi-radiance")
                {
                    using Mode = RenderSceneGICacheMode;
                    auto& selected = argument == "--scene-gi-surface" ? options.sceneGISampling.surfaceMode
                                                                     : options.sceneGISampling.radianceMode;
                    const std::string_view mode = value;
                    if (selected != Mode::Disabled)
                    {
                        SetError(outError, std::string(argument) + " may be specified only once");
                        return false;
                    }
                    if (mode == "source") selected = Mode::Source;
                    else if (mode == "fill") selected = Mode::Fill;
                    else if (mode == "verify") selected = Mode::Verify;
                    else if (mode == "reuse") selected = Mode::Reuse;
                    else
                    {
                        SetError(outError, std::string(argument) + " accepts source, fill, verify or reuse");
                        return false;
                    }
                }
                else if (argument == "--scene-gi-screen")
                {
                    auto& sampling = options.sceneGISampling;
                    const std::string_view mode = value;
                    if (sampling.screenTrace || (mode != "trace" && mode != "verify"))
                    {
                        SetError(outError, "--scene-gi-screen accepts trace or verify once");
                        return false;
                    }
                    sampling.screenTrace = true;
                    sampling.verifyScreen = mode == "verify";
                }
                else if (argument == "--scene-gi-mask")
                {
                    auto& sampling = options.sceneGISampling;
                    const std::string_view mode = value;
                    if (sampling.opacityOnly || (mode != "alpha" && mode != "compare") ||
                        (mode == "compare" && sampling.auditMasks))
                    {
                        SetError(outError, "--scene-gi-mask accepts alpha or compare once. Compare includes mask audit");
                        return false;
                    }
                    sampling.opacityOnly = true;
                    sampling.compareOpacity = mode == "compare";
                    sampling.auditMasks = sampling.auditMasks || sampling.compareOpacity;
                }
                else if (argument == "--scene-gi-samples")
                {
                    if (sceneGISamplesExplicit || !ParsePositiveRunnerUInt(value, options.sceneGISamples) ||
                        options.sceneGISamples > 8)
                    {
                        SetError(outError, "--scene-gi-samples accepts one integer in [1,8]");
                        return false;
                    }
                    sceneGISamplesExplicit = true;
                }
                else if (argument == "--room-gi-point")
                {
                    if (options.roomPointBounce)
                    {
                        SetError(outError, "Select --room-gi-point only once");
                        return false;
                    }
                    for (const auto& mode : RVX_ROOM_POINT_BOUNCE_MODES)
                    {
                        if (mode.name == value)
                            options.roomPointBounce = mode;
                    }
                    if (!options.roomPointBounce)
                    {
                        SetError(outError, "--room-gi-point requires off, 20, 40 or moved");
                        return false;
                    }
                }
                else if (argument == "--room-gi-lights")
                {
                    if (options.roomGILights)
                    {
                        SetError(outError, "Select --room-gi-lights only once");
                        return false;
                    }
                    const std::string_view mode(value);
                    if (mode != "off" && mode != "red" && mode != "blue" &&
                        mode != "both" && mode != "moved" && mode != "jump" && mode != "sweep" && mode != "settle")
                    {
                        SetError(outError, "--room-gi-lights requires off, red, blue, both, moved, jump, sweep or settle");
                        return false;
                    }
                    options.roomGILights = std::string(mode);
                }
                else if (argument == "--room-gi-samples")
                {
                    uint32 samples = 0;
                    if (options.roomGISamples || !ParsePositiveRunnerUInt(value, samples) ||
                        (samples != 1u && samples != 2u && samples != 4u))
                    {
                        SetError(outError, "--room-gi-samples accepts 1, 2 or 4 once");
                        return false;
                    }
                    options.roomGISamples = samples;
                }
                else if (argument == "--room-gi-seed")
                {
                    uint32 seed = 0;
                    if (options.roomGISeed.has_value() ||
                        !ParsePositiveRunnerUInt(value, seed))
                    {
                        SetError(outError, "--room-gi-seed requires one integer in [1,4294967295]");
                        return false;
                    }
                    options.roomGISeed = seed;
                }
                else if (argument == "--room-gi-view")
                {
                    repeatedRoomGIView |= roomGIViewExplicit;
                    roomGIViewExplicit = true;
                    const std::array<std::string_view,7> views{"beauty","raw","spatial","history","raster-diffuse","specular","residual"};
                    const auto it=std::find(views.begin(),views.end(),std::string_view(value));
                    if(it==views.end())
                    {
                        SetError(outError,"Unknown --room-gi-view");
                        return false;
                    }
                    options.roomGIView=static_cast<RenderDiffuseGIDiagnosticView>(it-views.begin());
                }
                else if (argument == "--fixed-delta")
                {
                    if (!ParsePositiveRunnerFloat64(
                            value, options.fixedDeltaSeconds))
                    {
                        SetError(outError,
                                 "Invalid --fixed-delta value: " +
                                     std::string(value));
                        return false;
                    }
                    options.fixedDeltaExplicit = true;
                }
                else if (argument == "--medium-study")
                {
                    const std::string_view selected(value);
                    if (options.mediumStudy || (selected != "off" && selected != "unshadowed" &&
                        selected != "sun" && selected != "local" && selected != "both"))
                    {
                        SetError(outError, "Select one --medium-study off, unshadowed, sun, local or both");
                        return false;
                    }
                    options.mediumStudy = value;
                }
                else if (argument == "--display-study")
                {
                    if (options.displayStudy || !SampleDisplayStudy::IsMode(value))
                    {
                        SetError(outError, "Select --display-study exactly once with a supported response");
                        return false;
                    }
                    options.displayStudy = value;
                }
                else if (argument == "--local-shadow-study")
                {
                    const std::string_view selected(value);
                    if (options.localShadowStudy != RenderLocalShadowStudy::Disabled ||
                        (selected != "full" && selected != "demand" && selected != "cache"))
                    {
                        SetError(outError, "Select one --local-shadow-study full, demand or cache");
                        return false;
                    }
                    options.localShadowStudy = selected == "full" ? RenderLocalShadowStudy::FullCapacity :
                        selected == "demand" ? RenderLocalShadowStudy::OnDemand : RenderLocalShadowStudy::ReuseStatic;
                }
                else if (argument == "--virtual-geometry")
                {
                    if (!options.virtualGeometryDescriptor.empty() || std::string_view(value).empty() ||
                        std::string_view(value).starts_with("--"))
                    {
                        SetError(outError, "--virtual-geometry requires a single descriptor file");
                        return false;
                    }
                    options.virtualGeometryDescriptor = std::filesystem::path(value);
                }
                else if (argument == "--render-budget-mib")
                {
                    uint32 size = 0;
                    if (options.renderBudgetMiB || !ParsePositiveRunnerUInt(value, size))
                    {
                        SetError(outError, "--render-budget-mib requires one positive integer");
                        return false;
                    }
                    options.renderBudgetMiB = size;
                }
                else if (argument == "--capture-window")
                {
                    if (options.captureWindow != 1 ||
                        !ParsePositiveRunnerUInt(value, options.captureWindow) ||
                        options.captureWindow < 2 || options.captureWindow > 32)
                    {
                        SetError(outError, "--capture-window requires one integer in [2,32]");
                        return false;
                    }
                }
                else if (argument == "--capture-tick")
                {
                    if (!ParsePositiveRunnerUInt64(value,
                                                   options.captureTick) ||
                        options.captureTick > 1000000u)
                    {
                        SetError(outError,
                                 "Invalid --capture-tick value: " +
                                     std::string(value));
                        return false;
                    }
                    options.captureTickExplicit = true;
                }
                else if (argument == "--showcase-gpu-pass-report")
                {
                    if (!options.showcaseGpuPassReportPath.empty() || *value == '\0')
                    {
                        SetError(outError, "--showcase-gpu-pass-report requires a single output path");
                        return false;
                    }
                    options.showcaseGpuPassReportPath = value;
                }
                else if (argument == "--benchmark-frame-series")
                {
                    options.benchmarkFrameSeriesPath = value;
                    if (options.benchmarkFrameSeriesPath.empty())
                    {
                        SetError(outError, "--benchmark-frame-series requires an output path");
                        return false;
                    }
                }
                else if (argument == "--qualification-bundle")
                {
                    options.qualificationBundlePath = value;
                    if (options.qualificationBundlePath.empty())
                    {
                        SetError(outError,
                                 "--qualification-bundle must not be empty");
                        return false;
                    }
                }
                else if (argument == "--qualification-series")
                {
                    options.qualificationSeriesPath = value;
                    if (options.qualificationSeriesPath.empty())
                    {
                        SetError(outError,
                                 "--qualification-series must not be empty");
                        return false;
                    }
                }
                else if (argument == "--qualification-performance")
                {
                    options.qualificationPerformancePath = value;
                    if (options.qualificationPerformancePath.empty())
                    {
                        SetError(outError,
                                 "--qualification-performance must not be empty");
                        return false;
                    }
                }
                else if (argument == "--qualification-performance-baseline")
                {
                    options.qualificationPerformanceBaselineIdentity = value;
                    if (options.qualificationPerformanceBaselineIdentity.empty())
                    {
                        SetError(outError,
                                 "--qualification-performance-baseline must not be empty");
                        return false;
                    }
                }
                else if (argument == "--render-path")
                {
                    if (!ParseRunnerRenderPath(value, options.renderPath))
                    {
                        SetError(outError,
                                 "Invalid --render-path value: " +
                                     std::string(value));
                        return false;
                    }
                    options.renderPathExplicit = true;
                }
                else if (argument == "--workload-scale")
                {
                    if (!ParseSampleWorkloadScale(value,
                                                  options.workloadScale))
                    {
                        SetError(outError,
                                 "Invalid --workload-scale value: " +
                                     std::string(value));
                        return false;
                    }
                    options.workloadScaleExplicit = true;
                }
                else if (argument == "--instancing")
                {
                    instancingExplicit = true;
                    if (!ParseRunnerInstancingMode(value,
                                                   options.instancingMode))
                    {
                        SetError(outError,
                                 "Invalid --instancing value: " +
                                     std::string(value));
                        return false;
                    }
                }
                else if (argument == "--catalog")
                {
                    options.catalogPath = value;
                }
                else if (argument == "--cooked-shader-root")
                {
                    options.cookedShaderRoot = value;
                }
                else if (argument == "--ready-timeout-ms")
                {
                    if (!ParsePositiveRunnerUInt(value,
                                                 options.readyTimeoutMs) ||
                        options.readyTimeoutMs > 3600000u)
                    {
                        SetError(outError,
                                 "Invalid --ready-timeout-ms value: " +
                                     std::string(value));
                        return false;
                    }
                    options.readyTimeoutExplicit = true;
                }
                else if (argument == "--ready-max-frames")
                {
                    if (!ParsePositiveRunnerUInt(value,
                                                 options.readyMaxFrames) ||
                        options.readyMaxFrames > 10000u)
                    {
                        SetError(outError,
                                 "Invalid --ready-max-frames value: " +
                                     std::string(value));
                        return false;
                    }
                    options.readyMaxFramesExplicit = true;
                }
                else if (argument == "--startup-report")
                {
                    options.startupReportPath = value;
                }
                else if (argument == "--lifetime-report")
                {
                    options.lifetimeReportPath = value;
                }
                else if (argument == "--assessment-report")
                {
                    options.assessmentReportPath = value;
                }
                else if (argument == "--assessment-profile")
                {
                    if (!ParseAssessmentProfile(value,
                                                options.assessmentProfile))
                    {
                        SetError(outError,
                                 "Invalid --assessment-profile value: " +
                                     std::string(value));
                        return false;
                    }
                }
                else if (argument == "--assessment-baseline")
                {
                    options.assessmentBaselinePath = value;
                }
                else if (argument == "--lifetime-warmup-frames")
                {
                    if (!ParsePositiveRunnerUInt(
                            value,
                            options.lifetimeConfig.warmupFrames) ||
                        options.lifetimeConfig.warmupFrames > 1000000u)
                    {
                        SetError(outError,
                                 "Invalid --lifetime-warmup-frames value: " +
                                     std::string(value));
                        return false;
                    }
                }
                else if (argument == "--lifetime-observation-frames")
                {
                    if (!ParsePositiveRunnerUInt(
                            value,
                            options.lifetimeConfig.observationFrames) ||
                        options.lifetimeConfig.observationFrames > 1000000u)
                    {
                        SetError(outError,
                                 "Invalid --lifetime-observation-frames value: " +
                                     std::string(value));
                        return false;
                    }
                }
                else if (argument == "--lifetime-min-duration-ms")
                {
                    if (!ParsePositiveRunnerUInt(
                            value,
                            options.lifetimeConfig.minimumDurationMs) ||
                        options.lifetimeConfig.minimumDurationMs > 86400000u)
                    {
                        SetError(outError,
                                 "Invalid --lifetime-min-duration-ms value: " +
                                     std::string(value));
                        return false;
                    }
                }
                else if (argument == "--lifetime-resize-interval")
                {
                    if (!ParsePositiveRunnerUInt(
                            value,
                            options.lifetimeConfig.resizeIntervalFrames) ||
                        options.lifetimeConfig.resizeIntervalFrames > 1000000u)
                    {
                        SetError(outError,
                                 "Invalid --lifetime-resize-interval value: " +
                                     std::string(value));
                        return false;
                    }
                }
                else if (argument == "--lifetime-resize-settle-frames")
                {
                    if (!ParsePositiveRunnerUInt(
                            value,
                            options.lifetimeConfig.resizeSettleFrames) ||
                        options.lifetimeConfig.resizeSettleFrames > 10000u)
                    {
                        SetError(outError,
                                 "Invalid --lifetime-resize-settle-frames value: " +
                                     std::string(value));
                        return false;
                    }
                }
                else
                {
                    options.assetRoot = value;
                }
                continue;
            }
            commonArguments.push_back(argv[i]);
        }

        if (!ParseSampleCLI(static_cast<int>(commonArguments.size()),
                            commonArguments.data(),
                            options.common,
                            outError))
        {
            return false;
        }
        if (!ParseSampleQualityTier(options.common.quality,
                                    options.qualityTier))
        {
            SetError(outError,
                     "Invalid --quality value: " + options.common.quality);
            return false;
        }
        if (pointCone)
        {
            if (!options.roomPointBounce)
            {
                SetError(outError, "--room-gi-point-cone requires --room-gi-point");
                return false;
            }
            options.roomPointBounce->sampleLightCone = true;
        }
        // Check explicit intent before Cinematic supplies GI, seed and EV defaults
        // and before the exposure readback implicitly enables the readiness wait.
        if (options.roomPointBounce)
        {
            const auto& common = options.common;
            if (options.sampleId != "authored-living-room" || !options.runtimeOnlyComposition ||
                options.showcaseProfile != SampleShowcaseProfile::Cinematic ||
                !options.pipelineExplicit || options.pipelineRecipe != SamplePipelineRecipe::DeferredQuality ||
                !options.qualityExplicit || options.qualityTier != SampleQualityTier::High ||
                !options.renderPathExplicit || options.renderPath != SampleRenderPath::Direct ||
                !options.viewBookmarkExplicit || options.viewBookmarkId != "hero" ||
                common.backend != RHIBackendType::DX12 || common.width != 2560 || common.height != 1440 ||
                !common.smoke || !options.waitReady || !framesExplicit || common.frames != 120 ||
                !options.captureTickExplicit || options.captureTick != 120 || options.captureWindow != 1 ||
                common.screenshotPath.empty() || common.reportPath.empty() || !common.diagnostics ||
                !validationExplicit || validationDisabled || !common.enableValidation ||
                !options.roomGI || repeatedRoomGI || !roomGIViewExplicit || repeatedRoomGIView ||
                options.roomGIView != RenderDiffuseGIDiagnosticView::RawDiffuse ||
                !options.roomGISeed || options.roomExposureEV100 != 1.0f ||
                options.roomGISsr || options.roomGlobalIBL || options.showcaseTour ||
                options.deterministicCameraOrbit || options.deferredDirectInstancing || instancingExplicit ||
                !common.exposureQualificationProbeEnabled || common.pixelProbeEnabled ||
                common.gpuSceneCullingQualificationEnabled || common.directOpaqueRasterReadbackQualificationEnabled ||
                common.ambientOcclusionQualificationProbeEnabled || common.hiZReflectionQualificationProbeEnabled ||
                common.toonOutlineQualificationProbeEnabled || common.translucencyQualificationProbeEnabled ||
                qualificationArgument || options.HasPerformanceSession() || options.HasFrameworkAssessment() ||
                options.assessmentProfile != SampleAssessmentProfile::Smoke || !options.benchmarkFrameSeriesPath.empty() ||
                !options.assetId.empty() || !options.modelPath.empty() ||
                !options.environmentId.empty() || !options.environmentPath.empty())
            {
                SetError(outError, "--room-gi-point requires the static cooked DX12 Cinematic hero room, "
                    "Deferred High Direct 2560x1440 tick 120, explicit raw GI, seed, EV100 1 and "
                    "only the exposure probe with validation, diagnostics, screenshot and report");
                return false;
            }
        }
        if (options.roomGISamples && !options.roomGILayers)
        {
            SetError(outError, "--room-gi-samples requires --room-gi-layers");
            return false;
        }
        if (options.roomGILayers &&
            (!options.roomGILights || options.roomPointBounce ||
             (options.roomGIView != RenderDiffuseGIDiagnosticView::Beauty &&
              options.roomGIView != RenderDiffuseGIDiagnosticView::TemporalDiffuse)))
        {
            SetError(outError, "--room-gi-layers requires --room-gi-lights and explicit beauty or history GI");
            return false;
        }
        if (options.roomGILights)
        {
            const auto& common = options.common;
            // Timing and image qualification are disjoint. The timed pair
            // uses a stationary two-light scene with no image readbacks.
            const bool timedPair =
                *options.roomGILights == "both" &&
                options.roomGIView == RenderDiffuseGIDiagnosticView::TemporalDiffuse &&
                options.assessmentProfile == SampleAssessmentProfile::Benchmark &&
                options.HasFrameworkAssessment() && !options.benchmarkFrameSeriesPath.empty() &&
                common.frames == 180 && !options.captureTickExplicit && options.captureWindow == 1 &&
                common.screenshotPath.empty() && !common.diagnostics &&
                !common.exposureQualificationProbeEnabled &&
                validationDisabled && !validationExplicit && !common.enableValidation;
            const bool capture =
                options.assessmentProfile == SampleAssessmentProfile::Smoke &&
                !options.HasFrameworkAssessment() && options.benchmarkFrameSeriesPath.empty() &&
                common.frames == 120 && options.captureTickExplicit && options.captureTick == 120 &&
                options.captureWindow == 1 && !common.screenshotPath.empty() && common.diagnostics &&
                common.exposureQualificationProbeEnabled &&
                validationExplicit && !validationDisabled && common.enableValidation;
            const bool supportedView =
                options.roomGIView == RenderDiffuseGIDiagnosticView::TemporalDiffuse ||
                (options.roomGILayers
                    ? options.roomGIView == RenderDiffuseGIDiagnosticView::Beauty
                    : (options.roomGIView == RenderDiffuseGIDiagnosticView::RawDiffuse ||
                       options.roomGIView == RenderDiffuseGIDiagnosticView::SpatialDiffuse));
            const bool layeredBeauty = capture && options.roomGILayers &&
                options.roomGIView == RenderDiffuseGIDiagnosticView::Beauty;
            if (options.sampleId != "authored-living-room" || !options.runtimeOnlyComposition ||
                options.showcaseProfile != SampleShowcaseProfile::Cinematic ||
                !options.pipelineExplicit || options.pipelineRecipe != SamplePipelineRecipe::DeferredQuality ||
                !options.qualityExplicit || options.qualityTier != SampleQualityTier::High ||
                !options.renderPathExplicit || options.renderPath != SampleRenderPath::Direct ||
                !options.viewBookmarkExplicit || options.viewBookmarkId != "hero" ||
                (common.backend != RHIBackendType::DX12 && common.backend != RHIBackendType::Vulkan) ||
                common.width != 2560 || common.height != 1440 ||
                !common.smoke || !options.waitReady || !framesExplicit || (!timedPair && !capture) ||
                !options.fixedDeltaExplicit || std::abs(options.fixedDeltaSeconds - 1.0 / 60.0) > 1.0e-12 ||
                common.reportPath.empty() ||
                !options.roomGI || repeatedRoomGI || !roomGIViewExplicit || repeatedRoomGIView ||
                !supportedView || !options.roomGISeed || options.roomExposureEV100 != 1.0f ||
                options.roomPointBounce || (options.roomGISsr && !layeredBeauty) ||
                options.roomGlobalIBL || options.showcaseTour ||
                options.deterministicCameraOrbit || options.deferredDirectInstancing || instancingExplicit ||
                common.pixelProbeEnabled ||
                common.gpuSceneCullingQualificationEnabled || common.directOpaqueRasterReadbackQualificationEnabled ||
                common.ambientOcclusionQualificationProbeEnabled || common.hiZReflectionQualificationProbeEnabled ||
                common.toonOutlineQualificationProbeEnabled || common.translucencyQualificationProbeEnabled ||
                qualificationArgument || options.HasPerformanceSession() ||
                !options.assetId.empty() || !options.modelPath.empty() ||
                !options.environmentId.empty() || !options.environmentPath.empty())
            {
                SetError(outError, options.roomGILayers
                    ? "--room-gi-layers requires the fixed cooked Cinematic hero with DX12 or Vulkan, Deferred High Direct "
                      "2560x1440 at tick 120 and 60 Hz, explicit beauty/history GI, seed, EV100 1, validation, "
                      "diagnostics, exposure probe, screenshot and report, or the static 180-frame two-light history benchmark"
                    : "--room-gi-lights requires the fixed cooked Cinematic hero room on DX12 or Vulkan, "
                      "Deferred High Direct 2560x1440 at tick 120 and 60 Hz, explicit raw/spatial/history GI, "
                      "seed, EV100 1, validation, diagnostics, exposure probe, screenshot and report, "
                      "or the static 180-frame two-light history benchmark");
                return false;
            }
        }
        if (options.sceneGIGraphicsOnly &&
            (!sceneGIProbesExplicit || !sceneGIMaskAuditExplicit || options.sceneGISampling.compareOpacity ||
             options.common.screenshotPath.empty() || options.common.pixelProbeEnabled ||
             options.HasPerformanceSession() || options.HasFrameworkAssessment() ||
             options.assessmentProfile != SampleAssessmentProfile::Smoke ||
             !options.benchmarkFrameSeriesPath.empty() || !options.startupReportPath.empty()))
        {
            SetError(outError, "--scene-gi-graphics-only requires --scene-gi-probes, --scene-gi-mask-audit "
                               "and a color screenshot without compare, pixel probes or timing reports");
            return false;
        }
        if (options.common.showHelp || options.listSamples)
        {
            return true;
        }
        if (options.sampleId.empty())
        {
            SetError(outError, "--sample must not be empty");
            return false;
        }
        if (sceneGISamplesExplicit && !options.sceneGI)
        {
            SetError(outError, "--scene-gi-samples requires --scene-gi");
            return false;
        }
        if (options.sceneGISampling.Flags())
        {
            if (options.sceneGI != "diffuse" || options.sceneGISamples != 1 ||
                options.showcaseProfile != SampleShowcaseProfile::Realtime ||
                options.roomGIView != RenderDiffuseGIDiagnosticView::Beauty)
            {
                SetError(outError, "Scene GI sampling options require --scene-gi diffuse at 1 spp with the realtime beauty profile");
                return false;
            }
            if (options.sceneGISampling.auditMasks &&
                (options.common.screenshotPath.empty() || options.assessmentProfile != SampleAssessmentProfile::Smoke ||
                 !options.benchmarkFrameSeriesPath.empty()))
            {
                SetError(outError, "Scene GI mask audit and compare require a screenshot and exclude benchmarks");
                return false;
            }
            const bool radiance = options.sceneGISampling.radianceMode != RenderSceneGIRadianceMode::Disabled;
            const bool adaptive = options.sceneGISampling.adaptiveMode != RenderSceneGIAdaptiveMode::Disabled;
            if (adaptive && (!options.sceneGISampling.HasValidCacheModes() ||
                             options.common.width != 2560u || options.common.height != 1440u))
            {
                SetError(outError, "--scene-gi-adaptive requires 2560x1440 and --scene-gi-gather with optional "
                                   "alpha mask only, without caches, screen tracing or mask audit");
                return false;
            }
            if ((radiance || options.sceneGISampling.surfaceMode != RenderSceneGISurfaceMode::Disabled) &&
                !options.sceneGISampling.HasValidCacheModes())
            {
                SetError(outError, radiance
                    ? "--scene-gi-radiance requires --scene-gi-gather with optional alpha mask only and excludes --scene-gi-surface"
                    : "--scene-gi-surface requires --scene-gi-gather with optional alpha mask only");
                return false;
            }
            if (radiance && (options.common.width != 2560u || options.common.height != 1440u))
            {
                SetError(outError, "--scene-gi-radiance requires 2560x1440");
                return false;
            }
            const bool observe = options.sceneGISampling.adaptiveMode == RenderSceneGIAdaptiveMode::Observe;
            if ((observe || options.sceneGISampling.CacheMode() == RenderSceneGICacheMode::Verify) &&
                ((options.common.screenshotPath.empty() && options.showcaseGpuPassReportPath.empty()) ||
                 options.HasFrameworkAssessment() || options.assessmentProfile != SampleAssessmentProfile::Smoke ||
                 !options.benchmarkFrameSeriesPath.empty() || !options.startupReportPath.empty()))
            {
                const char* option = observe ? "--scene-gi-adaptive observe" :
                    radiance ? "--scene-gi-radiance verify" : "--scene-gi-surface verify";
                SetError(outError, std::string(option) +
                    " requires a screenshot or a dedicated --showcase-gpu-pass-report without ordinary timings");
                return false;
            }
            if (options.sceneGISampling.gatherProbes &&
                (!RenderSceneGISamplingSettings::ValidFlags(options.sceneGISampling.Flags()) ||
                 !options.qualityExplicit || !options.pipelineExplicit || options.renderPath != SampleRenderPath::Direct ||
                 options.assessmentProfile == SampleAssessmentProfile::Qualification))
            {
                SetError(outError, "--scene-gi-gather requires explicit High Deferred Direct, supports only "
                                   "the optional alpha mask and excludes qualification");
                return false;
            }
            if (options.sceneGISampling.screenTrace)
            {
                if (!options.qualityExplicit || !options.pipelineExplicit ||
                    options.renderPath != SampleRenderPath::Direct ||
                    options.sceneGISampling.auditMasks || options.sceneGISampling.compareOpacity ||
                    options.assessmentProfile == SampleAssessmentProfile::Qualification)
                {
                    SetError(outError, "--scene-gi-screen requires explicit High Deferred Direct without "
                                       "mask audit, mask comparison or qualification");
                    return false;
                }
                if (options.sceneGISampling.verifyScreen &&
                    (options.common.screenshotPath.empty() || options.HasPerformanceSession() ||
                     options.HasFrameworkAssessment() || options.assessmentProfile != SampleAssessmentProfile::Smoke ||
                     !options.benchmarkFrameSeriesPath.empty() || !options.startupReportPath.empty()))
                {
                    SetError(outError, "--scene-gi-screen verify requires a color screenshot without timing reports");
                    return false;
                }
            }
        }
        if (options.sceneGI)
        {
            const auto& common = options.common;
            if ((options.sampleId != "authored-living-room" && options.sampleId != "bistro-showcase" &&
                 options.sampleId != "roadside-station" && options.sampleId != "rainfall-gorge" &&
                 options.sampleId != "model-viewer") ||
                (common.backend != RHIBackendType::DX12 && common.backend != RHIBackendType::Vulkan) ||
                options.qualityTier != SampleQualityTier::High ||
                options.pipelineRecipe != SamplePipelineRecipe::DeferredQuality ||
                !options.renderPathExplicit || options.renderPath == SampleRenderPath::Auto ||
                roomOverride || qualificationArgument || !options.qualificationPerformancePath.empty() ||
                common.pixelProbeEnabled || common.gpuSceneCullingQualificationEnabled ||
                common.directOpaqueRasterReadbackQualificationEnabled || common.exposureQualificationProbeEnabled ||
                common.ambientOcclusionQualificationProbeEnabled || common.hiZReflectionQualificationProbeEnabled ||
                common.toonOutlineQualificationProbeEnabled || common.translucencyQualificationProbeEnabled)
            {
                SetError(outError, "--scene-gi requires a showcase or model-viewer, DX12 or Vulkan, High Deferred "
                                   "and explicit Direct or GPU-driven submission without room or probe overrides");
                return false;
            }
        }
        if (options.showcaseProfile != SampleShowcaseProfile::Legacy)
        {
            const bool livingRoom = options.sampleId == "authored-living-room";
            if (!livingRoom && options.sampleId != "bistro-showcase" &&
                options.sampleId != "roadside-station" && options.sampleId != "rainfall-gorge")
            {
                SetError(outError, "--showcase-profile is only available for the four showcase scenes");
                return false;
            }
            if (!options.pipelineExplicit)
            {
                options.pipelineRecipe = SamplePipelineRecipe::DeferredQuality;
            }
            if (options.pipelineRecipe != SamplePipelineRecipe::DeferredQuality &&
                (options.showcaseProfile != SampleShowcaseProfile::Realtime ||
                 options.pipelineRecipe != SamplePipelineRecipe::ForwardStandard))
            {
                SetError(outError, "Showcases use Deferred. Realtime also accepts Forward+");
                return false;
            }
            if (livingRoom && !options.sceneGI && options.showcaseProfile == SampleShowcaseProfile::Cinematic)
            {
                const RHIBackendType backend = options.common.backend;
                if (backend != RHIBackendType::Auto && backend != RHIBackendType::DX12 &&
                    backend != RHIBackendType::Vulkan)
                {
                    SetError(outError, "The Cinematic authored room requires DX12 or Vulkan ray tracing");
                    return false;
                }
                options.roomGI = true;
                if (options.showcaseTour)
                {
                    if (options.roomGIView != RenderDiffuseGIDiagnosticView::Beauty)
                    {
                        SetError(outError, "The Cinematic room tour requires the beauty view for GI and SSR");
                        return false;
                    }
                    options.roomGISsr = true;
                }
                if (!options.roomExposureEV100.has_value())
                {
                    options.roomExposureEV100 = 1.0f;
                }
                if (!options.roomGISeed.has_value())
                {
                    options.roomGISeed = 2603u;
                }
            }
            else if (livingRoom && options.roomGI)
            {
                SetError(outError, "The Realtime authored room uses raster lighting. Select Cinematic for RTGI");
                return false;
            }
        }
        if (options.mediumStudy)
        {
            const auto& mode = *options.mediumStudy;
            const bool local = mode == "local" || mode == "both";
            const bool sun = mode == "sun" || mode == "both";
            const bool town = options.sampleId == "bistro-showcase" || options.sampleId == "roadside-station";
            const bool gorge = options.sampleId == "rainfall-gorge";
            const bool room = options.sampleId == "authored-living-room";
            if (!options.displayStudy || *options.displayStudy != "reference" ||
                (!town && !gorge && !room) || (local && !town) || (sun && room))
            {
                SetError(outError, "Medium study requires a compatible reference display capture and shadow source");
                return false;
            }
        }
        if (options.displayStudy)
        {
            const auto& common = options.common;
            if (!options.runtimeOnlyComposition || options.renderBudgetMiB ||
                options.showcaseProfile != SampleShowcaseProfile::Realtime ||
                (common.backend != RHIBackendType::DX12 && common.backend != RHIBackendType::Vulkan) ||
                options.pipelineRecipe != SamplePipelineRecipe::DeferredQuality ||
                options.qualityTier != SampleQualityTier::High || !options.renderPathExplicit ||
                options.renderPath != SampleRenderPath::Direct || options.deferredDirectInstancing ||
                options.instancingMode != RenderInstancingMode::Auto || qualificationArgument ||
                options.HasLifetimeQualification() || options.HasFrameworkAssessment() || options.listSamples ||
                !options.virtualGeometryDescriptor.empty() || options.captureGeometrySurfaces ||
                options.localShadowStudy != RenderLocalShadowStudy::Disabled ||
                !options.sceneGI || *options.sceneGI != "diffuse" || options.sceneGISamples != 1 ||
                options.sceneGISampling.Flags() || options.sceneGIGraphicsOnly || options.showcaseTour ||
                !options.viewBookmarkExplicit || options.viewBookmarkId != "hero" || options.deterministicCameraOrbit ||
                !common.smoke || !options.waitReady || !common.enableValidation || !common.diagnostics ||
                !framesExplicit || !options.captureTickExplicit || common.screenshotPath.empty() ||
                common.frames != 120 || options.captureTick != 120 || options.captureWindow != 1 ||
                common.width != 2560 || common.height != 1440 ||
                !options.benchmarkFrameSeriesPath.empty() || !options.showcaseGpuPassReportPath.empty())
            {
                SetError(outError, "--display-study requires a validated 2K Hero screenshot at tick 120, "
                                   "High Deferred Direct Realtime and full-density diffuse 1 spp");
                return false;
            }
        }
        if (options.localShadowStudy != RenderLocalShadowStudy::Disabled)
        {
            const auto& common = options.common;
            if (!options.runtimeOnlyComposition || !options.renderBudgetMiB ||
                options.showcaseProfile != SampleShowcaseProfile::Realtime ||
                (common.backend != RHIBackendType::DX12 && common.backend != RHIBackendType::Vulkan) ||
                options.pipelineRecipe != SamplePipelineRecipe::DeferredQuality ||
                options.qualityTier != SampleQualityTier::High || !options.renderPathExplicit ||
                options.renderPath != SampleRenderPath::Direct || options.deferredDirectInstancing ||
                options.instancingMode != RenderInstancingMode::Auto || qualificationArgument ||
                options.HasLifetimeQualification() || options.HasFrameworkAssessment() || options.listSamples ||
                !options.virtualGeometryDescriptor.empty() || options.captureGeometrySurfaces ||
                !options.sceneGI || *options.sceneGI != "diffuse" || options.sceneGISamples != 1 ||
                options.sceneGISampling.Flags() || options.sceneGIGraphicsOnly ||
                !common.smoke || !options.waitReady || !common.enableValidation || !common.diagnostics ||
                !framesExplicit || !options.captureTickExplicit || common.screenshotPath.empty() ||
                common.frames != options.captureTick || common.width != 2560 || common.height != 1440 ||
                !options.benchmarkFrameSeriesPath.empty() || !options.showcaseGpuPassReportPath.empty())
            {
                SetError(outError, "--local-shadow-study requires a validated, budgeted 2K Realtime showcase "
                                   "screenshot with diffuse 1 spp on the explicit Direct path");
                return false;
            }
        }
        // This stays an internal scripted fixture. The ordinary gallery
        // remains independent of its selected entities and light schedule.
        if (options.internalMixedWorld &&
            (options.sampleId != "bistro-showcase" || !options.showcaseTour ||
             !options.viewBookmarkExplicit || options.viewBookmarkId != "hero" ||
             options.showcaseProfile != SampleShowcaseProfile::Realtime ||
             options.captureWindow != 16 || options.captureTick != 120 || !options.captureGeometrySurfaces ||
             options.deterministicCameraOrbit || options.sceneGIGraphicsOnly ||
             options.renderBudgetMiB != 4096u || !options.sceneGI || *options.sceneGI != "diffuse" ||
             options.sceneGISamples != 1 || options.sceneGISampling.Flags() ||
             options.localShadowStudy != RenderLocalShadowStudy::Disabled || options.displayStudy))
        {
            SetError(outError, "--internal-mixed-world requires the budgeted 120-tick Bistro Hero tour, "
                               "a 16-frame input-surface window and full-density diffuse 1 spp");
            return false;
        }
        if (!options.virtualGeometryDescriptor.empty() || options.captureGeometrySurfaces)
        {
            const auto& common = options.common;
            if (options.captureGeometrySurfaces &&
                (!common.smoke || !options.waitReady || !common.enableValidation || !common.diagnostics ||
                 !framesExplicit || !options.captureTickExplicit || common.screenshotPath.empty() ||
                 common.frames != options.captureTick || common.width != 2560 || common.height != 1440 ||
                 !options.benchmarkFrameSeriesPath.empty() || options.HasFrameworkAssessment()))
            {
                SetError(outError, "--geometry-surfaces requires validated diagnostic 2K fixed-tick capture");
                return false;
            }
            if (!options.runtimeOnlyComposition || !options.renderBudgetMiB ||
                (options.sampleId != "rainfall-gorge" && options.sampleId != "bistro-showcase") ||
                (common.backend != RHIBackendType::DX12 && common.backend != RHIBackendType::Vulkan) ||
                options.showcaseProfile == SampleShowcaseProfile::Legacy ||
                options.pipelineRecipe != SamplePipelineRecipe::DeferredQuality ||
                options.qualityTier != SampleQualityTier::High || !options.renderPathExplicit ||
                options.renderPath != SampleRenderPath::Direct || options.deferredDirectInstancing ||
                options.instancingMode != RenderInstancingMode::Auto || qualificationArgument ||
                options.HasLifetimeQualification() || options.listSamples || common.pixelProbeEnabled ||
                common.gpuSceneCullingQualificationEnabled || common.directOpaqueRasterReadbackQualificationEnabled ||
                common.exposureQualificationProbeEnabled || common.ambientOcclusionQualificationProbeEnabled ||
                common.hiZReflectionQualificationProbeEnabled || common.toonOutlineQualificationProbeEnabled ||
                common.translucencyQualificationProbeEnabled || !options.showcaseGpuPassReportPath.empty())
            {
                SetError(outError, "--virtual-geometry requires cooked Rainfall Gorge or Bistro, a render budget, "
                         "DX12 or Vulkan, High Deferred Direct and a showcase profile without qualification probes");
                return false;
            }
        }
        if (options.deferredDirectInstancing &&
            (options.showcaseProfile == SampleShowcaseProfile::Legacy ||
             options.sampleId == "rainfall-gorge" ||
             options.pipelineRecipe != SamplePipelineRecipe::DeferredQuality ||
             !options.renderPathExplicit || options.renderPath != SampleRenderPath::Direct ||
             options.instancingMode != RenderInstancingMode::Auto || qualificationArgument))
        {
            SetError(outError, "--deferred-instancing requires a non-Nature showcase with a Deferred Direct path and auto instancing");
            return false;
        }
        if (options.captureWindow > 1)
        {
            const auto& common = options.common;
            if ((options.showcaseProfile == SampleShowcaseProfile::Legacy && !options.sceneGI) ||
                !common.smoke || !options.waitReady || !framesExplicit ||
                !options.captureTickExplicit || common.frames != options.captureTick ||
                options.captureWindow > options.captureTick || common.screenshotPath.empty() ||
                common.width != 2560 || common.height != 1440)
            {
                SetError(outError, "--capture-window requires a 2560x1440 showcase profile with --smoke, "
                                   "--wait-ready, --screenshot and matching --frames and --capture-tick "
                                   "at least as large as the window");
                return false;
            }
            const bool historyWindow = roomGIViewExplicit && !repeatedRoomGIView &&
                options.roomGIView == RenderDiffuseGIDiagnosticView::TemporalDiffuse &&
                options.roomGI && !options.roomGISsr && !options.roomGlobalIBL &&
                options.sampleId == "authored-living-room" &&
                options.showcaseProfile == SampleShowcaseProfile::Cinematic &&
                (common.backend == RHIBackendType::DX12 || common.backend == RHIBackendType::Vulkan) &&
                options.pipelineRecipe == SamplePipelineRecipe::DeferredQuality &&
                options.qualityTier == SampleQualityTier::High &&
                options.renderPath == SampleRenderPath::Direct &&
                options.viewBookmarkId == "hero" && !options.showcaseTour &&
                !options.deterministicCameraOrbit && !options.deferredDirectInstancing &&
                !instancingExplicit && !options.HasFrameworkAssessment();
            if (qualificationArgument || options.HasLifetimeQualification() ||
                options.assessmentProfile != SampleAssessmentProfile::Smoke ||
                !options.benchmarkFrameSeriesPath.empty() || common.pixelProbeEnabled ||
                common.gpuSceneCullingQualificationEnabled || common.directOpaqueRasterReadbackQualificationEnabled ||
                common.exposureQualificationProbeEnabled || common.ambientOcclusionQualificationProbeEnabled ||
                common.hiZReflectionQualificationProbeEnabled || common.toonOutlineQualificationProbeEnabled ||
                common.translucencyQualificationProbeEnabled ||
                (!historyWindow && (options.roomGI || options.roomGISsr ||
                                    options.roomGISeed.has_value() || roomGIViewExplicit)))
            {
                SetError(outError, "--capture-window excludes qualification, benchmarks and probes. Room GI "
                                   "requires the fixed DX12 or Vulkan Cinematic hero Deferred High Direct history view "
                                   "with no SSR or instancing overrides");
                return false;
            }
        }
        if (options.roomGlobalIBL &&
            (options.sampleId != "authored-living-room" ||
             options.showcaseProfile != SampleShowcaseProfile::Realtime ||
             options.pipelineRecipe != SamplePipelineRecipe::DeferredQuality ||
             (options.viewBookmarkExplicit && options.viewBookmarkId != "hero") ||
             options.showcaseTour || options.deterministicCameraOrbit ||
             options.common.ambientOcclusionQualificationProbeEnabled ||
             options.roomGI || options.roomGISsr || options.roomGISeed.has_value() ||
             roomGIViewExplicit))
        {
            SetError(outError, "--room-global-ibl requires the fixed authored-living-room hero view "
                               "with --showcase-profile realtime, deferred lighting and no GI experiments");
            return false;
        }
        if (options.showcaseTour &&
            (options.showcaseProfile == SampleShowcaseProfile::Legacy ||
             options.sampleId == "rainfall-gorge" ||
             options.viewBookmarkId == "play" || options.viewBookmarkId == "walkthrough" ||
             options.common.ambientOcclusionQualificationProbeEnabled))
        {
            SetError(outError, "--showcase-tour requires a static Bistro, Living Room or Northline bookmark and a showcase profile");
            return false;
        }
        if (options.roomGI && (options.sampleId != "authored-living-room" ||
            options.pipelineRecipe != SamplePipelineRecipe::DeferredQuality))
        {
            SetError(outError,"--room-gi requires --sample authored-living-room --pipeline deferred");
            return false;
        }
        if (options.roomExposureEV100.has_value() && options.sampleId != "authored-living-room")
        {
            SetError(outError,"--room-exposure-ev100 is only supported by authored-living-room");
            return false;
        }
        if (options.roomGISsr &&
            (!options.roomGI || options.roomGIView != RenderDiffuseGIDiagnosticView::Beauty))
        {
            SetError(outError, "--room-gi-ssr requires --room-gi and the beauty view");
            return false;
        }
        if (options.roomGISeed.has_value() && !options.roomGI)
        {
            SetError(outError, "--room-gi-seed requires --room-gi");
            return false;
        }
        if(options.roomGIView!=RenderDiffuseGIDiagnosticView::Beauty && !options.roomGI)
        {
            SetError(outError,"--room-gi-view requires --room-gi");
            return false;
        }
        if (!options.assetId.empty() && !options.modelPath.empty())
        {
            SetError(outError, "--asset and --model are mutually exclusive");
            return false;
        }
        if (!options.environmentId.empty() && !options.environmentPath.empty())
        {
            SetError(outError,
                     "--environment and --environment-file are mutually exclusive");
            return false;
        }
        if (options.HasLifetimeQualification())
        {
            options.waitReady = true;
            if (options.common.frames == 0)
            {
                options.common.frames = 1;
            }
            if (options.sampleId != "model-viewer")
            {
                SetError(outError,
                         "Lifetime qualification currently requires --sample model-viewer");
                return false;
            }
            if (!options.deterministicCameraOrbit)
            {
                SetError(outError,
                         "Lifetime qualification requires --deterministic-orbit");
                return false;
            }
        }
        if (!options.assessmentBaselinePath.empty() &&
            !options.HasFrameworkAssessment())
        {
            SetError(outError,
                     "--assessment-baseline requires --assessment-report");
            return false;
        }
        if (options.assessmentProfile != SampleAssessmentProfile::Smoke &&
            !options.HasFrameworkAssessment())
        {
            SetError(outError,
                     "--assessment-profile qualification or benchmark requires --assessment-report");
            return false;
        }
        if (options.HasFrameworkAssessment())
        {
            options.waitReady = true;
            if (options.common.frames == 0)
            {
                options.common.frames =
                    options.assessmentProfile ==
                            SampleAssessmentProfile::Smoke
                        ? 120u
                : 600u;
            }
        }
        if (!options.benchmarkFrameSeriesPath.empty() &&
            (options.assessmentProfile != SampleAssessmentProfile::Benchmark ||
             !options.common.smoke || !options.viewBookmarkExplicit ||
             !options.renderPathExplicit || options.renderPath == SampleRenderPath::Auto ||
             options.common.frames > 10000u || options.HasLifetimeQualification() ||
             !options.common.screenshotPath.empty() || options.common.pixelProbeEnabled ||
             options.common.gpuSceneCullingQualificationEnabled ||
             options.common.directOpaqueRasterReadbackQualificationEnabled ||
             options.common.exposureQualificationProbeEnabled ||
             options.common.ambientOcclusionQualificationProbeEnabled ||
             options.common.hiZReflectionQualificationProbeEnabled ||
             options.common.toonOutlineQualificationProbeEnabled ||
             !options.qualificationBundlePath.empty() ||
             !options.qualificationSeriesPath.empty() ||
             !options.qualificationPerformancePath.empty()))
        {
            SetError(outError,
                     "--benchmark-frame-series requires benchmark assessment, --smoke, an explicit --view and Direct or GPU-Driven, at most 10000 measured frames, and no capture or lifetime qualification");
            return false;
        }
        if (!options.qualificationBundlePath.empty())
        {
            if (options.sampleId != "render-quality-lab")
            {
                SetError(outError,
                         "--qualification-bundle requires --sample render-quality-lab");
                return false;
            }
            if (options.qualificationBundlePath.filename() != "bundle.json")
            {
                SetError(outError,
                         "--qualification-bundle must name bundle.json inside its own artifact directory");
                return false;
            }
        }
        if (!options.qualificationSeriesPath.empty())
        {
            if (options.qualificationSeriesPath.filename() != "series.json")
            {
                SetError(outError,
                         "--qualification-series must name series.json inside its artifact directory");
                return false;
            }
            options.waitReady = true;
        }
        if (!options.qualificationBundlePath.empty() &&
            !options.qualificationSeriesPath.empty())
        {
            SetError(outError,
                     "--qualification-bundle and --qualification-series are mutually exclusive");
            return false;
        }
        if (!options.showcaseGpuPassReportPath.empty())
        {
            const auto& common = options.common;
            if (options.sceneGI &&
                (*options.sceneGI != "diffuse" || options.sceneGISamples != 1 ||
                 options.sceneGISampling.auditMasks || options.sceneGISampling.compareOpacity ||
                 options.showcaseProfile != SampleShowcaseProfile::Realtime ||
                 options.qualityTier != SampleQualityTier::High ||
                 options.pipelineRecipe != SamplePipelineRecipe::DeferredQuality ||
                 options.renderPath != SampleRenderPath::Direct))
            {
                SetError(outError, "Scene GI pass diagnostics require realtime High Deferred Direct, "
                                   "diffuse 1 spp and no mask audit or comparison");
                return false;
            }
            if (options.showcaseGpuPassReportPath.filename() != "gpu-passes.json" ||
                options.showcaseProfile == SampleShowcaseProfile::Legacy ||
                options.showcaseTour || options.deterministicCameraOrbit ||
                options.viewBookmarkId == "play" || options.viewBookmarkId == "walkthrough" ||
                options.deferredDirectInstancing || options.instancingMode != RenderInstancingMode::Auto ||
                options.roomGlobalIBL || !options.viewBookmarkExplicit ||
                !options.captureTickExplicit || !options.renderPathExplicit ||
                options.renderPath == SampleRenderPath::Auto ||
                (options.sampleId == "rainfall-gorge" && options.renderPath != SampleRenderPath::Direct) ||
                (common.backend != RHIBackendType::DX12 && common.backend != RHIBackendType::Vulkan) ||
                !common.smoke || common.width != 2560 || common.height != 1440 ||
                (framesExplicit && common.frames != options.captureTick) ||
                (options.readyMaxFramesExplicit && options.readyMaxFrames < 512U))
            {
                SetError(outError, "--showcase-gpu-pass-report requires gpu-passes.json, an explicit showcase "
                    "profile, DX12 or Vulkan, fixed view, capture tick, Direct or GPU Driven, 2560x1440 "
                    "and --smoke. Rainfall Gorge requires Direct.");
                return false;
            }
            const auto overlapsTimingReport = [&](const std::filesystem::path& other)
            {
                if (other.empty())
                    return false;
                std::error_code ec;
                const auto canonical = [&](const std::filesystem::path& path)
                {
                    const auto fullPath = std::filesystem::absolute(path, ec);
                    return ec ? fullPath : std::filesystem::weakly_canonical(fullPath, ec);
                };
                const auto requested = canonical(options.showcaseGpuPassReportPath);
                if (ec)
                    return true;
                const auto candidate = canonical(other);
                if (ec)
                    return true;
#if defined(_WIN32)
                return _wcsicmp(requested.c_str(), candidate.c_str()) == 0;
#else
                return requested == candidate;
#endif
            };
            if (qualificationArgument || roomOverride || options.roomGISsr ||
                options.roomGIView != RenderDiffuseGIDiagnosticView::Beauty ||
                !options.assetId.empty() || !options.modelPath.empty() ||
                !options.environmentId.empty() || !options.environmentPath.empty() ||
                options.HasLifetimeQualification() || options.HasFrameworkAssessment() || !options.benchmarkFrameSeriesPath.empty() ||
                options.assessmentProfile != SampleAssessmentProfile::Smoke ||
                !common.screenshotPath.empty() || common.pixelProbeEnabled ||
                common.gpuSceneCullingQualificationEnabled || common.directOpaqueRasterReadbackQualificationEnabled ||
                common.exposureQualificationProbeEnabled || common.ambientOcclusionQualificationProbeEnabled ||
                common.hiZReflectionQualificationProbeEnabled || common.toonOutlineQualificationProbeEnabled ||
                common.translucencyQualificationProbeEnabled ||
                overlapsTimingReport(common.reportPath) || overlapsTimingReport(options.startupReportPath))
            {
                SetError(outError, "Showcase GPU pass diagnostics require a dedicated run without captures, "
                    "qualification, benchmarks or shared report files");
                return false;
            }
            options.qualificationPerformanceOsBuild = ResolveHostOperatingSystemBuild();
            if (options.qualificationPerformanceOsBuild.empty())
            {
                SetError(outError, "Showcase GPU pass diagnostics require a trusted OS build identity");
                return false;
            }
            options.waitReady = true;
            options.readyMaxFrames = std::max<uint32>(options.readyMaxFrames, 512U);
        }
        if (!options.qualificationPerformanceBaselineIdentity.empty() &&
            options.qualificationPerformancePath.empty())
        {
            SetError(outError,
                     "--qualification-performance-baseline requires --qualification-performance");
            return false;
        }
        if (!options.qualificationPerformancePath.empty())
        {
            if (options.qualificationPerformanceBaselineIdentity.empty())
            {
                options.qualificationPerformanceBaselineIdentity =
                    ReadEnvironmentString(
                        "RVX_RENDER_QUALITY_PERFORMANCE_BASELINE_ID");
            }
            if (options.qualificationPerformanceOsBuild.empty())
            {
                options.qualificationPerformanceOsBuild =
                    ResolveHostOperatingSystemBuild();
            }
            if (options.qualificationPerformanceBaselineIdentity.empty())
            {
                SetError(outError,
                         "--qualification-performance requires an explicit --qualification-performance-baseline or RVX_RENDER_QUALITY_PERFORMANCE_BASELINE_ID");
                return false;
            }
            if (options.qualificationPerformanceOsBuild.empty())
            {
                SetError(outError,
                         "--qualification-performance requires a trustworthy host OS build identity");
                return false;
            }
            if (options.common.frames == 0)
            {
                // The fixed Render-owned session, not this generic counter,
                // decides how many frame submissions are accepted.
                options.common.frames = 1;
            }
            options.waitReady = true;
            constexpr uint32 MinimumPerformanceHostFrameBudget = 512U;
            if (options.readyMaxFrames < MinimumPerformanceHostFrameBudget)
            {
                if (options.readyMaxFramesExplicit)
                {
                    SetError(outError,
                             "--qualification-performance requires --ready-max-frames of at least 512");
                    return false;
                }
                options.readyMaxFrames = MinimumPerformanceHostFrameBudget;
            }
            if (options.common.width != 2560U || options.common.height != 1440U)
            {
                SetError(outError,
                         "--qualification-performance requires the fixed 2560x1440 raster qualification extent");
                return false;
            }
        }
        if (options.common.gpuSceneCullingQualificationEnabled &&
            options.common.directOpaqueRasterReadbackQualificationEnabled)
        {
            SetError(outError,
                     "GPUScene and Direct Opaque readback qualifications are mutually exclusive");
            return false;
        }
        if (!options.qualificationPerformancePath.empty() &&
            (!options.common.screenshotPath.empty() ||
             options.common.pixelProbeEnabled ||
             !options.qualificationBundlePath.empty() ||
             !options.qualificationSeriesPath.empty()))
        {
            SetError(outError,
                     "--qualification-performance is mutually exclusive with screenshot, pixel-probe, qualification-bundle, and qualification-series producers");
            return false;
        }
        if (!options.runtimeOnlyComposition && !options.cookedShaderRoot.empty())
        {
            SetError(outError,
                     "--cooked-shader-root requires --runtime-only-composition");
            return false;
        }
        if (options.runtimeOnlyComposition && options.cookedShaderRoot.empty())
        {
            SetError(outError,
                     "--runtime-only-composition requires --cooked-shader-root");
            return false;
        }
        const uint32 executionReceiptProbeCount =
            (options.common.exposureQualificationProbeEnabled ? 1u : 0u) +
            (options.common.ambientOcclusionQualificationProbeEnabled ? 1u : 0u) +
            (options.common.hiZReflectionQualificationProbeEnabled ? 1u : 0u) +
            (options.common.toonOutlineQualificationProbeEnabled ? 1u : 0u);
        if (executionReceiptProbeCount > 1u)
        {
            // Each probe owns the capture frame's immutable execution
            // receipt. Do not accept a configuration that would let one
            // completion replace the other before both can be reported.
            SetError(outError,
                     "Exposure, ambient-occlusion, Hi-Z reflection, and Toon-outline qualification probes are mutually exclusive");
            return false;
        }
        if (options.common.gpuSceneCullingQualificationEnabled ||
            options.common.directOpaqueRasterReadbackQualificationEnabled ||
            options.common.exposureQualificationProbeEnabled ||
            options.common.ambientOcclusionQualificationProbeEnabled ||
            options.common.hiZReflectionQualificationProbeEnabled ||
            options.common.toonOutlineQualificationProbeEnabled)
        {
            // One-shot readbacks are consumed by the target frame and observed
            // only after a later Render-owner completion poll. Reuse the
            // bounded readiness wait instead of coupling this to pixel capture.
            options.waitReady = true;
            if (options.common.frames == 0)
            {
                options.common.frames = 1;
            }
        }
        if (!options.common.screenshotPath.empty() && options.common.frames == 0)
        {
            options.common.frames = 8;
        }
        if (options.captureTickExplicit &&
            options.common.screenshotPath.empty() &&
            !options.HasPerformanceSession() &&
            options.qualificationSeriesPath.empty())
        {
            SetError(outError,
                     "--capture-tick requires --screenshot or a performance report");
            return false;
        }
        if (options.captureTickExplicit)
        {
            options.common.frames = std::max(
                options.common.frames,
                static_cast<uint32>(options.captureTick));
        }
        if (options.readyMaxFrames == 0)
        {
            options.readyMaxFrames = std::max(options.common.frames, 120u);
        }
        if (options.waitReady && options.common.frames == 0)
        {
            SetError(outError,
                     "--wait-ready requires a finite --frames value");
            return false;
        }
        if (options.waitReady &&
            options.readyMaxFrames < options.common.frames)
        {
            SetError(outError,
                     "--ready-max-frames must be greater than or equal to --frames");
            return false;
        }
        if (options.common.smoke && !options.listSamples &&
            options.common.backend == RHIBackendType::Auto)
        {
            SetError(outError,
                     "--smoke requires an explicit --backend for reproducible validation");
            return false;
        }
        return true;
    }

    void PrintSampleRunnerUsage(const SampleRegistry& registry,
                                const char* executableName)
    {
        PrintSampleCLIUsage(std::cout,
                            executableName ? executableName : "RenderVerseSamples");
        std::cout
            << "  --list\n"
            << "  --sample <id>\n"
            << "  --asset <id>\n"
            << "  --model <path>\n"
            << "  --environment <id>\n"
            << "  --environment-file <path.hdr|path.exr>\n"
            << "  --catalog <catalog.json>\n"
            << "  --asset-root <directory>\n"
            << "  --runtime-only-composition\n"
            << "  --cooked-shader-root <directory>\n"
            << "  --pipeline <forward-plus|deferred|hybrid-rt>\n"
            << "  --showcase-profile <realtime|cinematic> (optional scene presentation settings)\n"
            << "  --showcase-tour (fixed-time camera movement from the chosen static bookmark)\n"
            << "  --room-global-ibl (fixed authored-living-room hero, realtime deferred, global IBL only)\n"
            << "  --room-gi (required ray-traced diffuse GI for the deferred authored room)\n"
            << "  --scene-gi <diffuse|lit> (experimental whole-scene GI, High Deferred DX12/Vulkan)\n"
            << "  --scene-gi-samples <1..8> (default 1, lit disables SSR)\n"
            << "  --scene-gi-mask <alpha|compare> (realtime diffuse 1 spp, compare includes mask audit)\n"
            << "  --scene-gi-screen <verify|trace> (realtime High Deferred Direct diffuse 1 spp, "
               "verify requires a non-timed color screenshot)\n"
            << "  --scene-gi-probes (share realtime diffuse receivers at 1 spp)\n"
            << "  --scene-gi-gather (8x8 probes, realtime High Deferred Direct diffuse 1 spp, optional alpha mask)\n"
            << "  --scene-gi-surface <source|fill|verify|reuse> (requires --scene-gi-gather, "
               "verify requires a screenshot or a dedicated GPU pass report)\n"
            << "  --scene-gi-radiance <source|fill|verify|reuse> (2560x1440 gather, excludes surface, "
               "verify requires a screenshot or a dedicated GPU pass report)\n"
            << "  --scene-gi-adaptive <observe|reuse> (2560x1440 gather, excludes caches and screen tracing, "
               "observe requires a screenshot or a dedicated GPU pass report)\n"
            << "  --scene-gi-mask-audit (count mask candidates for screenshots only)\n"
            << "  --scene-gi-graphics-only (diagnostic color screenshot with --scene-gi-probes and "
               "--scene-gi-mask-audit, optional alpha, no compare or timings)\n"
            << "  --room-gi-ssr (use screen-space reflections for deferred room GI beauty, including layered captures)\n"
            << "  --room-gi-point <off|20|40|moved> (fixed DX12 Cinematic raw room capture with --exposure-qualification-probe)\n"
            << "  --room-gi-lights <off|red|blue|both|moved|jump|sweep|settle> (fixed Cinematic GI room camera on DX12 or Vulkan)\n"
            << "  --room-gi-layers (separate environment and point-light histories with --room-gi-lights and beauty or history)\n"
            << "  --room-gi-point-cone (sample the light cone with --room-gi-point and a matching diagnostic cook)\n"
            << "  --room-gi-seed <1..4294967295> (override the authored-room experiment seed)\n"
            << "  --room-exposure-ev100 <-16..16> (authored-room photographic exposure)\n"
            << "  --room-gi-view <beauty|raw|spatial|history|raster-diffuse|specular|residual>\n"
            << "  --view <bookmark-id>\n"
            << "  --fixed-delta <seconds>\n"
            << "  --capture-tick <positive-tick>\n"
            << "  --capture-window <2..32> (consecutive QHD showcase screenshots ending at --capture-tick)\n"
            << "  --display-study <reference|physical|white|local|auto|neutral>  HDR and exposure audit at 2K\n"
            << "  --medium-study <off|unshadowed|sun|local|both>  Participating medium with --display-study reference\n"
            << "  --local-shadow-study <full|demand|cache>  Budgeted diagnostic shadow controls at 2K\n"
            << "  --geometry-surfaces  Capture rendered GBuffer, depth and velocity hashes at 2K\n"
            << "  --virtual-geometry <descriptor.json> (budgeted static companion in cooked Gorge or Bistro)\n"
            << "  --render-budget-mib <MiB> (per-stage limits for resource and transient-pool accounting)\n"
            << "  --render-path <auto|direct|gpu-driven>\n"
            << "  --workload-scale <pr|nightly|qualification>\n"
            << "  --instancing <disabled|auto>\n"
            << "  --deferred-instancing  Test rigid Direct instancing in Deferred geometry\n"
            << "  --wait-ready\n"
            << "  --ready-timeout-ms <milliseconds>\n"
            << "  --ready-max-frames <count>\n"
            << "  --deterministic-orbit\n"
            << "  --startup-report <path.json>\n"
            << "  --lifetime-report <path.json>\n"
            << "  --assessment-report <path.json>\n"
            << "  --assessment-profile <smoke|qualification|benchmark>\n"
            << "  --assessment-baseline <path.json>\n"
            << "  --benchmark-frame-series <path.json> (60 warmup frames, then --frames measured frames)\n"
            << "  --qualification-bundle <path.json>\n"
            << "  --qualification-series <path/series.json>\n"
            << "  --showcase-gpu-pass-report <path/gpu-passes.json> (diagnostic Graphics-only pass timings)\n"
            << "    Scene GI requires a fixed realtime High Deferred Direct view, diffuse 1 spp, no mask audit\n"
            << "  --qualification-performance <path/performance.json>\n"
            << "  --qualification-performance-baseline <opaque-id>\n"
            << "  --lifetime-warmup-frames <count>\n"
            << "  --lifetime-observation-frames <count>\n"
            << "  --lifetime-min-duration-ms <milliseconds>\n"
            << "  --lifetime-resize-interval <frames>\n"
            << "  --lifetime-resize-settle-frames <frames>\n"
            << "\nAvailable samples:\n";
        for (const SampleInfo& info : registry.List())
        {
            std::cout << "  " << info.id << " - " << info.description << "\n";
        }
    }

    SampleRunner::SampleRunner(const SampleRegistry& registry) noexcept
        : m_registry(registry)
    {
    }

    SampleRunner::SampleRunner(
        const SampleRegistry& registry,
        const ISampleHostComposition& composition) noexcept
        : m_registry(registry)
        , m_composition(&composition)
    {
    }

    bool SampleRunner::RetirementSurfaceGuard::CanRetry(
        const HAL::NativeSurfaceDesc& surface,
        RHIBackendType backend,
        SampleReport& report,
        std::string& error)
    {
        if (!failure.empty())
            return false;
        if (IsNativeSurfaceValidFor(surface, backend))
        {
            unavailableOnce = false;
            return true;
        }
        if (!unavailableOnce)
        {
            unavailableOnce = true;
            return true;
        }
        failure = "Presentation surface unavailable during sample retirement (" +
            std::to_string(surface.width) + "x" + std::to_string(surface.height) +
            ", generation=" + std::to_string(surface.generation) +
            ", backend=" + std::string(GetSampleBackendName(backend)) + ")";
        if (error.empty())
            error = failure;
        report.pass = false;
        report.resourceDiagnostics.push_back("failure=" + failure);
        return false;
    }

    uint64 SampleRunner::ResolveFrameWaitTargetSequence(
        uint64 publishedBeforeOuterTick,
        uint64 publishedAfterOuterTick) noexcept
    {
        if (publishedAfterOuterTick > publishedBeforeOuterTick)
        {
            return publishedAfterOuterTick;
        }
        return publishedBeforeOuterTick ==
                       std::numeric_limits<uint64>::max()
                   ? publishedBeforeOuterTick
                   : publishedBeforeOuterTick + 1u;
    }

    bool SampleRunner::CanBeginFinalRenderDrain(
        uint32 executedFrames,
        uint32 minimumFrames,
        uint32 maximumFrames) noexcept
    {
        return (minimumFrames == 0 || executedFrames >= minimumFrames) &&
               executedFrames < maximumFrames;
    }

    bool SampleRunner::ShouldArmRenderQualityPerformanceSession(
        const bool sampleReady,
        const bool deterministicEpochActive,
        const uint64 deterministicTick,
        const uint64 sessionStartTick) noexcept
    {
        return sampleReady && deterministicEpochActive &&
               sessionStartTick != 0 && deterministicTick == sessionStartTick;
    }

    bool SampleRunner::HasMissedRenderQualityPerformanceSessionStart(
        const bool sampleReady,
        const bool deterministicEpochActive,
        const uint64 deterministicTick,
        const uint64 sessionStartTick) noexcept
    {
        if (!deterministicEpochActive || sessionStartTick == 0)
        {
            return false;
        }
        return deterministicTick > sessionStartTick ||
               (deterministicTick == sessionStartTick && !sampleReady);
    }

    bool SampleRunner::ShouldDeferGenericFiniteCompletion(
        const bool renderQualityPerformanceActive) noexcept
    {
        // The exact performance session owns completion independently of the
        // generic Sample `--frames` count used to reach sessionStartTick.
        return renderQualityPerformanceActive;
    }

    void SampleRunner::ConfigureFrameWaitPolicy(
        bool deterministicEpochActive,
        float32 deltaTime,
        RuntimeFrameWaitRequest& request) noexcept
    {
        request.deltaTime = deltaTime;
        request.advanceEngine = !deterministicEpochActive;
        request.pumpRenderProgressOnly = deterministicEpochActive;
    }

    bool SampleRunner::ResolveManifestContract(
        const SampleScenarioManifest& manifest,
        SampleRunnerCLIOptions& options,
        std::string& outError)
    {
        if (manifest.id != options.sampleId ||
            manifest.visualContractVersion == 0 ||
            manifest.fixedTime.numerator == 0 ||
            manifest.fixedTime.denominator == 0)
        {
            outError =
                "The selected Sample manifest contract is incomplete or belongs to another scenario";
            return false;
        }

        if (!options.qualificationBundlePath.empty() &&
            options.sampleId != "render-quality-lab")
        {
            SetError(&outError,
                     "--qualification-bundle requires --sample render-quality-lab");
            return false;
        }
        if (!options.qualificationBundlePath.empty() &&
            options.qualificationBundlePath.filename() != "bundle.json")
        {
            SetError(&outError,
                     "--qualification-bundle must name bundle.json inside its own artifact directory");
            return false;
        }
        if (!options.qualificationSeriesPath.empty())
        {
            if (!manifest.deterministicQualification)
            {
                SetError(&outError,
                         "--qualification-series requires deterministicQualification=true in the selected Sample manifest");
                return false;
            }
            if (options.qualificationSeriesPath.filename() != "series.json")
            {
                SetError(&outError,
                         "--qualification-series must name series.json inside its own artifact directory");
                return false;
            }
            if (options.captureTickExplicit)
            {
                SetError(&outError,
                         "--qualification-series captures every declared manifest tick and forbids --capture-tick");
                return false;
            }
        }
        if (!options.showcaseGpuPassReportPath.empty() &&
            (options.showcaseProfile == SampleShowcaseProfile::Legacy ||
             options.sampleId != manifest.id ||
             (options.qualityTier != SampleQualityTier::Default &&
              options.qualityTier != SampleQualityTier::High)))
        {
            SetError(&outError, "GPU pass diagnostics require the selected High showcase manifest");
            return false;
        }
        if (!options.qualificationPerformancePath.empty() &&
            options.sampleId != "render-quality-lab")
        {
            SetError(&outError,
                     "--qualification-performance requires --sample render-quality-lab");
            return false;
        }
        if (!options.qualificationPerformancePath.empty() &&
            options.qualificationPerformancePath.filename() !=
                "performance.json")
        {
            SetError(&outError,
                     "--qualification-performance must name performance.json inside an existing artifact directory");
            return false;
        }

        if (!options.pipelineExplicit && options.showcaseProfile == SampleShowcaseProfile::Legacy)
        {
            options.pipelineRecipe = manifest.defaultRecipe;
        }
        if (!options.qualityExplicit ||
            options.qualityTier == SampleQualityTier::Default)
        {
            options.qualityTier = manifest.defaultQualityProfile;
            options.common.quality =
                GetSampleQualityTierName(options.qualityTier);
        }
        if (options.qualityTier == SampleQualityTier::Default)
        {
            outError =
                "The selected Sample manifest did not resolve a concrete quality profile";
            return false;
        }
        if (!options.qualificationPerformancePath.empty() &&
            (options.pipelineRecipe != SamplePipelineRecipe::DeferredQuality ||
             options.qualityTier != SampleQualityTier::High))
        {
            SetError(&outError,
                     "--qualification-performance requires the RenderQualityLab deferred/high profile");
            return false;
        }

        options.fixedTimeNumerator = manifest.fixedTime.numerator;
        options.fixedTimeDenominator = manifest.fixedTime.denominator;
        options.deterministicSeed =
            options.roomGISeed.value_or(manifest.fixedTime.deterministicSeed);
        const float64 manifestDelta =
            static_cast<float64>(manifest.fixedTime.numerator) /
            static_cast<float64>(manifest.fixedTime.denominator);
        if (options.fixedDeltaExplicit)
        {
            const float64 tolerance =
                std::numeric_limits<float64>::epsilon() *
                std::max<float64>(1.0, std::abs(manifestDelta)) * 8.0;
            if (std::abs(options.fixedDeltaSeconds - manifestDelta) >
                tolerance)
            {
                outError =
                    "--fixed-delta does not match the exact fixedTime declared by the Sample manifest";
                return false;
            }
        }
        options.fixedDeltaSeconds = manifestDelta;

        const bool captureEvidenceRequested =
            !options.common.screenshotPath.empty() ||
            options.common.pixelProbeEnabled ||
            !options.qualificationBundlePath.empty() ||
            !options.qualificationSeriesPath.empty() ||
            options.HasPerformanceSession();
        options.deterministicContractActive =
            manifest.deterministicQualification || captureEvidenceRequested || options.sceneGI.has_value() ||
            options.fixedDeltaExplicit || options.viewBookmarkExplicit ||
            options.captureTickExplicit || options.showcaseTour || options.roomGlobalIBL;

        const auto findBookmark = [&manifest](std::string_view id)
        {
            return std::find_if(
                manifest.cameraBookmarks.begin(),
                manifest.cameraBookmarks.end(),
                [id](const SampleCameraBookmark& bookmark)
                {
                    return bookmark.id == id;
                });
        };
        if (options.viewBookmarkExplicit)
        {
            if (findBookmark(options.viewBookmarkId) ==
                manifest.cameraBookmarks.end())
            {
                outError = "Unknown --view bookmark '" +
                           options.viewBookmarkId + "' for Sample '" +
                           manifest.id + "'";
                return false;
            }
            options.viewBookmarkResolved = true;
        }
        else if (options.deterministicContractActive)
        {
            if (manifest.cameraBookmarks.empty())
            {
                outError =
                    "The deterministic Sample contract has no camera bookmark";
                return false;
            }
            if (options.roomGlobalIBL && findBookmark("hero") == manifest.cameraBookmarks.end())
            {
                outError = "The global IBL comparison requires the authored hero camera";
                return false;
            }
            options.viewBookmarkId = options.roomGlobalIBL ? "hero" : manifest.cameraBookmarks.front().id;
            options.viewBookmarkResolved = true;
        }

        if (options.captureTickExplicit)
        {
            // A short Scene GI smoke diagnostic is never a manifest qualification.
            const bool sceneGIDiagnostic = options.sceneGI && options.captureTick == 8 &&
                options.common.smoke && !options.common.screenshotPath.empty() &&
                options.assessmentProfile == SampleAssessmentProfile::Smoke && !options.HasFrameworkAssessment();
            if (!sceneGIDiagnostic && std::find(manifest.captureTicks.begin(),
                          manifest.captureTicks.end(),
                          static_cast<uint32>(options.captureTick)) ==
                manifest.captureTicks.end())
            {
                outError = "--capture-tick is not declared by the selected Sample manifest";
                return false;
            }
            options.captureTickResolved = true;
        }
        else if (captureEvidenceRequested)
        {
            if (manifest.captureTicks.empty())
            {
                outError =
                    "The Sample manifest has no capture tick for the requested evidence";
                return false;
            }
            options.captureTick = !options.qualificationSeriesPath.empty()
                ? manifest.captureTicks.back()
                : manifest.captureTicks.front();
            options.captureTickResolved = true;
        }

        if (options.captureTickResolved)
        {
            if (options.captureTick == 0 ||
                options.captureTick > std::numeric_limits<uint32>::max())
            {
                outError = "The resolved Sample capture tick is out of range";
                return false;
            }
            options.common.frames = static_cast<uint32>(options.captureTick);
            if (!options.readyMaxFramesExplicit)
            {
                options.readyMaxFrames = std::max<uint32>(
                    options.readyMaxFrames,
                    static_cast<uint32>(options.captureTick) + 120u);
            }
        }
        options.manifestContractResolved = true;
        return true;
    }

    bool SampleRunner::ValidateManifestAssessmentContract(
        const SampleScenarioManifest& manifest,
        const SampleAssessmentContract& contract,
        std::string& outError)
    {
        const auto findCapability = [&contract](const AssessmentCode& code)
        {
            return std::find_if(
                contract.capabilities.begin(),
                contract.capabilities.end(),
                [&code](const AssessmentCapability& capability)
                {
                    return capability.code == code;
                });
        };
        for (const AssessmentCode& code : manifest.requiredCapabilities)
        {
            const auto capability = findCapability(code);
            if (capability == contract.capabilities.end() ||
                !capability->gating)
            {
                outError = "Manifest required capability '" +
                           code.GetValue() +
                           "' is not a gating capability in the Sample assessment contract";
                return false;
            }
        }
        for (const AssessmentCode& code : manifest.optionalCapabilities)
        {
            const auto capability = findCapability(code);
            if (capability == contract.capabilities.end() ||
                capability->gating)
            {
                outError = "Manifest optional capability '" +
                           code.GetValue() +
                           "' is not a non-gating capability in the Sample assessment contract";
                return false;
            }
        }
        for (const AssessmentCapability& capability : contract.capabilities)
        {
            if (!capability.gating)
            {
                continue;
            }

            const bool declaredRequired = std::find(
                manifest.requiredCapabilities.begin(),
                manifest.requiredCapabilities.end(),
                capability.code) != manifest.requiredCapabilities.end();
            if (!declaredRequired)
            {
                outError = "Gating assessment capability '" +
                           capability.code.GetValue() +
                           "' is absent from the active Sample manifest profile";
                return false;
            }
        }
        if (!manifest.allowedFallbacks.empty())
        {
            outError =
                "Sample fallback declarations require the GFX02 feature resolver and cannot be advertised yet";
            return false;
        }
        return true;
    }

    bool SampleRunner::ApplyHiZReflectionQualificationProfile(
        const std::string_view sampleId,
        const bool probeEnabled,
        SampleScenarioManifest& manifest,
        SampleAssessmentContract& contract,
        std::string& outError)
    {
        if (!probeEnabled)
        {
            return true;
        }
        if (sampleId != "post-processing")
        {
            outError =
                "--hiz-reflection-qualification-probe requires the post-processing sample";
            return false;
        }

        const AssessmentCode capabilityCode(
            "RENDER.CAPABILITY.HIZ_SCREEN_SPACE_REFLECTION");
        const AssessmentCode gtaoCapabilityCode("RENDER.CAPABILITY.GTAO");
        const auto hasCode = [&capabilityCode](const auto& values)
        {
            return std::find(values.begin(), values.end(), capabilityCode) !=
                values.end();
        };
        const auto hasCapability = [&capabilityCode](
                                       const std::vector<AssessmentCapability>& values)
        {
            return std::find_if(
                       values.begin(), values.end(),
                       [&capabilityCode](const AssessmentCapability& value)
                       {
                           return value.code == capabilityCode;
                       }) != values.end();
        };
        if (hasCode(manifest.requiredCapabilities) ||
            hasCode(manifest.optionalCapabilities) ||
            hasCapability(contract.capabilities))
        {
            outError =
                "The GFX19 Hi-Z reflection qualification profile was activated more than once";
            return false;
        }

        // GFX19 owns the immutable capture-frame receipt for its Hi-Z probe.
        // A GTAO probe owns that same slot, so the active profile replaces
        // GTAO gating instead of asking one frame to prove both readbacks.
        std::erase(manifest.requiredCapabilities, gtaoCapabilityCode);
        std::erase(manifest.optionalCapabilities, gtaoCapabilityCode);
        std::erase_if(contract.capabilities,
                      [&gtaoCapabilityCode](const AssessmentCapability& value)
                      {
                          return value.code == gtaoCapabilityCode;
                      });
        manifest.requiredCapabilities.push_back(capabilityCode);
        contract.capabilities.push_back(
            {capabilityCode,
             "Hi-Z screen-space reflection is requested through the public post-process policy.",
             true,
             "Qualification requires exact presented route-mask and fallback-radiance evidence, not graph scheduling."});
        contract.revision += "-gfx19-hiz";
        return true;
    }

    uint64 SampleRunner::ResolveSceneRemovalPublicationSequence(
        uint64 removalSceneRevision,
        const EngineRenderRuntimeDiagnostics& diagnostics) noexcept
    {
        if (removalSceneRevision == 0 || !diagnostics.available ||
            diagnostics.requiredSceneFrameSequence == 0 ||
            diagnostics.requiredSceneRevision < removalSceneRevision)
        {
            return 0;
        }
        return diagnostics.requiredSceneFrameSequence;
    }

    bool SampleRunner::HasCompletedSceneRemovalPublication(
        bool engineInitialized,
        bool deadlineExpired,
        uint64 removalSceneRevision,
        uint64 removalPublicationSequence,
        const RenderDiagnosticsSnapshot& diagnostics) noexcept
    {
        return engineInitialized && !deadlineExpired &&
               removalSceneRevision != 0 &&
               removalPublicationSequence != 0 &&
               diagnostics.lifecycle == RenderLifecycleState::Running &&
               !(diagnostics.lastFailure.available &&
                 diagnostics.lastFailure.runtime.resultClass >=
                     RenderResultClass::FrameFatal) &&
               diagnostics.lastPublishedFrameSequence >=
                   removalPublicationSequence &&
               diagnostics.lastSubmittedFrameSequence >=
                   removalPublicationSequence &&
               diagnostics.lastPresentedFrameSequence >=
                   removalPublicationSequence &&
               diagnostics.sceneValues.available &&
               diagnostics.sceneValues.frameSequence >=
                   removalPublicationSequence &&
               diagnostics.sceneValues.requiredSceneRevision >=
                   removalSceneRevision &&
               diagnostics.sceneValues.appliedSceneRevision >=
                   removalSceneRevision;
    }

    int SampleRunner::Run(int argc, char* argv[]) const
    {
        SampleRunnerCLIOptions options;
        std::string error;
        std::vector<const char*> arguments;
        arguments.reserve(static_cast<size_t>(std::max(argc, 0)));
        for (int i = 0; i < argc; ++i)
        {
            arguments.push_back(argv[i]);
        }
        if (!ParseSampleRunnerCLI(argc,
                                  arguments.data(),
                                  options,
                                  &error))
        {
            std::cerr << error << "\n";
            PrintSampleRunnerUsage(m_registry, argc > 0 ? argv[0] : nullptr);
            return 2;
        }
        if (options.common.showHelp)
        {
            PrintSampleRunnerUsage(m_registry, argc > 0 ? argv[0] : nullptr);
            return 0;
        }
        if (options.listSamples)
        {
            for (const SampleInfo& info : m_registry.List())
            {
                std::cout << info.id << "\t" << info.description << "\n";
            }
            return 0;
        }
        SampleTemporalCapture temporalCapture;
        if (!temporalCapture.Prepare(options, error))
        {
            std::cerr << error << "\n";
            return 2;
        }
        if (m_composition == nullptr)
        {
            std::cerr << "Sample host composition was not injected\n";
            return 1;
        }
        if (m_composition->RequiresCookedOnly() &&
            !options.runtimeOnlyComposition)
        {
            std::cerr << "Cooked Sample host requires --runtime-only-composition\n";
            return 2;
        }

        const SampleInfo* registeredInfo = m_registry.Find(options.sampleId);
        const SampleScenarioManifest* manifest =
            m_registry.FindManifest(options.sampleId);
        std::unique_ptr<ISample> sample = m_registry.Create(options.sampleId);
        if (!registeredInfo || !manifest || !sample)
        {
            std::cerr << "Unknown or uncontracted sample: "
                      << options.sampleId << "\n";
            PrintSampleRunnerUsage(m_registry, argc > 0 ? argv[0] : nullptr);
            static_cast<void>(WriteEarlyFailureAssessment(
                options.assessmentReportPath,
                sample.get(),
                options.sampleId,
                options.common.backend,
                "SAMPLE.REGISTRY.NOT_FOUND",
                "SAMPLE",
                AssessmentCheckpoints::ScenarioSetup,
                "The requested Product Sample is not registered with a manifest contract.",
                "sampleId='" + options.sampleId + "'"));
            return 2;
        }
        // Resolve before fingerprinting the configuration and before Setup.
        // Auto must not overwrite a sample's required deformation bindings.
        options.instancingMode = options.ResolveInstancingMode(*registeredInfo);
        if (!ResolveManifestContract(*manifest, options, error))
        {
            std::cerr << error << "\n";
            static_cast<void>(WriteEarlyFailureAssessment(
                options.assessmentReportPath,
                sample.get(),
                options.sampleId,
                options.common.backend,
                "SAMPLE.MANIFEST.RESOLUTION_FAILED",
                "SAMPLE",
                AssessmentCheckpoints::ScenarioSetup,
                "The Product Sample manifest could not resolve the requested execution contract.",
                error));
            return 2;
        }
        const SampleCameraBookmark* selectedBookmark = nullptr;
        if (options.viewBookmarkResolved)
        {
            const auto bookmark = std::find_if(
                manifest->cameraBookmarks.begin(),
                manifest->cameraBookmarks.end(),
                [&options](const SampleCameraBookmark& candidate)
                {
                    return candidate.id == options.viewBookmarkId;
                });
            if (bookmark == manifest->cameraBookmarks.end())
            {
                std::cerr << "Resolved Sample camera bookmark disappeared\n";
                return 2;
            }
            selectedBookmark = &*bookmark;
        }
        const SampleShowcaseDefinition* showcaseTour = nullptr;
        if (options.showcaseTour)
        {
            showcaseTour = FindSampleShowcaseDefinition(options.sampleId, error);
            if (showcaseTour == nullptr)
            {
                std::cerr << error << "\n";
                return 2;
            }
        }
        const float32 sampleDeltaTime =
            static_cast<float32>(options.fixedDeltaSeconds);
        if (!std::isfinite(sampleDeltaTime) || sampleDeltaTime <= 0.0f)
        {
            std::cerr << "The resolved fixed delta is not representable as float32\n";
            return 2;
        }

        StartupTimelineReporter startupTimeline(options.startupReportPath);
        const Diagnostics::TraceContext startupTraceContext =
            startupTimeline.GetContext();

        if (sample->GetInfo().id != registeredInfo->id)
        {
            std::cerr << "Sample registry metadata mismatch: "
                      << registeredInfo->id << "\n";
            static_cast<void>(WriteEarlyFailureAssessment(
                options.assessmentReportPath,
                sample.get(),
                options.sampleId,
                options.common.backend,
                "SAMPLE.REGISTRY.METADATA_MISMATCH",
                "SAMPLE",
                AssessmentCheckpoints::ScenarioSetup,
                "The Sample factory and registry metadata disagree.",
                "registry='" + registeredInfo->id + "', factory='" +
                    sample->GetInfo().id + "'"));
            return 1;
        }
        startupTimeline.SetMetadata("sample", registeredInfo->id);
        startupTimeline.SetMetadata(
            "requestedBackend",
            std::string(GetSampleBackendName(options.common.backend)));

        SampleSceneOptions sceneOptions;
        ResolvedSampleAssets resolvedAssets;
        Diagnostics::TraceSpan resolveAssetsSpan = Diagnostics::BeginTraceSpan(
            startupTraceContext,
            "AssetResolve");
        if (!ResolveSceneOptions(
                *registeredInfo,
                options,
                GetExecutableDirectory(argc > 0 ? argv[0] : nullptr),
                sceneOptions,
                resolvedAssets,
                error))
        {
            resolveAssetsSpan.SetAttribute("result", "failed");
            std::cerr << error << "\n";
            static_cast<void>(WriteEarlyFailureAssessment(
                options.assessmentReportPath,
                sample.get(),
                registeredInfo->id,
                options.common.backend,
                "SAMPLE.ASSET.RESOLUTION_FAILED",
                "RESOURCE",
                AssessmentCheckpoints::ScenarioSetup,
                "The Sample asset selection could not be resolved.",
                error));
            return 1;
        }
        resolveAssetsSpan.SetAttribute("result", "resolved");
        resolveAssetsSpan.End();

        const bool effectiveReadyWait = options.RequiresReadinessWait();
        const SampleReadinessWaitBudget readinessWaitBudget =
            ResolveSampleReadinessWaitBudget(
                options,
                effectiveReadyWait && sceneOptions.workloadProfile.has_value()
                    ? &*sceneOptions.workloadProfile
                    : nullptr);

        Log::Initialize();
        RVX_CORE_INFO("Starting sample '{}' with requested backend '{}'",
                      registeredInfo->id,
                      GetSampleBackendName(options.common.backend));
        RVX_CORE_INFO("Resolved model asset: {}", sceneOptions.modelPath.string());
        if (!sceneOptions.environmentPath.empty())
        {
            RVX_CORE_INFO("Resolved environment asset: {}",
                          sceneOptions.environmentPath.string());
        }

        SampleRuntimeCompositionEvidence runtimeComposition;
        runtimeComposition.runtimeOnlyComposition =
            options.runtimeOnlyComposition;
        std::filesystem::path cookedResourceRoot;
        if (options.runtimeOnlyComposition)
        {
            const ResolvedSampleAsset& primaryModel = resolvedAssets.model;
            if (!primaryModel.selected || !primaryModel.cookAdmission.has_value() ||
                !primaryModel.cookAdmission->IsAccepted() ||
                !primaryModel.entry.cook.declared ||
                !primaryModel.entry.cook.packageOnly ||
                primaryModel.entry.cook.cookedRoot.empty())
            {
                std::cerr << "Runtime-only Sample execution requires an admitted "
                             "package-only primary cooked model\n";
                static_cast<void>(WriteEarlyFailureAssessment(
                    options.assessmentReportPath,
                    sample.get(),
                    registeredInfo->id,
                    options.common.backend,
                    "RESOURCE.RUNTIME_ONLY_PRIMARY_MODEL_REJECTED",
                    "RESOURCE",
                    AssessmentCheckpoints::EngineBaseline,
                    "Runtime-only Sample composition requires the primary model's "
                    "accepted cooked package.",
                    "The selected primary model did not retain an accepted CookManifest "
                    "admission receipt."));
                static_cast<void>(startupTimeline.Finalize());
                Log::Shutdown();
                return 1;
            }

            std::error_code filesystemError;
            // Registry requests are package-relative (`cooked://...`) rather
            // than catalog absolute paths.  Mount the catalog asset root so
            // every admitted package entry resolves beneath one policy root;
            // the individual CookManifest remains the admission authority.
            cookedResourceRoot = primaryModel.assetRoot.lexically_normal();
            const std::filesystem::path cookedShaderRoot =
                options.cookedShaderRoot.lexically_normal();
            if (!std::filesystem::is_directory(cookedResourceRoot,
                                               filesystemError) ||
                filesystemError)
            {
                std::cerr << "Runtime-only Sample cooked resource root is unavailable: "
                          << cookedResourceRoot.string() << "\n";
                static_cast<void>(startupTimeline.Finalize());
                Log::Shutdown();
                return 1;
            }
            filesystemError.clear();
            if (!std::filesystem::is_directory(cookedShaderRoot,
                                               filesystemError) ||
                filesystemError)
            {
                std::cerr << "Runtime-only Sample cooked shader root is unavailable: "
                          << cookedShaderRoot.string() << "\n";
                static_cast<void>(startupTimeline.Finalize());
                Log::Shutdown();
                return 1;
            }

            runtimeComposition.cookedShaderProvider = true;
            runtimeComposition.sourceShaderFallbackEnabled = false;
            runtimeComposition.cookedResourcePolicy = true;
            runtimeComposition.cookedShaderRoot = cookedShaderRoot;
            runtimeComposition.cookedResourceRoot = cookedResourceRoot;
            runtimeComposition.shaderProgramProvider = "CookedShaderArtifactV2";
        }

        EngineRuntimeDependencies engineDependencies;
        if (!m_composition->CreateEngineRuntimeDependencies(
                runtimeComposition, engineDependencies, error))
        {
            RVX_CORE_ERROR("Sample host composition could not create Engine dependencies: {}",
                           error);
            static_cast<void>(startupTimeline.Finalize());
            Log::Shutdown();
            return 1;
        }
        Engine engine(std::move(engineDependencies));
        const std::string applicationName =
            "RenderVerseX - " + registeredInfo->displayName;
        EngineConfig engineConfig;
        engineConfig.appName = applicationName.c_str();
        engineConfig.windowWidth = options.common.width;
        engineConfig.windowHeight = options.common.height;
        engineConfig.enableJobSystem = false;
        engineConfig.startupTraceContext = startupTraceContext;
        const bool benchmarkSeriesEnabled =
            !options.benchmarkFrameSeriesPath.empty();
        const bool profileSceneGI = options.sceneGI.has_value() && !options.showcaseGpuPassReportPath.empty();
        engineConfig.renderRuntime.retainGpuFrameTimingSamples =
            benchmarkSeriesEnabled;
        // Interactive tours use the same bounded preparation as an explicit
        // throughput run. Ordinary captures and serial benchmarks stay exact.
        const auto resolvedBackend = options.common.backend == RHIBackendType::Auto
            ? SelectBestBackend() : options.common.backend;
        const bool realtimeBistroDX12 = options.sampleId == "bistro-showcase" &&
            options.showcaseProfile == SampleShowcaseProfile::Realtime &&
            resolvedBackend == RHIBackendType::DX12;
        const bool continuousTour = options.showcaseTour && realtimeBistroDX12 &&
            options.renderPath == SampleRenderPath::Direct &&
            !options.HasLifetimeQualification() && !options.HasPerformanceSession();
        const bool playback = continuousTour && !options.common.frames &&
            !options.captureTickResolved && !options.common.smoke;
        const bool prepareTourAhead = continuousTour &&
            ReadEnvironmentString("RVX_SHOWCASE_PREPARE_AHEAD") == "1" &&
            (benchmarkSeriesEnabled || (options.captureWindow > 1 && options.captureTickResolved));
        const bool captureGraphSetup = benchmarkSeriesEnabled &&
            options.showcaseProfile != SampleShowcaseProfile::Legacy &&
            ReadEnvironmentString("RVX_SHOWCASE_SETUP_TIMING") == "1";
        engineConfig.renderRuntime.captureGraphSetupTiming = captureGraphSetup;
#if defined(_WIN32)
        // The Realtime DX12 showcase waits on the dedicated renderer every
        // frame. Use the same normal scheduling class for captures and play.
        engineConfig.renderRuntime.preferNormalWorkerPriority = realtimeBistroDX12 ||
            (options.showcaseProfile == SampleShowcaseProfile::Realtime &&
             options.common.backend == RHIBackendType::DX12);
        // Preserve normal OS placement unless the dedicated renderer repeatedly
        // misses the Realtime CPU budget while sampled on lower-class cores.
        if (realtimeBistroDX12)
            engineConfig.renderRuntime.performanceCoreBudgetNanoseconds = 16'670'000;
#endif
        if (captureGraphSetup)
        {
            const auto mode = ReadEnvironmentString("RVX_SHOWCASE_WORKER_OBSERVATION");
            if (mode == "performance" && engineConfig.renderRuntime.performanceCoreBudgetNanoseconds != 0)
            {
                engineConfig.renderRuntime.workerObservation = RenderWorkerObservation::PerformanceClass;
            }
            else if (mode == "normal" || mode == "default")
            {
                engineConfig.renderRuntime.workerObservation = mode == "normal"
                    ? RenderWorkerObservation::NormalPriority : RenderWorkerObservation::DefaultPriority;
            }
            else if (!mode.empty())
            {
                RVX_CORE_ERROR("Unknown or unavailable render-worker observation mode");
                static_cast<void>(startupTimeline.Finalize());
                Log::Shutdown();
                return 1;
            }
        }
        engineConfig.renderRuntime.graphicsOnlyForPassDiagnostics =
            !options.showcaseGpuPassReportPath.empty() || options.sceneGIGraphicsOnly;
        engineConfig.renderRuntime.sampleFrameMemory =
            benchmarkSeriesEnabled && options.showcaseProfile != SampleShowcaseProfile::Legacy;
        engineConfig.renderRuntime.backendType = options.common.backend;
        if (options.renderBudgetMiB)
        {
            const uint64 bytes = static_cast<uint64>(*options.renderBudgetMiB) << 20U;
            engineConfig.renderRuntime.workBudget = RenderWorkBudgetLimits{
                .io = bytes, .decoded = bytes, .queued = bytes, .staging = bytes, .device = bytes};
        }
        engineConfig.renderRuntime.swapChain.vsync = options.common.frames == 0;
        engineConfig.renderRuntime.enableValidation =
            options.common.enableValidation;
        RenderPipelineRecipe requestedRecipe{};
        RenderQualityTier requestedQuality{};
        const bool pipelineRequestMapped =
            TryMapSamplePipelineRecipe(
                sceneOptions.pipelineRecipe, requestedRecipe) &&
            TryMapSampleQualityTier(
                sceneOptions.qualityTier, requestedQuality);
        RVX_ASSERT_MSG(
            pipelineRequestMapped,
            "Resolved Sample pipeline contract must map to Render contracts");
        engineConfig.initialRenderFrameSettings.pipelineRequest.recipe =
            requestedRecipe;
        engineConfig.initialRenderFrameSettings.pipelineRequest.quality =
            requestedQuality;
        const RenderExecutionBuildIdentity validationBuildIdentity =
            ReadValidationExecutionBuildIdentity();
        engineConfig.renderRuntime.executionBuildIdentity =
            validationBuildIdentity;
        engineConfig.effectDeterministicSeed = options.deterministicSeed;
        engineConfig.renderRuntime.startupTraceContext = startupTraceContext;
        auto* window = engine.AddSubsystem<WindowSubsystem>();
        WindowConfig windowConfig;
        windowConfig.title = applicationName.c_str();
        windowConfig.width = options.common.width;
        windowConfig.height = options.common.height;
        windowConfig.decorated = !options.common.borderlessWindow;
        // Automation needs a real presentation surface while the user works.
        windowConfig.focusOnShow = options.ShouldFocusWindowOnShow();
        windowConfig.resizable = options.common.frames == 0 &&
                                 !options.HasLifetimeQualification();
        windowConfig.graphicsApi =
            options.common.backend == RHIBackendType::OpenGL
                ? WindowGraphicsApi::OpenGL
                : WindowGraphicsApi::None;
        window->SetConfig(windowConfig);

        auto* resourceSubsystem =
            engine.AddSubsystem<Resource::ResourceSubsystem>();
        Resource::ResourceManagerConfig resourceConfig;
        if (!m_composition->CreateResourceManagerConfig(
                runtimeComposition, resourceConfig, error))
        {
            RVX_CORE_ERROR("Sample host composition could not configure ResourceManager: {}",
                           error);
            static_cast<void>(startupTimeline.Finalize());
            Log::Shutdown();
            return 1;
        }
        resourceConfig.asyncThreadCount =
            std::max(resourceConfig.asyncThreadCount, 1);
        // This choice precedes the first resource publication. Keep source
        // samples, legacy fixtures and unverified loads on their original order.
        resourceConfig.useCookedRasterOrder =
            options.runtimeOnlyComposition && runtimeComposition.HasCookedOnlyShaderProvider() &&
            options.showcaseProfile != SampleShowcaseProfile::Legacy &&
            (options.sampleId == "authored-living-room" || options.sampleId == "roadside-station" ||
             options.sampleId == "rainfall-gorge" || options.sampleId == "bistro-showcase");
        resourceConfig.startupTraceContext = startupTraceContext;
        engineConfig.resourceManager = resourceConfig;
        engine.SetConfig(engineConfig);
        if (options.sceneGIGraphicsOnly)
            RVX_CORE_INFO("RVX_SCENE_GI_GRAPHICS_ONLY enabled=1");
        auto* input = engine.AddSubsystem<InputSubsystem>();
        auto* render = engine.AddSubsystem<RenderSubsystem>();

        if (!engine.Initialize() || !engine.IsInitialized())
        {
            RVX_CORE_ERROR("Failed to initialize sample engine host");
            static_cast<void>(WriteEarlyFailureAssessment(
                options.assessmentReportPath,
                sample.get(),
                registeredInfo->id,
                options.common.backend,
                "ENGINE.INITIALIZATION.FAILED",
                "ENGINE",
                AssessmentCheckpoints::EngineBaseline,
                "The Engine host failed before the baseline checkpoint.",
                "Engine::Initialize returned false."));
            static_cast<void>(startupTimeline.Finalize());
            Log::Shutdown();
            return 1;
        }
        Resource::VirtualGeometryStreamDesc geometry;
        const bool geometryRequested = !options.virtualGeometryDescriptor.empty();
        if (geometryRequested &&
            (!SampleVirtualGeometry::ReadSelection(options.virtualGeometryDescriptor, options.sampleId, geometry, error) ||
             !resourceSubsystem->ConfigureVirtualGeometry(geometry, error)))
        {
            RVX_CORE_ERROR("Cannot open selected virtual geometry: {}", error);
            engine.Shutdown();
            static_cast<void>(startupTimeline.Finalize());
            Log::Shutdown();
            return 1;
        }
        if (geometryRequested)
            temporalCapture.SelectVirtualGeometry(geometry);
        if (!JobSystem::Get().IsInitialized() ||
            JobSystem::Get().GetWorkerCount() == 0)
        {
            RVX_CORE_ERROR(
                "Product Sample host requires at least one asynchronous resource worker");
            engine.Shutdown();
            static_cast<void>(WriteEarlyFailureAssessment(
                options.assessmentReportPath,
                sample.get(),
                registeredInfo->id,
                options.common.backend,
                "RESOURCE.ASYNC_WORKER.UNAVAILABLE",
                "RESOURCE",
                AssessmentCheckpoints::EngineBaseline,
                "The Product Sample host has no asynchronous Resource worker.",
                "Core JobSystem worker count is zero."));
            static_cast<void>(startupTimeline.Finalize());
            Log::Shutdown();
            return 1;
        }

        if (window->GetWindow())
        {
            input->SetWindow(window->GetWindow());
        }

        bool setupSucceeded = false;
        bool screenshotWritten = false;
        bool pixelProbeCaptured = false;
        bool sampleReady = false;
        bool readinessFailed = false;
        bool readinessTimedOut = false;
        bool sampleValidationFailed = false;
        bool deterministicEpochActive = false;
        bool liveBistro = false;
        bool deterministicCameraApplied = false;
        uint64 deterministicTick = 0;
        uint64 captureCarryingFrameSequence = 0;
        std::unique_ptr<RenderDiagnosticsSnapshot> completedRoomGIFrame;
        std::unique_ptr<RenderDiagnosticsSnapshot> completedSceneGIFrame;
        bool sceneGIActivated = false;
        uint64 sceneGITarget = 0;
        std::string sceneGIFailure;
        uint64 captureSceneRuntimeId = 0;
        uint64 captureCameraEntityPacked = 0;
        uint64 captureSceneRevision = 0;
        uint64 captureSurfaceGeneration = 0;
        uint64 captureConfigurationRevision = 0;
        std::optional<RenderExecutionReceipt> captureExecutionReceipt{};
        bool renderQualityBundleRequestAccepted = false;
        bool renderQualityBundleCompleted = false;
        bool renderQualityBundleWritten = false;
        uint64 renderQualityBundleSubmittedFrame = 0;
        uint64 renderQualityBundleCompletedFrame = 0;
        std::optional<RenderExecutionReceipt> renderQualityBundleReceipt{};
        std::shared_ptr<const QualificationCaptureBundle>
            renderQualityCaptureBundle{};
        const bool renderQualityAttachmentSeriesRequested =
            !options.qualificationSeriesPath.empty();
        bool renderQualityAttachmentSeriesWritten = false;
        size_t renderQualityAttachmentSeriesNextTick = 0;
        std::vector<RenderQualityAttachmentSeriesTick>
            renderQualityAttachmentSeriesTicks{};
        RenderQualityAttachmentSeriesHardwareIdentity
            renderQualityAttachmentSeriesHardware{};
        RenderQualityAttachmentSeriesConfigurationIdentity
            renderQualityAttachmentSeriesConfiguration{};
        std::string renderQualityAttachmentSeriesRunId{};
        std::string renderQualityAttachmentSeriesSourceCommit{};
        std::string renderQualityAttachmentSeriesPreset{};
        std::string renderQualityBundleRenderPath{};
        std::string renderQualityBundleInstancingMode{};
        bool showcaseGpuReportPublished = false;
        uint64 sceneGIProfileStartFrame = 0;
        constexpr uint32 showcaseSessionFrames = RVX_RENDER_QUALITY_PERFORMANCE_WARMUP_SAMPLE_COUNT +
            RVX_RENDER_QUALITY_PERFORMANCE_MEASURED_SAMPLE_COUNT;
        std::vector<ShowcaseGpuPassObservation> showcasePassObservations;
        if (!options.showcaseGpuPassReportPath.empty())
        {
            showcasePassObservations.reserve(showcaseSessionFrames);
        }
        bool renderQualityPerformanceRequestAccepted = false;
        uint32 renderQualityPerformanceHostFrames = 0;
        std::optional<std::chrono::steady_clock::time_point>
            renderQualityPerformanceDeadline{};
        FrozenRenderQualityPerformanceHostProvenance
            renderQualityPerformanceHostProvenance{};
        uint32 executedFrames = 0;
        std::vector<SampleBenchmarkFrame> benchmarkFrames;
        if (benchmarkSeriesEnabled)
            benchmarkFrames.reserve(options.common.frames);
        uint64 benchmarkSurfaceGeneration = 0;
        const auto hasCompletedRequestedTicks = [&]() noexcept
        {
            if (options.captureTickResolved)
            {
                return deterministicEpochActive &&
                       deterministicTick >= options.captureTick;
            }
            if (options.sceneGI)
                return sceneGIActivated && deterministicTick >= options.common.frames;
            return executedFrames >= options.common.frames;
        };
        bool finalRenderDrainRequested = false;
        bool finalRenderDrainPresentationSubmitted = false;
        bool finalRenderDrainCaptureQueued = false;
        SampleReadiness sampleReadiness =
            SampleReadiness::Pending("Sample setup has not completed");
        std::string readinessReason;
        RenderDiagnosticsSnapshot diagnostics = render->GetDiagnosticsSnapshot();
        SampleScenarioManifest assessmentManifest = *manifest;
        SampleAssessmentContract assessmentContract =
            sample->GetAssessmentContract();
        if (!ApplyHiZReflectionQualificationProfile(
                registeredInfo->id,
                options.common.hiZReflectionQualificationProbeEnabled,
                assessmentManifest,
                assessmentContract,
                error))
        {
            std::cerr << error << "\n";
            engine.Shutdown();
            static_cast<void>(WriteEarlyFailureAssessment(
                options.assessmentReportPath,
                sample.get(),
                registeredInfo->id,
                options.common.backend,
                "SAMPLE.HIZ_REFLECTION.PROFILE_INVALID",
                "SAMPLE",
                AssessmentCheckpoints::ScenarioSetup,
                "The GFX19 Hi-Z reflection qualification profile is invalid.",
                error));
            static_cast<void>(startupTimeline.Finalize());
            Log::Shutdown();
            return 1;
        }
        if (!ValidateManifestAssessmentContract(
                assessmentManifest, assessmentContract, error))
        {
            std::cerr << error << "\n";
            engine.Shutdown();
            static_cast<void>(WriteEarlyFailureAssessment(
                options.assessmentReportPath,
                sample.get(),
                registeredInfo->id,
                options.common.backend,
                "SAMPLE.MANIFEST.CAPABILITY_MISMATCH",
                "SAMPLE",
                AssessmentCheckpoints::ScenarioSetup,
                "The Sample manifest and assessment capability contracts disagree.",
                error));
            static_cast<void>(startupTimeline.Finalize());
            Log::Shutdown();
            return 1;
        }
        const bool graphicsTimestampSupported =
            diagnostics.gpuFrameTiming.timestampFrequency != 0;
        const bool requireGpuTiming =
            options.assessmentProfile != SampleAssessmentProfile::Smoke &&
            graphicsTimestampSupported;
        ExtendAssessmentContractWithTiming(
            assessmentContract,
            options.assessmentProfile,
            graphicsTimestampSupported);
        AssessmentMetadata assessmentMetadata;
        assessmentMetadata.fingerprint.sampleId = registeredInfo->id;
        assessmentMetadata.fingerprint.sampleRevision =
            assessmentContract.revision.empty() ? "invalid"
                                                : assessmentContract.revision;
        assessmentMetadata.fingerprint.engineBuild =
            std::string(__DATE__) + 'T' + __TIME__;
        assessmentMetadata.fingerprint.backend =
            GetSampleBackendName(diagnostics.backend);
        assessmentMetadata.fingerprint.device =
            diagnostics.adapterName.empty()
                ? "unavailable"
                : diagnostics.adapterName + '|' +
                      (diagnostics.driverVersion.empty()
                           ? std::string("driver-unavailable")
                           : diagnostics.driverVersion);
        assessmentMetadata.fingerprint.renderConfiguration =
            std::string(GetSamplePipelineRecipeName(
                sceneOptions.pipelineRecipe)) + "|" +
            GetSampleRenderPathName(sceneOptions.renderPath) +
            "|" + options.common.quality + "|" +
            std::to_string(options.common.width) + "x" +
            std::to_string(options.common.height) + "|instancing=" +
            std::to_string(static_cast<uint32>(options.instancingMode)) +
            "|validation=" +
            (options.common.enableValidation ? "on" : "off");
        if (options.deferredDirectInstancing)
            assessmentMetadata.fingerprint.renderConfiguration += "|deferred-instancing=on";
        if (options.roomPointBounce)
            assessmentMetadata.fingerprint.renderConfiguration += "|room-gi-point=" + std::string(options.roomPointBounce->name);
        if (options.roomPointBounce && options.roomPointBounce->sampleLightCone)
            assessmentMetadata.fingerprint.renderConfiguration += "|room-gi-point-cone=on";
        if (options.sceneGI)
            assessmentMetadata.fingerprint.renderConfiguration += "|scene-gi=" + *options.sceneGI +
                "|scene-gi-samples=" + std::to_string(options.sceneGISamples);
        if (options.sceneGISampling.Flags())
            assessmentMetadata.fingerprint.renderConfiguration +=
                "|scene-gi-sampling=" + std::to_string(options.sceneGISampling.Flags());
        if (options.sceneGISampling.surfaceMode != RenderSceneGISurfaceMode::Disabled)
            assessmentMetadata.fingerprint.renderConfiguration +=
                std::string("|scene-gi-surface=") + GetRenderSceneGISurfaceModeName(options.sceneGISampling.surfaceMode);
        if (options.sceneGISampling.radianceMode != RenderSceneGIRadianceMode::Disabled)
            assessmentMetadata.fingerprint.renderConfiguration +=
                std::string("|scene-gi-radiance=") + GetRenderSceneGIRadianceModeName(options.sceneGISampling.radianceMode);
        if (options.sceneGISampling.adaptiveMode != RenderSceneGIAdaptiveMode::Disabled)
            assessmentMetadata.fingerprint.renderConfiguration +=
                std::string("|scene-gi-adaptive=") + GetRenderSceneGIAdaptiveModeName(options.sceneGISampling.adaptiveMode);
        if (options.roomGILights)
            assessmentMetadata.fingerprint.renderConfiguration += "|room-gi-lights=" + *options.roomGILights;
        if (options.roomGILayers)
        {
            assessmentMetadata.fingerprint.renderConfiguration += "|room-gi-layers=on";
            assessmentMetadata.fingerprint.renderConfiguration +=
                "|room-gi-samples=" + std::to_string(options.roomGISamples.value_or(4u));
            if (options.roomGISsr)
                assessmentMetadata.fingerprint.renderConfiguration += "|room-gi-ssr=on";
        }
        assessmentMetadata.fingerprint.renderConfiguration +=
            "|fixed-time=" +
            std::to_string(options.fixedTimeNumerator) + "/" +
            std::to_string(options.fixedTimeDenominator) +
            "|deterministic-seed=" +
            std::to_string(options.deterministicSeed) +
            "|capture-tick=" + std::to_string(options.captureTick) +
            "|view=" +
            (options.viewBookmarkId.empty() ? std::string("default")
                                            : options.viewBookmarkId);
        assessmentMetadata.fingerprint.renderConfiguration +=
            "|sample-manifest-v=" +
            std::to_string(m_registry.GetManifestSchemaVersion()) +
            "|sample-manifest-sha256=" +
            std::string(m_registry.GetManifestContentSha256());
        assessmentMetadata.fingerprint.renderConfiguration +=
            std::string("|assessment-profile=") +
            GetSampleAssessmentProfileName(options.assessmentProfile);
        if (options.common.hiZReflectionQualificationProbeEnabled)
        {
            assessmentMetadata.fingerprint.renderConfiguration +=
                "|feature-qualification-profile=gfx19-reflections";
            assessmentMetadata.values.emplace(
                "featureQualificationProfile", "gfx19-reflections");
        }
        if (effectiveReadyWait)
        {
            assessmentMetadata.fingerprint.renderConfiguration +=
                "|ready-timeout-ms=" +
                std::to_string(readinessWaitBudget.timeoutMs) +
                "|ready-max-frames=" +
                std::to_string(readinessWaitBudget.maximumFrames);
            assessmentMetadata.values.emplace(
                "readyTimeoutMs",
                std::to_string(readinessWaitBudget.timeoutMs));
            assessmentMetadata.values.emplace(
                "readyMaxFrames",
                std::to_string(readinessWaitBudget.maximumFrames));
        }
        if (sceneOptions.workloadProfile.has_value())
        {
            const SampleWorkloadProfile& workload =
                *sceneOptions.workloadProfile;
            const std::string workloadScale =
                GetSampleWorkloadScaleName(workload.scale);
            assessmentMetadata.fingerprint.renderConfiguration +=
                "|workload-scale=" + workloadScale +
                "|objects=" + std::to_string(workload.objectCount) +
                "|dirty=" + std::to_string(workload.dirtyObjectCount) +
                "|churn=" + std::to_string(workload.churnObjectCount) +
                "|gpu-culling-capacity=" +
                std::to_string(workload.gpuCullingCapacity);
            assessmentMetadata.values.emplace("workloadScale",
                                              workloadScale);
            assessmentMetadata.values.emplace(
                "workloadObjectCount",
                std::to_string(workload.objectCount));
            assessmentMetadata.values.emplace(
                "workloadDirtyObjectCount",
                std::to_string(workload.dirtyObjectCount));
            assessmentMetadata.values.emplace(
                "workloadChurnObjectCount",
                std::to_string(workload.churnObjectCount));
            assessmentMetadata.values.emplace(
                "workloadGpuCullingCapacity",
                std::to_string(workload.gpuCullingCapacity));
        }
        // The portable asset set is deliberately late-bound from immutable
        // owner-thread receipts after model readiness. Catalog paths and roots
        // are never used as fingerprint evidence.
        assessmentMetadata.fingerprint.assetSet.clear();
        assessmentMetadata.fingerprint.platform =
            GetAssessmentPlatformFingerprint();
        assessmentMetadata.values.emplace(
            "profile", GetSampleAssessmentProfileName(options.assessmentProfile));
        FrameworkAssessmentSession assessmentSession(
            std::move(assessmentContract), std::move(assessmentMetadata));
        std::unique_ptr<SampleLifetimeQualification> lifetimeQualification;
        std::chrono::steady_clock::time_point lifetimeReadyStart{};
        bool lifetimeReadyStarted = false;
        SampleSurfaceQualification lifetimeSurface;
        bool lifetimeReportWritten = true;
        bool resizePending = false;
        bool resizeToAlternateExtent = true;
        bool qualificationCapturePrepared = false;
        bool firstModelFramePresentedRecorded = false;
        bool assessmentActionAppliedRecorded = false;
        bool assessmentStableRecorded = false;
        uint32 pendingResizeWidth = 0;
        uint32 pendingResizeHeight = 0;
        uint32 notifiedViewportWidth = options.common.width;
        uint32 notifiedViewportHeight = options.common.height;
        SampleWorldRequirements worldRequirements =
            sample->GetWorldRequirements();
        worldRequirements.world.name = "SampleWorld";
        World* world = engine.CreateWorld(worldRequirements.world);
        SceneECS::SceneEcsRuntime* scene =
            world != nullptr ? &world->GetSceneEcsRuntime() : nullptr;
        WorldECS::WorldEcsCameraService* cameras =
            world != nullptr ? &world->GetCameraService() : nullptr;
        IWorldEcsRuntimeServices* runtimeServices =
            world != nullptr ? engine.GetWorldEcsRuntimeServices(world) : nullptr;
        const WorldECS::WorldEcsCameraRef camera =
            cameras != nullptr ? cameras->CreateMainCamera() : WorldECS::WorldEcsCameraRef{};
        if (!world || !scene || !cameras || !runtimeServices || !camera.IsValid())
        {
            error = "Failed to create the sample ECS World or active camera";
        }
        else
        {
            engine.SetActiveWorld(world);

            RenderFrameSettings renderSettings = engine.GetRenderFrameSettings();
            const SampleAssetRegistry assetRegistry =
                MakeSampleAssetRegistry(resolvedAssets,
                                        options.runtimeOnlyComposition);
            SampleModelLoader models(
                *runtimeServices,
                *scene,
                assetRegistry,
                MakeModelContentIdentityRegistry(resolvedAssets));
            SampleEnvironmentLoader environments(
                *runtimeServices,
                scene->GetSceneRuntimeId(),
                assetRegistry,
                *m_composition);
            SampleAnimationLoader animations(
                *runtimeServices,
                scene->GetSceneRuntimeId(),
                assetRegistry);
            SampleParticleEffectLoader particleEffects(
                *resourceSubsystem,
                assetRegistry);
            SampleSceneLifetimeScope sceneLifetime(*scene);
            const SceneECS::SceneEcsDiagnosticsSnapshot engineBaselineScene =
                scene->GetDiagnosticsSnapshot();
            const WorldECS::WorldEcsCameraRef engineBaselineCamera = camera;
            const Resource::IResourceDiagnosticsView& resourceDiagnosticsView =
                static_cast<const Resource::IResourceDiagnosticsView&>(
                    *resourceSubsystem);
            SampleContext context{
                *world,
                *scene,
                *runtimeServices,
                static_cast<const Resource::IResourcePublicationView&>(
                    *resourceSubsystem),
                resourceDiagnosticsView,
                *cameras,
                camera,
                renderSettings,
                input,
                models,
                environments,
                animations,
                particleEffects,
                sceneLifetime,
                sceneOptions,
                assessmentSession.GetChannel(),
            };

            // Only a root camera at a fixed showcase bookmark can stay put.
            // Track its exact generation and per-entity writes so a sample edit
            // or a new parent still goes through scene authority on this tick.
            struct BookmarkStamp
            {
                WorldECS::WorldEcsCameraRef camera;
                uint64 localVersion = 0;
                uint64 cameraVersion = 0;
                bool operator==(const BookmarkStamp&) const = default;
            };
            std::optional<BookmarkStamp> fixedBookmark;
            const auto readBookmarkStamp = [&]() -> std::optional<BookmarkStamp>
            {
                if (options.showcaseProfile == SampleShowcaseProfile::Legacy ||
                    showcaseTour != nullptr || sample->ControlsCameraPose() ||
                    options.common.ambientOcclusionQualificationProbeEnabled ||
                    !cameras->GetCamera(camera) ||
                    scene->GetTransformHierarchy().GetParent(camera.entity).IsValid())
                {
                    return std::nullopt;
                }
                const auto& registry = scene->GetRegistry();
                const uint64 local = registry.GetFragmentWriteVersion<SceneECS::LocalTransform>(camera.entity);
                const uint64 lens = registry.GetFragmentWriteVersion<SceneECS::Camera>(camera.entity);
                if (!local || !lens || local == std::numeric_limits<uint64>::max() ||
                    lens == std::numeric_limits<uint64>::max())
                {
                    return std::nullopt;
                }
                return BookmarkStamp{camera, local, lens};
            };
            // Only unbounded, live Bistro views may diverge from the manifest.
            // Keep the original bookmark immutable for exact resets and capture.
            liveBistro = options.sampleId == "bistro-showcase" &&
                selectedBookmark && input && !sample->ControlsCameraPose() &&
                options.common.frames == 0 && !options.common.smoke &&
                !options.showcaseTour && !options.fixedDeltaExplicit &&
                !options.captureTickResolved && !options.RequiresReadinessWait();
            const bool liveSceneGI = options.sceneGI.has_value() && options.common.frames == 0;
            bool firstLiveGIPresented = false;
            // A render loop with an unbounded host must not flood the latest-frame
            // mailbox. Keep one frame of overlap and let resize/close progress
            // after a bounded wait even when the surface cannot present.
            const auto liveTiming = (liveBistro || playback) && selectedBookmark
                ? ReadEnvironmentString("RVX_SHOWCASE_LIVE_TIMING") : std::string{};
            const bool traceLive = liveTiming == "paced" || (liveBistro && liveTiming == "unpaced");
            // The publication and diagnostics mailboxes can advance separately.
            // Link an applied camera to a presented frame only by its exact sequence.
            struct LiveCameraStamp
            {
                uint64 sequence = 0;
                uint64 tick = 0;
                Vec3 eye{};
            };
            LiveCameraStamp liveCamera;
            std::array<LiveCameraStamp, 8> observedCameras{};
            uint64 priorLivePublication = 0;
            uint64 observedLiveSequence = 0;
            uint64 liveSamples = 0;
            std::optional<SampleCameraBookmark> livePose;
            auto lastInput = std::chrono::steady_clock::now();
            const auto updateLivePose = [&]()
            {
                const auto now = std::chrono::steady_clock::now();
                const float dt = std::min(0.05f, std::chrono::duration<float>(now - lastInput).count());
                lastInput = now;
                if (input->IsKeyPressed(HAL::Key::R))
                {
                    livePose.reset();
                    fixedBookmark.reset();
                    return true;
                }

                float dx = 0.0f, dy = 0.0f, horizontal = 0.0f, scroll = 0.0f;
                const bool pan = input->IsMouseButtonDown(HAL::MouseButton::Middle);
                const bool look = input->IsMouseButtonDown(HAL::MouseButton::Right) ||
                                  input->IsMouseButtonDown(HAL::MouseButton::Left);
                if (pan || look)
                    input->GetMouseDelta(dx, dy);
                input->GetScrollDelta(horizontal, scroll);
                const auto axis = [input](int positive, int negative)
                {
                    return float(input->IsKeyDown(positive)) - float(input->IsKeyDown(negative));
                };
                const Vec3 move{axis(HAL::Key::D, HAL::Key::A), axis(HAL::Key::E, HAL::Key::Q),
                                axis(HAL::Key::W, HAL::Key::S)};
                if (dx == 0.0f && dy == 0.0f && scroll == 0.0f && glm::dot(move, move) == 0.0f)
                    return false;

                if (!livePose)
                    livePose = *selectedBookmark;
                auto& origin = livePose->position;
                auto& aim = livePose->target;
                Vec3 eye{origin[0], origin[1], origin[2]};
                const Vec3 direction = Vec3{aim[0], aim[1], aim[2]} - eye;
                const float distance = glm::length(direction);
                if (distance < 1e-5f)
                    return false;
                const float yaw = std::atan2(direction.x, -direction.z) + (pan ? 0.0f : dx * 0.003f);
                const float pitch = std::clamp(
                    std::asin(std::clamp(direction.y / distance, -1.0f, 1.0f)) -
                        (pan ? 0.0f : dy * 0.003f), -1.54f, 1.54f);
                const Vec3 forward{std::sin(yaw) * std::cos(pitch), std::sin(pitch),
                                   -std::cos(yaw) * std::cos(pitch)};
                const Vec3 right{std::cos(yaw), 0.0f, std::sin(yaw)};
                const Vec3 up{0.0f, 1.0f, 0.0f};
                const float speed = input->IsKeyDown(HAL::Key::LeftShift) ? 9.0f : 3.0f;
                eye += (right * move.x + up * move.y + forward * move.z) *
                       (speed * dt / std::max(1.0f, glm::length(move)));
                eye += forward * (scroll * 0.5f);
                if (pan)
                    eye += (glm::cross(right, forward) * dy - right * dx) * 0.006f;
                const Vec3 target = eye + forward * distance;
                origin = {eye.x, eye.y, eye.z};
                aim = {target.x, target.y, target.z};
                fixedBookmark.reset();
                return false;
            };
            const auto applyContractCamera =
                [&](bool markCut, std::string& outError)
            {
                if (selectedBookmark == nullptr)
                {
                    return true;
                }
                if (liveBistro && !markCut)
                    markCut = updateLivePose();
                if (!markCut && fixedBookmark && readBookmarkStamp() == fixedBookmark)
                {
                    return true;
                }
                constexpr float32 DegreesToRadians =
                    0.017453292519943295769f;
                const float32 aspect =
                    static_cast<float32>(options.common.width) /
                    static_cast<float32>(
                        std::max(options.common.height, 1u));
                const auto& pose = livePose ? *livePose : *selectedBookmark;
                Vec3 position(pose.position[0], pose.position[1], pose.position[2]);
                Vec3 target(pose.target[0], pose.target[1], pose.target[2]);
                if (showcaseTour != nullptr)
                {
                    const SampleShowcaseTourKey key = EvaluateSampleShowcaseTour(
                        showcaseTour->tour, deterministicEpochActive ? deterministicTick + 1u : 0u);
                    position += key.cameraOffset;
                    target += key.targetOffset;
                }
                if (deterministicEpochActive &&
                    options.common
                        .ambientOcclusionQualificationProbeEnabled)
                {
                    // GTAO qualification must exercise actual temporal
                    // reprojection, not merely sample a static history with a
                    // zero velocity field. Keep this path runner-owned so the
                    // manifest bookmark remains the deterministic authority.
                    const float64 seconds =
                        static_cast<float64>(deterministicTick + 1u) *
                        options.fixedDeltaSeconds;
                    position.x += static_cast<float32>(
                        std::sin(seconds * 2.0) * 0.35);
                    position.y += static_cast<float32>(
                        std::sin(seconds * 1.3) * 0.12);
                }
                if (!cameras->SetPerspective(
                        camera,
                        selectedBookmark->verticalFieldOfViewDegrees *
                            DegreesToRadians,
                        aspect,
                        selectedBookmark->nearPlane,
                        selectedBookmark->farPlane) ||
                    (!sample->ControlsCameraPose() &&
                     (!cameras->SetPose(camera, {.position = position}) ||
                      !cameras->LookAt(camera, target))) ||
                    !cameras->SetExposure(
                        camera, selectedBookmark->exposure) ||
                    (markCut && !cameras->MarkCut(camera)))
                {
                    outError = "Failed to apply Sample camera bookmark '" +
                               selectedBookmark->id + "'";
                    return false;
                }
                fixedBookmark = readBookmarkStamp();
                if (traceLive)
                {
                    liveCamera.tick = deterministicEpochActive ? deterministicTick + 1u : 0u;
                    liveCamera.eye = position;
                }
                return true;
            };

            static_cast<void>(assessmentSession.RecordCheckpoint(
                AssessmentCheckpoints::EngineBaseline));
            static_cast<void>(RecordRuntimeAssessmentSnapshot(
                assessmentSession, worldRequirements.world.features.physics,
                AssessmentCheckpoints::EngineBaseline,
                scene,
                &resourceDiagnosticsView,
                runtimeServices,
                &diagnostics,
                &engine,
                1,
                requireGpuTiming));

            Diagnostics::TraceSpan setupSpan = Diagnostics::BeginTraceSpan(
                startupTraceContext,
                "SampleSetup",
                {{"sample", registeredInfo->id}});
            static_cast<void>(assessmentSession.RecordCheckpoint(
                AssessmentCheckpoints::ActionRequested));
            setupSucceeded = sample->Setup(context, error);
            // The first live frame already needs a valid view. A presentation
            // receipt can arrive much later, or be delayed while minimized.
            if (setupSucceeded && (liveBistro || playback || liveSceneGI))
                setupSucceeded = applyContractCamera(true, error);
            if (traceLive)
                RVX_CORE_INFO("LiveBistro initial view={} pacing={}", selectedBookmark->id, liveTiming);
            setupSpan.SetAttribute("result",
                                   setupSucceeded ? "completed" : "failed");
            setupSpan.End();
            Diagnostics::RecordTraceInstant(
                startupTraceContext,
                "SetupReturned",
                {{"success", setupSucceeded}});
            context.renderSettings.instancingMode = options.instancingMode;
            context.renderSettings.deferredDirectInstancing = options.deferredDirectInstancing;
            context.renderSettings.enableVirtualGeometry = geometryRequested;
            context.renderSettings.captureGeometrySurfaces = options.captureGeometrySurfaces;
            context.renderSettings.shadows.localStudy = options.localShadowStudy;
            if (setupSucceeded && options.mediumStudy)
            {
                // Isolate the medium from the scene's surface shadows. Keep
                // the Gorge's authored profile. Other scenes receive one
                // homogeneous layer only for this explicit diagnostic.
                auto& fog = context.renderSettings.volumetricLighting;
                if (options.sampleId != "rainfall-gorge")
                {
                    const bool room = options.sampleId == "authored-living-room";
                    fog.density = room ? 0.025f : 0.008f;
                    fog.maxDistanceMeters = room ? 16.0f : 80.0f;
                    fog.anisotropy = 0.3f;
                    fog.heightFogBaseMeters = 0.0f;
                    fog.heightFogFalloffPerMeter = 0.0f;
                    fog.enableTemporalReprojection = true;
                    fog.temporalBlend = 0.90f;
                }
                const auto& mode = *options.mediumStudy;
                fog.enabled = mode != "off";
                fog.enableDirectionalShadowing = mode == "sun" || mode == "both";
                fog.enableLocalShadowing = mode == "local" || mode == "both";
            }
            if (setupSucceeded && options.displayStudy &&
                !SampleDisplayStudy::Configure(context.renderSettings.postProcess, *options.displayStudy))
            {
                error = "Unsupported post-process settings for the selected display study";
                setupSucceeded = false;
            }
            if (setupSucceeded &&
                !engine.SetRenderFrameSettings(context.renderSettings))
            {
                error = "Engine rejected sample render settings";
                setupSucceeded = false;
            }
            if (setupSucceeded &&
                engine.GetRenderFrameSettings().instancingMode !=
                    options.instancingMode)
            {
                error = "Engine did not retain the requested instancing mode";
                setupSucceeded = false;
            }

            diagnostics = render->GetDiagnosticsSnapshot();
            static_cast<void>(assessmentSession.RecordCheckpoint(
                AssessmentCheckpoints::ScenarioSetup));
            static_cast<void>(RecordRuntimeAssessmentSnapshot(
                assessmentSession, worldRequirements.world.features.physics,
                AssessmentCheckpoints::ScenarioSetup,
                scene,
                &resourceDiagnosticsView,
                runtimeServices,
                &diagnostics,
                &engine,
                1,
                requireGpuTiming));

            RuntimeFrameDriver frameDriver(engine, *render);

            // Qualification is armed immediately before the sole target Tick,
            // never at setup.  That makes its immutable recording identity
            // prove the screenshot/policy frame rather than an early warm-up
            // submission.
            const bool directRasterReadbackQualificationEnabled =
                options.common.directOpaqueRasterReadbackQualificationEnabled;
            const bool qualificationEnabled =
                options.common.gpuSceneCullingQualificationEnabled ||
                directRasterReadbackQualificationEnabled;
            const bool exposureQualificationProbeEnabled =
                options.common.exposureQualificationProbeEnabled;
            const bool ambientOcclusionQualificationProbeEnabled =
                options.common.ambientOcclusionQualificationProbeEnabled;
            const bool hiZReflectionQualificationProbeEnabled =
                options.common.hiZReflectionQualificationProbeEnabled;
            const bool toonOutlineQualificationProbeEnabled =
                options.common.toonOutlineQualificationProbeEnabled;
            const auto hasQualificationComparison =
                [directRasterReadbackQualificationEnabled](
                    const SampleRenderDiagnostics& value)
            {
                return directRasterReadbackQualificationEnabled
                    ? HasDirectRasterReadbackQualificationComparison(value)
                    : HasGPUSceneCullingQualificationComparison(value);
            };
            const auto qualificationMatchesTargetFrame =
                [directRasterReadbackQualificationEnabled](
                    const SampleRenderDiagnostics& value, uint64 target)
            {
                return directRasterReadbackQualificationEnabled
                    ? DirectRasterReadbackQualificationMatchesFrame(value, target)
                    : RequiredGPUCullingQualificationMatchesFrame(value, target);
            };
            const auto hasQualificationMatch =
                [directRasterReadbackQualificationEnabled](
                    const SampleRenderDiagnostics& value)
            {
                return directRasterReadbackQualificationEnabled
                    ? HasDirectRasterReadbackQualificationMatch(value)
                    : HasMatchedGPUSceneCullingQualification(value);
            };
            const auto requestQualification =
                [render, directRasterReadbackQualificationEnabled]()
            {
                return directRasterReadbackQualificationEnabled
                    ? render->RequestDirectOpaqueRasterReadbackQualificationCapture()
                    : render->RequestGPUSceneCullingQualificationCapture();
            };
            const auto hasExposureProbeForTarget =
                [](const RenderDiagnosticsSnapshot& value, uint64 target)
            {
                const RenderExecutionReceipt& receipt =
                    value.frameFeatures.executionReceipt;
                return receipt.IsStructurallyValid() && receipt.available &&
                       receipt.presented && receipt.succeeded &&
                       receipt.frameIdentity.frameSequence == target &&
                       receipt.postProcess.exposureProbeRequested &&
                       receipt.postProcess.exposureProbeReady &&
                       receipt.postProcess.exposureHistoryCandidateProduced &&
                       receipt.postProcess.exposureHistoryCommitted &&
                       !receipt.postProcess.exposureHistoryAbandoned;
            };
            const auto hasAmbientOcclusionProbeForTarget =
                [](const RenderDiagnosticsSnapshot& value, uint64 target)
            {
                const RenderExecutionReceipt& receipt =
                    value.frameFeatures.executionReceipt;
                const RenderAmbientOcclusionExecutionReceipt& ambientOcclusion =
                    receipt.ambientOcclusion;
                const bool nonNeutralProbe =
                    ambientOcclusion.probeSampleCount != 0 &&
                    ambientOcclusion.probeOccludedSampleCount != 0 &&
                    ambientOcclusion.probeOccludedSampleCount <
                        ambientOcclusion.probeSampleCount &&
                    std::isfinite(ambientOcclusion.probeMinVisibility) &&
                    std::isfinite(ambientOcclusion.probeMeanVisibility) &&
                    std::isfinite(ambientOcclusion.probeMaxVisibility) &&
                    ambientOcclusion.probeMinVisibility >= 0.0f &&
                    ambientOcclusion.probeMinVisibility < 1.0f &&
                    ambientOcclusion.probeMeanVisibility >=
                        ambientOcclusion.probeMinVisibility &&
                    ambientOcclusion.probeMeanVisibility < 1.0f &&
                    ambientOcclusion.probeMaxVisibility >=
                        ambientOcclusion.probeMeanVisibility &&
                    ambientOcclusion.probeMaxVisibility <= 1.0f;
                return receipt.IsStructurallyValid() && receipt.available &&
                       receipt.presented && receipt.succeeded &&
                       receipt.frameIdentity.frameSequence == target &&
                       ambientOcclusion.IsStructurallyValid() &&
                       ambientOcclusion.executed &&
                       ambientOcclusion.outputFormat == RHIFormat::R8_UNORM &&
                       ambientOcclusion.probeRequested &&
                       ambientOcclusion.probeReady &&
                       ambientOcclusion.historyAvailableBefore &&
                       ambientOcclusion.historySampled &&
                       ambientOcclusion.velocityInputReady &&
                       ambientOcclusion.velocityProducerExecuted &&
                       ambientOcclusion.velocityFieldIdentity != 0 &&
                       ambientOcclusion.motionReprojectionUsed &&
                       ambientOcclusion.viewProjectionMotionObserved &&
                       ambientOcclusion.historyCandidateProduced &&
                       ambientOcclusion.historyCommitted &&
                       !ambientOcclusion.historyAbandoned &&
                       ambientOcclusion.historyResetReasons ==
                           RenderHistoryResetReason::None &&
                       ambientOcclusion.lightingConsumerExecuted &&
                       ambientOcclusion.aoFieldContentHash != 0 &&
                       ambientOcclusion.aoFieldContentHash ==
                           ambientOcclusion.lightingAOFieldContentHash &&
                       ambientOcclusion.consumerMask == 0x7u &&
                       !ambientOcclusion.fallbackUsed && nonNeutralProbe;
            };
            const auto hasToonOutlineProbeForTarget =
                [](const RenderDiagnosticsSnapshot& value, uint64 target)
            {
                return EvaluateSampleToonOutlineQualificationTarget(
                           value, target)
                    .IsReady();
            };
            const auto hasHiZReflectionProbeForTarget =
                [](const RenderDiagnosticsSnapshot& value, uint64 target)
            {
                const RenderExecutionReceipt& receipt =
                    value.frameFeatures.hiZReflectionQualificationReceipt;
                const RenderReflectionDiagnostics& reflection =
                    value.frameFeatures.hiZReflectionQualification;
                return receipt.IsStructurallyValid() && receipt.available &&
                       receipt.presented && receipt.succeeded &&
                       receipt.frameIdentity.frameSequence == target &&
                       reflection.available && reflection.graphExecutionFinalized &&
                       reflection.frameSequence == target &&
                       reflection.requested && reflection.supported &&
                       reflection.scheduled && reflection.executed &&
                       reflection.hiZBuilt && reflection.globalIBLReady &&
                       reflection.fallbackChainResolved &&
                       reflection.screenSpaceRequested &&
                       reflection.screenSpaceTraceInputsReady &&
                       reflection.screenSpaceTraceScheduled &&
                       reflection.screenSpaceApplied &&
                       reflection.probesApplied &&
                       reflection.readyProbeCount != 0 &&
                       reflection.reflectionRouteEvidenceReady &&
                       reflection.routeMaskRadianceSchemaVersion == 1 &&
                       reflection.localProbeRadianceQualified &&
                       reflection.globalIBLRadianceQualified &&
                       reflection.hiZMipCount != 0 &&
                       reflection.hiZGraphPassCount == reflection.hiZMipCount &&
                       reflection.traceGraphPassCount == 1 &&
                       reflection.resolveGraphPassCount == 1 &&
                       reflection.reflectionPlanIdentity != 0 &&
                       reflection.lightingPlanIdentity != 0 &&
                       reflection.configurationIdentity != 0 &&
                       reflection.pipelineIdentity != 0 &&
                       reflection.depthPyramidIdentity != 0 &&
                       reflection.reflectionSurfaceIdentity != 0 &&
                       reflection.exposureStateContentHash != 0 &&
                       reflection.screenSpaceHitPixelCount != 0 &&
                       reflection.localProbePixelCount != 0 &&
                       reflection.globalIBLPixelCount != 0 &&
                       reflection.reflectionReadbackSampleCount != 0 &&
                       reflection.reflectionRouteSampleCount != 0 &&
                       reflection.screenSpaceHitPixelCount +
                               reflection.localProbePixelCount +
                               reflection.globalIBLPixelCount ==
                           reflection.reflectionRouteSampleCount &&
                       reflection.backgroundPixelCount +
                               reflection.nonReflectivePixelCount +
                               reflection.reflectionRouteSampleCount ==
                           reflection.reflectionReadbackSampleCount &&
                       reflection.fallbackReason.empty();
            };
            const auto hasHiZReflectionCopyPassForTarget =
                [](const RenderDiagnosticsSnapshot& value, uint64 target)
            {
                const RenderExecutionReceipt& receipt =
                    value.frameFeatures.executionReceipt;
                if (!receipt.IsStructurallyValid() || !receipt.available ||
                    receipt.frameIdentity.frameSequence != target)
                {
                    return false;
                }
                const auto reflectionFeature = std::find_if(
                    receipt.features.begin(),
                    receipt.features.end(),
                    [](const RenderFeatureExecutionReceipt& feature)
                    {
                        return feature.featureId ==
                            BuiltinRenderFeatureIds::ReflectionResolve;
                    });
                return reflectionFeature != receipt.features.end() &&
                       std::find(reflectionFeature->graphPassNames.begin(),
                                 reflectionFeature->graphPassNames.end(),
                                 "SSRQualificationRouteMaskCopy") !=
                           reflectionFeature->graphPassNames.end();
            };
            bool gpuSceneCullingQualificationRequestAccepted =
                !qualificationEnabled;
            bool exposureQualificationProbeRequestAccepted =
                !exposureQualificationProbeEnabled;
            bool ambientOcclusionQualificationProbeRequestAccepted =
                !ambientOcclusionQualificationProbeEnabled;
            bool hiZReflectionQualificationProbeRequestAccepted =
                !hiZReflectionQualificationProbeEnabled;
            bool toonOutlineQualificationProbeRequestAccepted =
                !toonOutlineQualificationProbeEnabled;
            uint64 gpuSceneCullingQualificationTargetFrameSequence = 0;
            uint64 gpuSceneCullingQualificationTargetPublishedSequence = 0;
            uint64 gpuSceneCullingQualificationTargetSubmittedSequence = 0;
            uint64 gpuSceneCullingQualificationTargetPresentedSequence = 0;
            uint64 exposureQualificationProbeTargetFrameSequence = 0;
            uint64 ambientOcclusionQualificationProbeTargetFrameSequence = 0;
            uint64 hiZReflectionQualificationProbeTargetFrameSequence = 0;
            uint64 toonOutlineQualificationProbeTargetFrameSequence = 0;

            if (setupSucceeded)
            {
                if (options.HasLifetimeQualification())
                {
                    SampleLifetimeQualificationMetadata metadata;
                    metadata.sampleName = registeredInfo->id;
                    metadata.assetId = sceneOptions.assetId;
                    metadata.backend = options.common.backend;
                    metadata.renderPath =
                        GetSampleRenderPathName(sceneOptions.renderPath);
                    metadata.width = options.common.width;
                    metadata.height = options.common.height;
                    metadata.deterministicOrbit =
                        options.deterministicCameraOrbit;
                    lifetimeQualification =
                        std::make_unique<SampleLifetimeQualification>(
                            options.lifetimeConfig,
                            std::move(metadata));
                }
                auto readinessDeadline =
                    std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(readinessWaitBudget.timeoutMs);
                // Only freeze requested screenshots and the last timing sample.
                // Ordinary benchmark frames never wait on the GI readback fence.
                const auto finishSceneGI = [&](uint64 target, bool capture)
                {
                    sceneGITarget = target;
                    const bool lit = *options.sceneGI == "lit";
                    const uint32 samplingFlags = options.sceneGISampling.Flags();
                    const auto surfaceMode = options.sceneGISampling.surfaceMode;
                    const auto radianceMode = options.sceneGISampling.radianceMode;
                    const auto adaptiveMode = options.sceneGISampling.adaptiveMode;
                    while (ValidateSceneGIFrame(diagnostics, target, lit, samplingFlags, surfaceMode, radianceMode,
                                                adaptiveMode, SceneGIFrameCheck::Presentation, sceneGIFailure))
                    {
                        const auto& gi = diagnostics.frameFeatures.diffuseGI;
                        const auto& failure = diagnostics.lastFailure;
                        if (capture && (diagnostics.lastCapture.frameSequence != target ||
                            (options.sceneGISampling.gatherProbes &&
                             (diagnostics.lastCapture.width != diagnostics.surfaceWidth ||
                              diagnostics.lastCapture.height != diagnostics.surfaceHeight))))
                        {
                            sceneGIFailure = "Scene GI screenshot does not match the target presentation";
                            break;
                        }
                        if (gi.completed && gi.frameSequence == target)
                        {
                            static_cast<void>(ValidateSceneGIFrame(
                                diagnostics, target, lit, samplingFlags, surfaceMode, radianceMode,
                                adaptiveMode, SceneGIFrameCheck::Readback, sceneGIFailure));
                            break;
                        }
                        if (gi.frameSequence > target || engine.ShouldShutdown() ||
                            diagnostics.lifecycle == RenderLifecycleState::Failed ||
                            (failure.available && failure.runtime.resultClass >= RenderResultClass::FrameFatal))
                        {
                            sceneGIFailure = "Scene GI lost its pending readback for frame " + std::to_string(target);
                            break;
                        }
                        if (std::chrono::steady_clock::now() >= readinessDeadline)
                        {
                            readinessTimedOut = true;
                            sceneGIFailure = "Scene GI completion timed out at frame " + std::to_string(target);
                            break;
                        }
                        diagnostics = frameDriver.PumpRenderProgressOnce();
                        std::this_thread::yield();
                    }
                    completedSceneGIFrame = std::make_unique<RenderDiagnosticsSnapshot>(diagnostics);
                    return sceneGIFailure.empty();
                };
                const bool completeGIHistory = RequiresSceneGIWindowCompletion(options);
                uint64 completedHistoryTicks = 0;
                uint64 lastGIHistoryFrame = 0;
                std::optional<PreparedTourTick> prepared;
                bool drainingPlayback = false;
                bool retriedPreReadyPresentation = false;
                while (!engine.ShouldShutdown())
                {
                    using HostClock = std::chrono::steady_clock;
                    const auto hostNow = [captureGraphSetup]()
                    {
                        return captureGraphSetup ? HostClock::now() : HostClock::time_point{};
                    };
                    const auto hostElapsed = [&](HostClock::time_point start) -> uint64
                    {
                        return static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                            hostNow() - start).count());
                    };
                    if ((liveBistro || playback || liveSceneGI) && window->GetWindow())
                    {
                        const auto surface = window->CaptureRenderSurface();
                        if (!surface.width || !surface.height)
                        {
                            window->Tick(0.0f);
                            if (window->ShouldClose())
                                engine.RequestShutdown();
                            priorLivePublication = 0;
                            drainingPlayback = false;
                            lastInput = HostClock::now();
                            std::this_thread::sleep_for(std::chrono::milliseconds(16));
                            continue;
                        }
                    }
                    if (drainingPlayback)
                    {
                        // A slow Present is not evidence that the previous
                        // publication can be replaced. Pump events and observe
                        // its exact outcome without advancing the tour again.
                        window->Tick(0.0f);
                        if (window->ShouldClose())
                        {
                            engine.RequestShutdown();
                            break;
                        }
                        RuntimeFrameWaitRequest drain;
                        drain.minimumPublishedSequence = priorLivePublication;
                        drain.minimumSubmittedSequence = priorLivePublication;
                        drain.minimumPresentedSequence = priorLivePublication;
                        drain.requireExactPresentation = true;
                        drain.timeout = std::chrono::milliseconds(16);
                        ConfigureFrameWaitPolicy(true, sampleDeltaTime, drain);
                        const auto outcome = frameDriver.WaitFor(drain);
                        if (outcome.code == RuntimeFrameWaitCode::TimedOut ||
                            outcome.code == RuntimeFrameWaitCode::TickBudgetExceeded)
                            continue;
                        if (!outcome.Reached() &&
                            outcome.code != RuntimeFrameWaitCode::TargetPresentationSkipped &&
                            outcome.code != RuntimeFrameWaitCode::SurfaceSuspended)
                        {
                            error = "Tour could not drain its prior presentation";
                            engine.RequestShutdown();
                            break;
                        }
                        diagnostics = outcome.diagnostics;
                        priorLivePublication = 0;
                        drainingPlayback = false;
                    }
                    const auto ahead = std::exchange(prepared, std::nullopt);
                    const auto hostBegin = ahead ? ahead->begin : hostNow();
                    std::optional<EngineRenderRuntimeDiagnostics> presentedEngine;
                    uint64 hostWaitNs = 0;
                    if (input->IsKeyPressed(HAL::Key::Escape))
                    {
                        engine.RequestShutdown();
                        break;
                    }

                    if (options.HasPerformanceSession() &&
                        renderQualityPerformanceRequestAccepted)
                    {
                        const RenderQualityPerformanceDiagnostics& performance =
                            diagnostics.qualityPerformance;
                        if (performance.session.state ==
                            RenderQualityPerformanceSessionState::Rejected)
                        {
                            error = "GFX24 performance session failed: " +
                                std::string(GetRenderQualityPerformanceFailureName(
                                    performance.session.failure));
                            if (!performance.session.diagnostic.empty())
                            {
                                error += ": " + performance.session.diagnostic;
                            }
                            engine.RequestShutdown();
                            break;
                        }
                        if (performance.session.state ==
                            RenderQualityPerformanceSessionState::Completed)
                        {
                            if (!performance.completedEvidence)
                            {
                                error =
                                    "GFX24 performance session completed without immutable evidence";
                                engine.RequestShutdown();
                                break;
                            }

                            if (!options.showcaseGpuPassReportPath.empty())
                            {
                                // The GI completion pump may replace diagnostics. Keep the immutable timing
                                // evidence alive and join its last measured source before publishing either report.
                                const auto evidence = performance.completedEvidence;
                                if (profileSceneGI)
                                {
                                    if (!evidence->IsComplete() || showcasePassObservations.size() != showcaseSessionFrames ||
                                        renderQualityPerformanceHostFrames != showcaseSessionFrames)
                                    {
                                        error = "Scene GI profiling lost warm-up or measured presentations";
                                        engine.RequestShutdown();
                                        break;
                                    }
                                    const auto& last = evidence->samples.back().binding;
                                    const uint64 source = last.frameIdentity.frameSequence;
                                    if (!source || source != showcasePassObservations.back().sourceFrameSequence ||
                                        diagnostics.lastPublishedFrameSequence != source ||
                                        !finishSceneGI(source, false) ||
                                        diagnostics.frameFeatures.executionReceipt.frameIdentity != last.frameIdentity ||
                                        diagnostics.frameFeatures.executionReceipt.viewIdentity != last.viewIdentity ||
                                        !diagnostics.frameFeatures.executionReceipt.IsStructurallyValid())
                                    {
                                        if (sceneGIFailure.empty())
                                            sceneGIFailure = "Scene GI profiling lost its last measured GPU source";
                                        error = sceneGIFailure;
                                        engine.RequestShutdown();
                                        break;
                                    }
                                }
                                const auto& measuredGI = diagnostics.frameFeatures.diffuseGI.sceneGI;
                                const auto measuredSurfaceMode =
                                    profileSceneGI && measuredGI && measuredGI->sampling && measuredGI->sampling->surfaceCache
                                        ? measuredGI->sampling->surfaceCache->mode : RenderSceneGISurfaceMode::Disabled;
                                const auto measuredRadianceMode =
                                    profileSceneGI && measuredGI && measuredGI->sampling && measuredGI->sampling->radianceCache
                                        ? measuredGI->sampling->radianceCache->mode : RenderSceneGIRadianceMode::Disabled;
                                const auto measuredAdaptiveMode =
                                    profileSceneGI && measuredGI && measuredGI->sampling && measuredGI->sampling->adaptive
                                        ? measuredGI->sampling->adaptive->mode : RenderSceneGIAdaptiveMode::Disabled;
                                const auto& host = renderQualityPerformanceHostProvenance;
                                const ShowcaseGpuPassIdentity identity{
                                    .outputPath = options.showcaseGpuPassReportPath,
                                    .runId = host.runId,
                                    .sample = options.sampleId,
                                    .view = options.viewBookmarkId,
                                    .backend = GetSampleBackendName(diagnostics.backend),
                                    .adapterName = host.adapterName,
                                    .driverVersion = host.driverVersion,
                                    .osBuild = host.osBuild,
                                    .capabilityHash = host.capabilityHash,
                                    .manifestSha256 = std::string(m_registry.GetManifestContentSha256()),
                                    .pipeline = GetSamplePipelineRecipeName(sceneOptions.pipelineRecipe),
                                    .showcaseProfile = GetSampleShowcaseProfileName(options.showcaseProfile),
                                    .renderPath = GetSampleRenderPathName(sceneOptions.renderPath),
                                    .width = options.common.width,
                                    .height = options.common.height,
                                    .seed = options.deterministicSeed,
                                    .fixedNumerator = options.fixedTimeNumerator,
                                    .fixedDenominator = options.fixedTimeDenominator,
                                    .startTick = options.captureTick,
                                    .sceneGI = options.sceneGI.value_or(""),
                                    .sceneGISamples = options.sceneGI ? options.sceneGISamples : 0u,
                                    .sceneGISamplingFlags = options.sceneGI ? options.sceneGISampling.Flags() : 0u,
                                    .sceneGISurfaceMode = measuredSurfaceMode,
                                    .sceneGIRadianceMode = measuredRadianceMode,
                                    .sceneGIAdaptiveMode = measuredAdaptiveMode,
                                };
                                if (!WriteShowcaseGpuPassReport(identity, *evidence,
                                                                showcasePassObservations, error))
                                {
                                    if (error.empty())
                                        error = "Failed to write showcase GPU pass diagnostics";
                                    engine.RequestShutdown();
                                    break;
                                }
                                showcaseGpuReportPublished = true;
                                engine.RequestShutdown();
                                continue;
                            }

                            RenderQualityPerformanceWriteRequest writeRequest;
                            if (!BuildRenderQualityPerformanceWriteRequest(
                                    *performance.completedEvidence,
                                    renderQualityPerformanceHostProvenance,
                                    options,
                                    *manifest,
                                    writeRequest,
                                    &error))
                            {
                                engine.RequestShutdown();
                                break;
                            }
                            RenderQualityPerformanceWriteResult writeResult;
                            if (!WriteRenderQualityPerformanceReport(
                                    writeRequest, writeResult, &error))
                            {
                                if (error.empty())
                                {
                                    error =
                                        "Failed to publish GFX24 performance evidence";
                                }
                                engine.RequestShutdown();
                                break;
                            }
                            std::error_code expectedError;
                            std::error_code actualError;
                            const std::filesystem::path expected =
                                std::filesystem::weakly_canonical(
                                    options.qualificationPerformancePath,
                                    expectedError);
                            const std::filesystem::path actual =
                                std::filesystem::weakly_canonical(
                                    writeResult.reportPath,
                                    actualError);
                            if (expectedError || actualError || expected != actual)
                            {
                                error =
                                    "GFX24 performance writer published an unexpected report path";
                                engine.RequestShutdown();
                                break;
                            }
                            engine.RequestShutdown();
                            continue;
                        }

                        if (!renderQualityPerformanceDeadline.has_value() ||
                            std::chrono::steady_clock::now() >=
                                *renderQualityPerformanceDeadline)
                        {
                            readinessTimedOut = true;
                            error =
                                "GFX24 performance session exceeded the readiness deadline";
                            engine.RequestShutdown();
                            break;
                        }
                        if (performance.session.state == RenderQualityPerformanceSessionState::Draining ||
                            (profileSceneGI && showcasePassObservations.size() == showcaseSessionFrames))
                        {
                            // All 60 warm-up and 300 measured submissions are
                            // already fixed. Draining must not publish another
                            // Engine frame that could alter the session data.
                            diagnostics = frameDriver.PumpRenderProgressOnce();
                            continue;
                        }
                        if (renderQualityPerformanceHostFrames >=
                            readinessWaitBudget.maximumFrames)
                        {
                            error =
                                "GFX24 performance session exceeded its finite host frame budget";
                            engine.RequestShutdown();
                            break;
                        }
                    }

                    if (toonOutlineQualificationProbeEnabled &&
                        toonOutlineQualificationProbeRequestAccepted)
                    {
                        const RenderToonOutlineQualificationRequestResult
                            admission = render
                                ->GetToonOutlineQualificationProbeRequestResult();
                        if (admission.IsRejected())
                        {
                            toonOutlineQualificationProbeRequestAccepted =
                                false;
                            error = admission.diagnostic != nullptr &&
                                    admission.diagnostic[0] != '\0'
                                ? admission.diagnostic
                                : "Render owner rejected the Toon-outline qualification probe";
                            engine.RequestShutdown();
                            break;
                        }
                    }

                    if (hiZReflectionQualificationProbeEnabled &&
                        hiZReflectionQualificationProbeRequestAccepted)
                    {
                        const RenderHiZReflectionQualificationRequestResult
                            admission = render
                                ->GetHiZReflectionQualificationProbeRequestResult();
                        if (admission.IsRejected())
                        {
                            hiZReflectionQualificationProbeRequestAccepted =
                                false;
                            error = admission.diagnostic != nullptr &&
                                    admission.diagnostic[0] != '\0'
                                ? admission.diagnostic
                                : "Render owner rejected the Hi-Z reflection qualification probe";
                            engine.RequestShutdown();
                            break;
                        }
                    }

                    if (exposureQualificationProbeEnabled &&
                        exposureQualificationProbeTargetFrameSequence != 0 &&
                        !finalRenderDrainRequested)
                    {
                        // The target image already presented. Poll only the
                        // Render owner until its explicit probe completion
                        // supplements that exact frame's immutable receipt.
                        if (std::chrono::steady_clock::now() >= readinessDeadline)
                        {
                            readinessTimedOut = true;
                            error =
                                "Exposure qualification probe did not complete for the final target frame";
                            engine.RequestShutdown();
                            break;
                        }
                        diagnostics = frameDriver.PumpRenderProgressOnce();
                        const SampleRenderDiagnostics completionDiagnostics =
                            MakeSampleRenderDiagnostics(diagnostics, engine);
                        sample->ObserveDiagnostics(completionDiagnostics,
                                                   context.assessment);
                        if (hasExposureProbeForTarget(
                                diagnostics,
                                exposureQualificationProbeTargetFrameSequence))
                        {
                            captureExecutionReceipt =
                                diagnostics.frameFeatures.executionReceipt;
                            engine.RequestShutdown();
                        }
                        continue;
                    }

                    if (ambientOcclusionQualificationProbeEnabled &&
                        ambientOcclusionQualificationProbeTargetFrameSequence != 0 &&
                        !finalRenderDrainRequested)
                    {
                        // GTAO uses the same target-frame discipline as the
                        // exposure probe: after presentation, progress only
                        // the Render owner until its immutable receipt is
                        // supplemented by the explicit probe result.
                        if (std::chrono::steady_clock::now() >= readinessDeadline)
                        {
                            readinessTimedOut = true;
                            error =
                                "Ambient-occlusion qualification probe did not complete for the final target frame";
                            engine.RequestShutdown();
                            break;
                        }
                        diagnostics = frameDriver.PumpRenderProgressOnce();
                        const SampleRenderDiagnostics completionDiagnostics =
                            MakeSampleRenderDiagnostics(diagnostics, engine);
                        sample->ObserveDiagnostics(completionDiagnostics,
                                                   context.assessment);
                        if (hasAmbientOcclusionProbeForTarget(
                                diagnostics,
                                ambientOcclusionQualificationProbeTargetFrameSequence))
                        {
                            captureExecutionReceipt =
                                diagnostics.frameFeatures.executionReceipt;
                            engine.RequestShutdown();
                        }
                        continue;
                    }

                    if (hiZReflectionQualificationProbeEnabled &&
                        hiZReflectionQualificationProbeTargetFrameSequence != 0 &&
                        !finalRenderDrainRequested)
                    {
                        // Route-mask completion belongs to the already
                        // presented source frame. Progress only the Render
                        // owner while the physical copy fence resolves.
                        if (std::chrono::steady_clock::now() >= readinessDeadline)
                        {
                            readinessTimedOut = true;
                            error =
                                "Hi-Z reflection qualification probe did not complete for the final target frame";
                            engine.RequestShutdown();
                            break;
                        }
                        diagnostics = frameDriver.PumpRenderProgressOnce();
                        const SampleRenderDiagnostics completionDiagnostics =
                            MakeSampleRenderDiagnostics(diagnostics, engine);
                        sample->ObserveDiagnostics(completionDiagnostics,
                                                   context.assessment);
                        if (hasHiZReflectionProbeForTarget(
                                diagnostics,
                                hiZReflectionQualificationProbeTargetFrameSequence))
                        {
                            captureExecutionReceipt =
                                diagnostics.frameFeatures
                                    .hiZReflectionQualificationReceipt;
                            engine.RequestShutdown();
                        }
                        continue;
                    }

                    if (toonOutlineQualificationProbeEnabled &&
                        toonOutlineQualificationProbeTargetFrameSequence != 0 &&
                        !finalRenderDrainRequested)
                    {
                        // The verifier belongs to the already-presented target
                        // frame. Progress only the Render owner so a replacement
                        // frame cannot steal its immutable receipt identity.
                        if (std::chrono::steady_clock::now() >= readinessDeadline)
                        {
                            readinessTimedOut = true;
                            error =
                                "Toon-outline qualification probe did not complete for the final target frame";
                            engine.RequestShutdown();
                            break;
                        }
                        diagnostics = frameDriver.PumpRenderProgressOnce();
                        const SampleRenderDiagnostics completionDiagnostics =
                            MakeSampleRenderDiagnostics(diagnostics, engine);
                        sample->ObserveDiagnostics(completionDiagnostics,
                                                   context.assessment);
                        const auto targetEvaluation =
                            EvaluateSampleToonOutlineQualificationTarget(
                                diagnostics,
                                toonOutlineQualificationProbeTargetFrameSequence);
                        if (targetEvaluation.IsReady())
                        {
                            captureExecutionReceipt =
                                diagnostics.frameFeatures.executionReceipt;
                            engine.RequestShutdown();
                        }
                        else if (targetEvaluation.IsFailed())
                        {
                            error = targetEvaluation.diagnostic.empty()
                                ? "Toon-outline qualification failed for the final target frame"
                                : targetEvaluation.diagnostic;
                            engine.RequestShutdown();
                            break;
                        }
                        continue;
                    }

                    if (qualificationEnabled &&
                        gpuSceneCullingQualificationTargetFrameSequence != 0 &&
                        !finalRenderDrainRequested)
                    {
                        // The target has presented.  Its post-fence evidence
                        // must now drain on the Render owner only: a further
                        // Engine/sample tick could publish a replacement frame
                        // and detach qualification from the final image.
                        if (std::chrono::steady_clock::now() >= readinessDeadline)
                        {
                            readinessTimedOut = true;
                            error = directRasterReadbackQualificationEnabled
                                ? "Direct Opaque raster readback qualification completion did not arrive for the final target frame"
                                : "GPUScene culling qualification completion did not arrive for the final target frame";
                            engine.RequestShutdown();
                            break;
                        }
                        diagnostics = frameDriver.PumpRenderProgressOnce();
                        const SampleRenderDiagnostics completionDiagnostics =
                            MakeSampleRenderDiagnostics(diagnostics, engine);
                        sample->ObserveDiagnostics(completionDiagnostics,
                                                   context.assessment);
                        if (hasQualificationComparison(completionDiagnostics) &&
                            qualificationMatchesTargetFrame(completionDiagnostics,
                                gpuSceneCullingQualificationTargetFrameSequence))
                        {
                            engine.RequestShutdown();
                        }
                        continue;
                    }

                    if (finalRenderDrainRequested)
                    {
                        constexpr uint64 FinalDrainCaptureRequestId = 2;
                        if (!finalRenderDrainPresentationSubmitted)
                        {
                            const auto drainStart =
                                std::chrono::steady_clock::now();
                            if (drainStart >= readinessDeadline)
                            {
                                readinessTimedOut = true;
                                error =
                                    "Sample readiness wait expired before its final render drain presentation";
                                engine.RequestShutdown();
                                break;
                            }

                            if (!options.common.screenshotPath.empty() ||
                                options.common.pixelProbeEnabled)
                            {
                                RenderFrameCaptureRequest captureRequest;
                                captureRequest.requestId =
                                    FinalDrainCaptureRequestId;
                                captureRequest.kind =
                                    RenderFrameCaptureKind::Color;
                                captureRequest.width = options.common.width;
                                captureRequest.height = options.common.height;
                                captureRequest.includeAlpha = false;
                                captureRequest.pixelProbeEnabled =
                                    options.common.pixelProbeEnabled;
                                captureRequest.pixelProbeX =
                                    options.common.pixelProbeX;
                                captureRequest.pixelProbeY =
                                    options.common.pixelProbeY;
                                finalRenderDrainCaptureQueued =
                                    engine.RequestRenderFrameCapture(
                                        captureRequest);
                                if (!finalRenderDrainCaptureQueued)
                                {
                                    error =
                                        "Failed to queue the final render-drain capture";
                                    engine.RequestShutdown();
                                    break;
                                }
                            }

                            if (qualificationEnabled)
                            {
                                gpuSceneCullingQualificationRequestAccepted =
                                    requestQualification();
                                if (!gpuSceneCullingQualificationRequestAccepted)
                                {
                                    error = directRasterReadbackQualificationEnabled
                                        ? "Render runtime rejected final Direct Opaque raster readback qualification capture"
                                        : "Render runtime rejected final GPUScene culling qualification capture";
                                    engine.RequestShutdown();
                                    break;
                                }
                            }

                            const uint64 publishedBeforeFinalTick =
                                diagnostics.lastPublishedFrameSequence;
                            // This is the final Engine tick in the protocol.
                            // It publishes the capture-carrying frame, after
                            // which all progress is owner-side completion work.
                            diagnostics = frameDriver.TickOnce(sampleDeltaTime);
                            ++executedFrames;
                            if (deterministicEpochActive)
                            {
                                ++deterministicTick;
                            }

                            RuntimeFrameWaitRequest presentationRequest;
                            const uint64 finalPresentationSequence =
                                ResolveFrameWaitTargetSequence(
                                    publishedBeforeFinalTick,
                                    diagnostics.lastPublishedFrameSequence);
                            presentationRequest.minimumPublishedSequence =
                                finalPresentationSequence;
                            presentationRequest.minimumSubmittedSequence =
                                finalPresentationSequence;
                            presentationRequest.minimumPresentedSequence =
                                finalPresentationSequence;
                            presentationRequest.requireExactPresentation = true;
                            presentationRequest.captureRequestId =
                                finalRenderDrainCaptureQueued
                                    ? FinalDrainCaptureRequestId
                                    : 0;
                            // The outer final tick can still be pending when
                            // this wait starts. Permit only the Engine ticks
                            // needed to publish this exact target; the frame
                            // driver switches to Render-only progress as soon
                            // as publication reaches it, so presentation does
                            // not create a replacement frame.
                            ConfigureFrameWaitPolicy(
                                deterministicEpochActive,
                                sampleDeltaTime,
                                presentationRequest);
                            presentationRequest.timeout = std::max(
                                std::chrono::duration_cast<
                                    std::chrono::milliseconds>(
                                    readinessDeadline - drainStart),
                                std::chrono::milliseconds(1));
                            const uint64 remainingDrainMilliseconds =
                                static_cast<uint64>(
                                    presentationRequest.timeout.count());
                            presentationRequest.maxTicks =
                                static_cast<uint32>(std::max<uint64>(
                                    15000u,
                                    remainingDrainMilliseconds >=
                                            static_cast<uint64>(
                                                std::numeric_limits<uint32>::max())
                                        ? static_cast<uint64>(
                                              std::numeric_limits<uint32>::max())
                                        : remainingDrainMilliseconds + 1u));
                            const RuntimeFrameWaitResult presentationResult =
                                frameDriver.WaitFor(presentationRequest);
                            diagnostics = presentationResult.diagnostics;
                            if (qualificationEnabled &&
                                presentationResult.Reached())
                            {
                                gpuSceneCullingQualificationTargetFrameSequence =
                                    finalPresentationSequence;
                                gpuSceneCullingQualificationTargetPublishedSequence =
                                    finalPresentationSequence;
                                gpuSceneCullingQualificationTargetSubmittedSequence =
                                    finalPresentationSequence;
                                gpuSceneCullingQualificationTargetPresentedSequence =
                                    finalPresentationSequence;
                                if (diagnostics.lastPublishedFrameSequence !=
                                        finalPresentationSequence ||
                                    diagnostics.lastSubmittedFrameSequence !=
                                        finalPresentationSequence ||
                                    diagnostics.lastPresentedFrameSequence !=
                                        finalPresentationSequence ||
                                    (finalRenderDrainCaptureQueued &&
                                     diagnostics.lastCapture.frameSequence !=
                                         finalPresentationSequence))
                                {
                                    error =
                                        "Final qualification target did not retain exact presentation provenance";
                                    engine.RequestShutdown();
                                    break;
                                }
                            }
                            if (finalRenderDrainCaptureQueued &&
                                presentationResult.Reached())
                            {
                                captureCarryingFrameSequence =
                                    diagnostics.lastCapture.frameSequence;
                                captureExecutionReceipt =
                                    diagnostics.frameFeatures.executionReceipt;
                                captureConfigurationRevision =
                                    captureExecutionReceipt.has_value() &&
                                        captureExecutionReceipt->available &&
                                        captureExecutionReceipt
                                            ->frameIdentity
                                            .configurationRevision != 0
                                        ? captureExecutionReceipt
                                              ->frameIdentity
                                              .configurationRevision
                                        : 0;
                                const EngineRenderRuntimeDiagnostics
                                    captureEngineDiagnostics =
                                        engine.GetRenderRuntimeDiagnostics();
                                const SceneECS::SceneEcsDiagnosticsSnapshot
                                    captureSceneDiagnostics =
                                        scene->GetDiagnosticsSnapshot();
                                captureSceneRuntimeId =
                                    captureSceneDiagnostics.sceneRuntimeId
                                            .GetValue();
                                captureCameraEntityPacked =
                                    captureEngineDiagnostics.cameraIdentity;
                                captureSceneRevision =
                                    diagnostics.sceneValues
                                        .requiredSceneRevision;
                                captureSurfaceGeneration =
                                    diagnostics.surfaceGeneration;
                                if (!options.common.screenshotPath.empty())
                                {
                                    screenshotWritten = WriteSampleScreenshotPPM(
                                        diagnostics.lastCapture,
                                        options.common.screenshotPath,
                                        &error);
                                }
                                if (options.common.pixelProbeEnabled)
                                {
                                    pixelProbeCaptured =
                                        diagnostics.lastCapture
                                            .HasMatchingCompletedPixelProbe();
                                }
                            }
                            if (!presentationResult.Reached() ||
                                (!options.common.screenshotPath.empty() &&
                                 finalRenderDrainCaptureQueued &&
                                 !screenshotWritten) ||
                                (options.common.pixelProbeEnabled &&
                                 finalRenderDrainCaptureQueued &&
                                 !pixelProbeCaptured))
                            {
                                if (error.empty())
                                {
                                    error = finalRenderDrainCaptureQueued &&
                                                    !diagnostics.lastCapture.message.empty()
                                                ? diagnostics.lastCapture.message
                                                : "Final render-drain presentation did not complete: " +
                                                      DescribeFrameWait(
                                                          presentationResult,
                                                          finalPresentationSequence);
                                }
                                engine.RequestShutdown();
                                break;
                            }
                            finalRenderDrainPresentationSubmitted = true;
                        }
                        else
                        {
                            if (std::chrono::steady_clock::now() >=
                                readinessDeadline)
                            {
                                readinessTimedOut = true;
                                error =
                                    "Sample readiness wait expired while draining final Render retirements";
                                engine.RequestShutdown();
                                break;
                            }
                            diagnostics =
                                frameDriver.PumpRenderProgressOnce();
                        }

                        const SampleRenderDiagnostics drainDiagnostics =
                            MakeSampleRenderDiagnostics(diagnostics, engine);
                        sample->ObserveDiagnostics(drainDiagnostics,
                                                   context.assessment);
                        sampleReadiness = sample->GetReadiness(drainDiagnostics);
                        sampleReady = sampleReadiness.IsReady();
                        readinessReason = sampleReady
                                              ? std::string{}
                                              : sampleReadiness.reason;
                        if (sampleReadiness.IsFailed())
                        {
                            readinessFailed = true;
                            error = readinessReason.empty()
                                        ? "Sample final render drain failed"
                                        : readinessReason;
                            engine.RequestShutdown();
                            break;
                        }

                        if (sampleReady &&
                            diagnostics.lastPresentedFrameSequence > 0 &&
                            !firstModelFramePresentedRecorded)
                        {
                            Diagnostics::RecordTraceInstant(
                                startupTraceContext,
                                "FirstModelFramePresented",
                                {{"frameSequence",
                                  diagnostics.lastPresentedFrameSequence}});
                            firstModelFramePresentedRecorded = true;
                        }
                        if (sampleReady &&
                            diagnostics.lastPresentedFrameSequence > 0 &&
                            !assessmentStableRecorded)
                        {
                            if (!assessmentActionAppliedRecorded)
                            {
                                static_cast<void>(assessmentSession.RecordCheckpoint(
                                    AssessmentCheckpoints::ActionApplied));
                                assessmentActionAppliedRecorded = true;
                            }
                            static_cast<void>(assessmentSession.RecordCheckpoint(
                                AssessmentCheckpoints::ScenarioStable));
                            static_cast<void>(RecordRuntimeAssessmentSnapshot(
                                assessmentSession, worldRequirements.world.features.physics,
                                AssessmentCheckpoints::ScenarioStable,
                                scene,
                                &resourceDiagnosticsView,
                                runtimeServices,
                                &diagnostics,
                                &engine,
                                1,
                                requireGpuTiming));
                            assessmentStableRecorded = true;
                        }

                        const bool requestedRunComplete =
                            lifetimeQualification
                                ? lifetimeQualification->IsComplete() &&
                                      !lifetimeQualification->HasFailed()
                                : hasCompletedRequestedTicks();
                        if (sampleReady && requestedRunComplete &&
                            (options.common.screenshotPath.empty() ||
                             screenshotWritten) &&
                            (!options.common.pixelProbeEnabled ||
                             pixelProbeCaptured) &&
                            (!qualificationEnabled ||
                             (hasQualificationComparison(drainDiagnostics) &&
                              qualificationMatchesTargetFrame(drainDiagnostics,
                                  gpuSceneCullingQualificationTargetFrameSequence))))
                        {
                            engine.RequestShutdown();
                        }
                        continue;
                    }

                    if (options.deterministicContractActive && sampleReady &&
                        !deterministicEpochActive)
                    {
                        frameDriver.ResetFixedTime();
                        deterministicTick = 0;
                        if (!engine.ResetEffectFrameTime(options.deterministicSeed))
                        {
                            error =
                                "Engine rejected the deterministic Sample effect clock reset";
                            engine.RequestShutdown();
                            break;
                        }
                        if (!sample->BeginDeterministicEpoch(context, error))
                        {
                            if (error.empty())
                            {
                                error =
                                    "Sample rejected the deterministic epoch reset";
                            }
                            engine.RequestShutdown();
                            break;
                        }
                        if (!applyContractCamera(true, error))
                        {
                            engine.RequestShutdown();
                            break;
                        }
                        deterministicCameraApplied =
                            selectedBookmark != nullptr;
                        if (engine.RequestRenderTemporalReset() == 0)
                        {
                            error =
                                "Render runtime rejected the deterministic Sample history reset";
                            engine.RequestShutdown();
                            break;
                        }
                        deterministicEpochActive = true;
                    }

                    // Surface resize is an ordinary runtime event, not a
                    // lifetime-qualification-only event.  Notify every sample
                    // exactly once after Render has accepted a new non-zero
                    // extent, before that extent is used for input/update.
                    if (diagnostics.surfaceWidth != 0 &&
                        diagnostics.surfaceHeight != 0 &&
                        (diagnostics.surfaceWidth != notifiedViewportWidth ||
                         diagnostics.surfaceHeight != notifiedViewportHeight))
                    {
                        sample->OnViewportResize(context,
                                                 diagnostics.surfaceWidth,
                                                 diagnostics.surfaceHeight);
                        notifiedViewportWidth = diagnostics.surfaceWidth;
                        notifiedViewportHeight = diagnostics.surfaceHeight;
                    }

                    if (!deterministicEpochActive ||
                        (sample->ControlsCameraPose() && options.common.frames == 0 &&
                         !options.captureTickResolved && !options.fixedDeltaExplicit))
                    {
                        sample->OnInput(context);
                    }
                    const auto sampleStart = hostNow();
                    if (!ahead)
                        sample->Update(context, sampleDeltaTime);
                    const auto sampleUpdateNs = ahead ? ahead->updateNs : hostElapsed(sampleStart);
                    // GetReadiness has confirmed the real scene and its environment.
                    // Preserve each sample's lights, SSR selection and submission policy.
                    // A real presentation must reach the ECS load coordinators before
                    // their bounded history is displaced. Include the first GI
                    // publication, then return to live, acquisition-paced rendering.
                    const bool startingLiveSceneGI = liveSceneGI && !firstLiveGIPresented;
                    if (options.sceneGI && sampleReady && !sceneGIActivated)
                    {
                        auto& ray = context.renderSettings.rayTracing;
                        auto& post = context.renderSettings.postProcess;
                        ray.enabled = true;
                        ray.enableDiffuseGI = true;
                        ray.enableSceneGI = true;
                        ray.sceneGISampling = options.sceneGISampling;
                        ray.enableLitReflections = *options.sceneGI == "lit";
                        ray.maxRaysPerPixel = options.sceneGISamples;
                        if (ray.enableLitReflections)
                            post.enableSSR = false;
                        post.enabled = true;
                        post.enableVelocityOutput = true;
                        post.antiAliasingMode = RenderAntiAliasingMode::TAA;
                        context.renderSettings.temporal.resetHistory = true;
                        context.renderSettingsDirty = true;
                        sceneGIActivated = true;
                    }
                    if (context.renderSettingsDirty)
                    {
                        if (!engine.SetRenderFrameSettings(context.renderSettings))
                        {
                            error = "Engine rejected the sample render-settings update";
                            engine.RequestShutdown();
                            break;
                        }
                        context.renderSettingsDirty = false;
                        context.renderSettings.temporal.resetHistory = false;
                    }
                    if (!ahead && (liveBistro || deterministicEpochActive) &&
                        !applyContractCamera(false, error))
                    {
                        engine.RequestShutdown();
                        break;
                    }

                    const uint64 nextLogicalTick =
                        deterministicEpochActive
                            ? deterministicTick + 1u
                            : static_cast<uint64>(executedFrames) + 1u;
                    const bool explicitCaptureTick =
                        options.captureTickResolved &&
                        deterministicEpochActive &&
                        nextLogicalTick == options.captureTick;
                    const bool fixedCaptureFrame =
                        !lifetimeQualification && !effectiveReadyWait &&
                        options.common.frames > 0 &&
                        (options.captureTickResolved
                             ? explicitCaptureTick
                             : nextLogicalTick >= options.common.frames);
                    const bool readyCaptureFrame =
                        effectiveReadyWait && sampleReady &&
                        ((!lifetimeQualification &&
                          (options.captureTickResolved
                               ? explicitCaptureTick
                               : executedFrames >= options.common.frames)) ||
                         (lifetimeQualification &&
                          lifetimeQualification->IsComplete() &&
                          !lifetimeQualification->HasFailed() &&
                          qualificationCapturePrepared &&
                          !resizePending &&
                          diagnostics.surfaceWidth == options.common.width &&
                          diagnostics.surfaceHeight == options.common.height));
                    const bool exposureProbeTargetFrame =
                        exposureQualificationProbeEnabled &&
                        exposureQualificationProbeTargetFrameSequence == 0 &&
                        (fixedCaptureFrame || readyCaptureFrame);
                    const bool ambientOcclusionProbeTargetFrame =
                        ambientOcclusionQualificationProbeEnabled &&
                        ambientOcclusionQualificationProbeTargetFrameSequence == 0 &&
                        (fixedCaptureFrame || readyCaptureFrame);
                    const bool hiZReflectionProbeTargetFrame =
                        hiZReflectionQualificationProbeEnabled &&
                        hiZReflectionQualificationProbeTargetFrameSequence == 0 &&
                        (fixedCaptureFrame || readyCaptureFrame);
                    const bool toonOutlineProbeTargetFrame =
                        toonOutlineQualificationProbeEnabled &&
                        toonOutlineQualificationProbeTargetFrameSequence == 0 &&
                        (fixedCaptureFrame || readyCaptureFrame);
                    const bool windowFrame = deterministicEpochActive &&
                        temporalCapture.Contains(nextLogicalTick);
                    if (windowFrame && !sampleReady)
                    {
                        error = "Sample lost readiness during the capture window";
                        engine.RequestShutdown();
                        break;
                    }
                    const bool captureFrame = windowFrame ||
                        ((!options.common.screenshotPath.empty() || options.common.pixelProbeEnabled) &&
                         (fixedCaptureFrame || readyCaptureFrame));
                    const bool renderQualityAttachmentSeriesTargetFrame =
                        renderQualityAttachmentSeriesRequested && sampleReady &&
                        deterministicEpochActive &&
                        renderQualityAttachmentSeriesNextTick <
                            manifest->captureTicks.size() &&
                        nextLogicalTick == manifest->captureTicks[
                            renderQualityAttachmentSeriesNextTick];
                    const bool renderQualityBundleTargetFrame =
                        renderQualityAttachmentSeriesRequested
                            ? renderQualityAttachmentSeriesTargetFrame
                            : (!options.qualificationBundlePath.empty() &&
                               (fixedCaptureFrame || readyCaptureFrame));
                    const uint64 captureRequestId = temporalCapture.RequestId(nextLogicalTick);
                    bool windowFrameWritten = false;
                    bool captureQueued = false;
                    if (captureFrame)
                    {
                        RenderFrameCaptureRequest request;
                        request.requestId = captureRequestId;
                        request.kind = RenderFrameCaptureKind::Color;
                        request.width = options.common.width;
                        request.height = options.common.height;
                        request.includeAlpha = false;
                        request.pixelProbeEnabled =
                            options.common.pixelProbeEnabled;
                        request.pixelProbeX = options.common.pixelProbeX;
                        request.pixelProbeY = options.common.pixelProbeY;
                        captureQueued = engine.RequestRenderFrameCapture(request);
                        if (!captureQueued)
                        {
                            error = "Failed to queue value-owned frame capture";
                            engine.RequestShutdown();
                            break;
                        }
                    }

                    const bool qualificationTargetFrame =
                        qualificationEnabled &&
                        (fixedCaptureFrame || readyCaptureFrame);
                    if (qualificationTargetFrame)
                    {
                        gpuSceneCullingQualificationRequestAccepted =
                            requestQualification();
                        if (!gpuSceneCullingQualificationRequestAccepted)
                        {
                            error = directRasterReadbackQualificationEnabled
                                ? "Render runtime rejected final Direct Opaque raster readback qualification capture"
                                : "Render runtime rejected final GPUScene culling qualification capture";
                            engine.RequestShutdown();
                            break;
                        }
                    }

                    if (renderQualityBundleTargetFrame)
                    {
                        if (renderQualityAttachmentSeriesRequested &&
                            renderQualityAttachmentSeriesRunId.empty())
                        {
                            renderQualityAttachmentSeriesRunId =
                                ReadEnvironmentString("RVX_VALIDATION_RUN_ID");
                            renderQualityAttachmentSeriesHardware = {
                                .backend = GetSampleBackendName(diagnostics.backend),
                                .adapterName = diagnostics.adapterName,
                                .driverVersion = diagnostics.driverVersion,
                                .osBuild = ResolveHostOperatingSystemBuild(),
                                .capabilityHash =
                                    diagnostics.capabilityReportSha256};
                            if (renderQualityAttachmentSeriesRunId.empty() ||
                                renderQualityAttachmentSeriesHardware.backend.empty() ||
                                renderQualityAttachmentSeriesHardware.adapterName.empty() ||
                                renderQualityAttachmentSeriesHardware.driverVersion.empty() ||
                                renderQualityAttachmentSeriesHardware.osBuild.empty() ||
                                renderQualityAttachmentSeriesHardware.capabilityHash.empty())
                            {
                                error =
                                    "GFX24 attachment series lacks frozen host hardware provenance";
                                engine.RequestShutdown();
                                break;
                            }
                        }
                        renderQualityBundleRequestAccepted =
                            render->RequestQualificationCaptureBundle();
                        if (!renderQualityBundleRequestAccepted)
                        {
                            error =
                                "Render runtime rejected the GFX24 semantic attachment bundle request";
                            engine.RequestShutdown();
                            break;
                        }

                        // The Render owner consumes control requests
                        // asynchronously. Do not publish the carrying frame
                        // until diagnostics prove the one-shot capture is
                        // armed; otherwise a completion-only pump can leave an
                        // Armed request waiting forever for a frame that has
                        // already been presented.
                        while (!diagnostics.qualificationCapture.requestPending &&
                               !engine.ShouldShutdown())
                        {
                            const QualificationCaptureDiagnostics& capture =
                                diagnostics.qualificationCapture.capture;
                            if (capture.state ==
                                QualificationCaptureState::Rejected)
                            {
                                error =
                                    "GFX24 bundle capture admission failed: " +
                                    std::string(
                                        GetQualificationCaptureFailureName(
                                            capture.failure));
                                engine.RequestShutdown();
                                break;
                            }
                            if (std::chrono::steady_clock::now() >=
                                readinessDeadline)
                            {
                                readinessTimedOut = true;
                                error =
                                    "GFX24 bundle capture admission exceeded the sample readiness deadline";
                                engine.RequestShutdown();
                                break;
                            }
                            diagnostics =
                                frameDriver.PumpRenderProgressOnce();
                        }
                        if (engine.ShouldShutdown())
                        {
                            break;
                        }
                    }
                    if (exposureProbeTargetFrame)
                    {
                        exposureQualificationProbeRequestAccepted =
                            render->RequestExposureQualificationProbe();
                        if (!exposureQualificationProbeRequestAccepted)
                        {
                            error =
                                "Render runtime rejected the explicit exposure qualification probe";
                            engine.RequestShutdown();
                            break;
                        }
                    }
                    if (ambientOcclusionProbeTargetFrame)
                    {
                        ambientOcclusionQualificationProbeRequestAccepted =
                            render->RequestAmbientOcclusionQualificationProbe();
                        if (!ambientOcclusionQualificationProbeRequestAccepted)
                        {
                            error =
                                "Render runtime rejected the explicit ambient-occlusion qualification probe";
                            engine.RequestShutdown();
                            break;
                        }
                    }
                    if (hiZReflectionProbeTargetFrame)
                    {
                        hiZReflectionQualificationProbeRequestAccepted =
                            render->RequestHiZReflectionQualificationProbe();
                        if (!hiZReflectionQualificationProbeRequestAccepted)
                        {
                            error =
                                "Render runtime rejected the explicit Hi-Z reflection qualification probe";
                            engine.RequestShutdown();
                            break;
                        }
                    }
                    if (toonOutlineProbeTargetFrame)
                    {
                        toonOutlineQualificationProbeRequestAccepted =
                            render->RequestToonOutlineQualificationProbe();
                        if (!toonOutlineQualificationProbeRequestAccepted)
                        {
                            error =
                                "Render runtime rejected the explicit Toon-outline qualification probe";
                            engine.RequestShutdown();
                            break;
                        }
                    }

                    const uint64 publishedBeforeOuterTick =
                        diagnostics.lastPublishedFrameSequence;
                    const auto tickStart = hostNow();
                    // Unbounded playback can lose its surface. Pace at the
                    // publication boundary, dropping a refused candidate and
                    // re-priming after recovery instead of inventing a Present.
                    if (playback && deterministicEpochActive && priorLivePublication)
                    {
                        RuntimeFrameWaitRequest previous;
                        previous.minimumPublishedSequence = priorLivePublication;
                        previous.minimumSubmittedSequence = priorLivePublication;
                        previous.minimumPresentedSequence = priorLivePublication;
                        previous.requireExactPresentation = true;
                        previous.timeout = std::chrono::milliseconds(100);
                        ConfigureFrameWaitPolicy(true, sampleDeltaTime, previous);
                        PreviousPresentation gate(frameDriver, previous, HostClock::now() + previous.timeout);
                        diagnostics = frameDriver.TickOnce(sampleDeltaTime, &gate);
                        const auto next = engine.GetRenderRuntimeDiagnostics();
                        if (!next.available || next.requiredSceneFrameSequence <= priorLivePublication)
                        {
                            // The candidate was not published. Its simulation
                            // tick is consumed, but retry the same camera key.
                            drainingPlayback = true;
                            ++executedFrames;
                            continue;
                        }
                    }
                    else if (!ahead)
                        diagnostics = frameDriver.TickOnce(sampleDeltaTime);
                    const auto engineTickNs = ahead ? ahead->activeTickNs : hostElapsed(tickStart);
                    if (liveBistro || playback || (liveSceneGI && !startingLiveSceneGI))
                    {
                        const auto accepted = engine.GetRenderRuntimeDiagnostics();
                        const uint64 current = accepted.requiredSceneFrameSequence;
                        const uint64 target = deterministicEpochActive ? priorLivePublication : current;
                        if ((!deterministicEpochActive || liveSceneGI || (liveBistro && liveTiming != "unpaced")) &&
                            accepted.available &&
                            current > priorLivePublication && target != 0)
                        {
                            // The publication counter in the render snapshot may
                            // lag the update thread. Use the accepted sequence and
                            // observe acquisition without advancing simulation.
                            const auto deadline = HostClock::now() + std::chrono::milliseconds(40);
                            while (diagnostics.lastAcquiredFrameSequence < target &&
                                   diagnostics.surfaceWidth && diagnostics.surfaceHeight &&
                                   HostClock::now() < deadline)
                            {
                                const auto next = render->WaitForDiagnosticsChange(
                                    diagnostics.publicationSequence, deadline);
                                if (!next)
                                    break;
                                diagnostics = *next;
                            }
                        }
                        if (traceLive && accepted.available && current > liveCamera.sequence)
                        {
                            liveCamera.sequence = current;
                            observedCameras[current % observedCameras.size()] = liveCamera;
                        }
                        priorLivePublication = accepted.available &&
                            (!playback || current > priorLivePublication) ? current : 0;
                        if (traceLive && deterministicEpochActive && liveSamples < 1200 &&
                            diagnostics.lastPresentedFrameSequence > observedLiveSequence)
                        {
                            const auto& timing = diagnostics.cpuFrameTiming;
                            const auto& phases = timing.phases.GetValue();
                            if (phases && timing.sourceFrameSequence == diagnostics.lastPresentedFrameSequence)
                            {
                                observedLiveSequence = timing.sourceFrameSequence;
                                const auto timestamp = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    HostClock::now().time_since_epoch()).count();
                                const auto& stamp = observedCameras[observedLiveSequence % observedCameras.size()];
                                const bool matched = stamp.sequence == observedLiveSequence;
                                RVX_CORE_INFO("LiveBistro sample={} observedNs={} presented={} accepted={} "
                                              "replacements={} intervalNs={} renderNs={} presentNs={} "
                                              "applyNs={} buildNs={} recordNs={} width={} height={} "
                                              "surface={} cameraMatched={} cameraTick={} eyeX={} eyeY={} eyeZ={}",
                                    ++liveSamples, timestamp, observedLiveSequence, current,
                                    diagnostics.frameTransport.replacements, timing.presentIntervalNanoseconds,
                                    phases->acceptedFrameTotal, phases->present, phases->frameApply,
                                    phases->graphBuild, phases->graphRealizeRecord,
                                    diagnostics.surfaceWidth, diagnostics.surfaceHeight,
                                    diagnostics.surfaceGeneration, matched ? 1 : 0,
                                    matched ? stamp.tick : 0, matched ? stamp.eye.x : 0.0f,
                                    matched ? stamp.eye.y : 0.0f, matched ? stamp.eye.z : 0.0f);
                            }
                        }
                    }
                    ++executedFrames;
                    if (benchmarkSeriesEnabled)
                    {
                        RecordBenchmarkGpuTiming(benchmarkFrames,
                                                 diagnostics.recentGpuFrameTimingSamples);
                    }
                    if (renderQualityPerformanceRequestAccepted)
                    {
                        ++renderQualityPerformanceHostFrames;
                    }
                    if (deterministicEpochActive)
                    {
                        ++deterministicTick;
                    }

                    if (options.common.frames > 0 || startingLiveSceneGI)
                    {
                        RuntimeFrameWaitRequest request;
                        uint64 targetSequence = ahead ? ahead->sequence :
                            ResolveFrameWaitTargetSequence(
                                publishedBeforeOuterTick,
                                diagnostics.lastPublishedFrameSequence);
                        request.minimumPublishedSequence = targetSequence;
                        request.minimumSubmittedSequence = targetSequence;
                        request.minimumPresentedSequence = targetSequence;
                        request.requireExactPresentation = true;
                        request.captureRequestId =
                            captureFrame && captureQueued ? captureRequestId : 0;
                        request.allowSurfaceWaitDuringLoading = (effectiveReadyWait || startingLiveSceneGI) && !sampleReady &&
                            !deterministicEpochActive && !options.HasLifetimeQualification();
                        if (effectiveReadyWait)
                        {
                            const auto waitStart =
                                std::chrono::steady_clock::now();
                            if (waitStart >= readinessDeadline)
                            {
                                readinessTimedOut = true;
                                error = "Sample readiness wait expired";
                                if (!readinessReason.empty())
                                {
                                    error += ": " + readinessReason;
                                }
                                engine.RequestShutdown();
                                break;
                            }

                            const auto remainingTimeout =
                                std::chrono::duration_cast<
                                    std::chrono::milliseconds>(
                                    readinessDeadline - waitStart);
                            request.timeout = std::max(
                                remainingTimeout,
                                std::chrono::milliseconds(1));
                            const uint64 remainingTimeoutMilliseconds =
                                static_cast<uint64>(request.timeout.count());
                            const uint64 deadlineTickBudget =
                                remainingTimeoutMilliseconds >=
                                        static_cast<uint64>(
                                            std::numeric_limits<uint32>::max())
                                    ? static_cast<uint64>(
                                          std::numeric_limits<uint32>::max())
                                    : remainingTimeoutMilliseconds + 1u;
                            request.maxTicks = static_cast<uint32>(
                                std::max<uint64>(15000u,
                                                 deadlineTickBudget));
                        }
                        else
                        {
                            request.maxTicks = 15000;
                            request.timeout = std::chrono::milliseconds(15000);
                        }
                        // A finite sample can require more than one bounded
                        // upload-queue iteration before its first renderable
                        // frame exists. The driver runs full Engine ticks only
                        // until this frame is published, then keeps resources
                        // progressing without producing replacement frames.
                        // The armed qualification belongs to the just-issued
                        // target tick. If that outer Tick could not yet
                        // publish (for example while the pipeline is still
                        // pending), let the driver issue only the Engine
                        // ticks necessary to publish the exact target.
                        // SelectTickAction switches to Render-only progress
                        // immediately after target publication, so it cannot
                        // publish a replacement frame while waiting to
                        // submit/present the carrying target.
                        ConfigureFrameWaitPolicy(
                            deterministicEpochActive,
                            sampleDeltaTime,
                            request);
                        request.bindNextLoadingFrame = request.CanAwaitLoadingSurface() &&
                            !ahead && !captureFrame && !captureQueued &&
                            diagnostics.lastPublishedFrameSequence == publishedBeforeOuterTick &&
                            targetSequence > publishedBeforeOuterTick;
                        const auto waitStart = hostNow();
                        const uint64 finalTick = benchmarkSeriesEnabled
                            ? BenchmarkWarmupFrames + options.common.frames
                            : options.captureTickResolved ? options.captureTick - options.captureWindow + 1u
                                                          : std::numeric_limits<uint64>::max();
                        // First settle the cut and temporal epoch. Drain before
                        // any capture window and after the final measured Tick.
                        const bool prepareNext = prepareTourAhead && deterministicEpochActive &&
                            deterministicTick >= 4 && (benchmarkSeriesEnabled
                                ? deterministicTick < finalTick : deterministicTick + 1 < finalTick) &&
                            !captureFrame && !captureQueued && sampleReady;
                        RuntimeFrameWaitResult waitResult;
                        if (prepareNext)
                        {
                            presentedEngine = engine.GetRenderRuntimeDiagnostics();
                            if (!presentedEngine->available ||
                                presentedEngine->requiredSceneFrameSequence != targetSequence)
                            {
                                error = "Tour preparation lost the accepted frame identity";
                                engine.RequestShutdown();
                                break;
                            }
                            PreparedTourTick next;
                            next.begin = hostNow();
                            sample->Update(context, sampleDeltaTime);
                            next.updateNs = hostElapsed(next.begin);
                            if (context.renderSettingsDirty || !applyContractCamera(false, error))
                            {
                                if (error.empty())
                                    error = "Tour settings changed during frame preparation";
                                engine.RequestShutdown();
                                break;
                            }
                            PreviousPresentation gate(frameDriver, request, readinessDeadline);
                            const auto nextTickStart = hostNow();
                            static_cast<void>(frameDriver.TickOnce(sampleDeltaTime, &gate));
                            const auto elapsed = hostElapsed(nextTickStart);
                            next.activeTickNs = elapsed > gate.waitNs ? elapsed - gate.waitNs : 0;
                            hostWaitNs = gate.waitNs;
                            waitResult = std::move(gate.result);
                            const auto accepted = engine.GetRenderRuntimeDiagnostics();
                            if (!gate.called || !waitResult.Reached() || !accepted.available ||
                                accepted.requiredSceneFrameSequence != targetSequence + 1 ||
                                accepted.temporalEpoch != presentedEngine->temporalEpoch ||
                                accepted.cameraCutRevision != presentedEngine->cameraCutRevision)
                            {
                                const auto surface = window->CaptureRenderSurface();
                                const auto snapshot = render->AcquireDiagnosticsSnapshot();
                                const auto& latest = snapshot ? *snapshot : diagnostics;
                                std::ostringstream detail;
                                detail << "Tour preparation lost exact presentation or continuity at "
                                       << targetSequence << ", gate.called=" << gate.called
                                       << ", gate.candidate=" << gate.candidateSequence
                                       << ", gate.waitNs=" << gate.waitNs;
                                if (gate.waitReturned)
                                    detail << ", " << DescribeFrameWait(waitResult, targetSequence);
                                else
                                    detail << ", waitCode=unavailable";
                                detail << ", accepted.available=" << accepted.available
                                       << ", accepted=" << accepted.requiredSceneFrameSequence
                                       << ", epoch=" << presentedEngine->temporalEpoch
                                       << "->" << accepted.temporalEpoch
                                       << ", cut=" << presentedEngine->cameraCutRevision
                                       << "->" << accepted.cameraCutRevision
                                       << ", renderSurface=" << latest.surfaceGeneration
                                       << "/" << latest.surfaceWidth << "x" << latest.surfaceHeight
                                       << ", nativeSurface=" << surface.generation
                                       << "/" << surface.width << "x" << surface.height;
                                error = detail.str();
                                engine.RequestShutdown();
                                break;
                            }
                            next.sequence = accepted.requiredSceneFrameSequence;
                            prepared = next;
                        }
                        else
                        {
                            waitResult = frameDriver.WaitFor(request);
                            hostWaitNs = hostElapsed(waitStart);
                            if (waitResult.boundLoadingFrameSequence != 0)
                                targetSequence = waitResult.boundLoadingFrameSequence;
                        }
                        diagnostics = waitResult.diagnostics;
                        if (waitResult.Reached())
                        {
                            retriedPreReadyPresentation = false;
                            if (startingLiveSceneGI && sceneGIActivated)
                            {
                                if (!ValidateSceneGIFrame(diagnostics, targetSequence, *options.sceneGI == "lit",
                                                          options.sceneGISampling.Flags(), options.sceneGISampling.surfaceMode,
                                                          options.sceneGISampling.radianceMode, options.sceneGISampling.adaptiveMode,
                                                          SceneGIFrameCheck::Presentation, sceneGIFailure))
                                {
                                    error = sceneGIFailure;
                                    engine.RequestShutdown();
                                    break;
                                }
                                RVX_CORE_DEBUG("Scene GI live presentation: frame={}", targetSequence);
                                firstLiveGIPresented = true;
                            }
                        }
                        else if (startingLiveSceneGI && window->GetWindow() &&
                                 (waitResult.code == RuntimeFrameWaitCode::SurfaceSuspended ||
                                  waitResult.code == RuntimeFrameWaitCode::TargetPresentationSkipped ||
                                  waitResult.code == RuntimeFrameWaitCode::TimedOut))
                        {
                            // Minimize may race the pre-tick size check. Discard only
                            // an unavailable surface, never a device or capture error.
                            const auto surface = window->CaptureRenderSurface();
                            if (!surface.width || !surface.height ||
                                waitResult.code == RuntimeFrameWaitCode::SurfaceSuspended)
                            {
                                window->Tick(0.0f);
                                if (window->ShouldClose())
                                {
                                    engine.RequestShutdown();
                                    break;
                                }
                                priorLivePublication = 0;
                                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                                continue;
                            }
                        }
                        else if ((waitResult.code ==
                                      RuntimeFrameWaitCode::TargetPresentationSkipped ||
                                  waitResult.code ==
                                      RuntimeFrameWaitCode::SurfaceSuspended) &&
                                 effectiveReadyWait && !sampleReady &&
                                 !deterministicEpochActive &&
                                 request.captureRequestId == 0 &&
                                 !retriedPreReadyPresentation &&
                                 executedFrames < readinessWaitBudget.maximumFrames &&
                                 std::chrono::steady_clock::now() < readinessDeadline)
                        {
                            // Give a transiently unavailable surface one new
                            // frame before starting the deterministic epoch.
                            retriedPreReadyPresentation = true;
                            std::this_thread::sleep_for(std::chrono::milliseconds(16));
                            continue;
                        }
                        if (qualificationTargetFrame && waitResult.Reached())
                        {
                            gpuSceneCullingQualificationTargetFrameSequence =
                                targetSequence;
                            gpuSceneCullingQualificationTargetPublishedSequence =
                                targetSequence;
                            gpuSceneCullingQualificationTargetSubmittedSequence =
                                targetSequence;
                            gpuSceneCullingQualificationTargetPresentedSequence =
                                targetSequence;
                            if (diagnostics.lastPublishedFrameSequence !=
                                    targetSequence ||
                                diagnostics.lastSubmittedFrameSequence !=
                                    targetSequence ||
                                diagnostics.lastPresentedFrameSequence !=
                                    targetSequence ||
                                (captureFrame && captureQueued &&
                                 diagnostics.lastCapture.frameSequence !=
                                     targetSequence))
                            {
                                error =
                                    "Qualification target did not retain exact presentation provenance";
                                engine.RequestShutdown();
                            }
                        }
                        if (exposureProbeTargetFrame && waitResult.Reached())
                        {
                            exposureQualificationProbeTargetFrameSequence =
                                targetSequence;
                            if (diagnostics.lastPublishedFrameSequence !=
                                    targetSequence ||
                                diagnostics.lastSubmittedFrameSequence !=
                                    targetSequence ||
                                diagnostics.lastPresentedFrameSequence !=
                                    targetSequence)
                            {
                                error =
                                    "Exposure qualification target did not retain exact presentation provenance";
                                engine.RequestShutdown();
                            }
                        }
                        if (ambientOcclusionProbeTargetFrame && waitResult.Reached())
                        {
                            ambientOcclusionQualificationProbeTargetFrameSequence =
                                targetSequence;
                            if (diagnostics.lastPublishedFrameSequence !=
                                    targetSequence ||
                                diagnostics.lastSubmittedFrameSequence !=
                                    targetSequence ||
                                diagnostics.lastPresentedFrameSequence !=
                                    targetSequence)
                            {
                                error =
                                    "Ambient-occlusion qualification target did not retain exact presentation provenance";
                                engine.RequestShutdown();
                            }
                        }
                        if (hiZReflectionProbeTargetFrame && waitResult.Reached())
                        {
                            const RenderHiZReflectionQualificationRequestResult
                                admission = render
                                    ->GetHiZReflectionQualificationProbeRequestResult();
                            if (!admission.IsAccepted())
                            {
                                hiZReflectionQualificationProbeRequestAccepted =
                                    false;
                                error = admission.diagnostic != nullptr &&
                                        admission.diagnostic[0] != '\0'
                                    ? admission.diagnostic
                                    : "Hi-Z reflection qualification probe did not reach Render-owner admission";
                                engine.RequestShutdown();
                            }
                            else if (admission.targetFrameSequence !=
                                     targetSequence)
                            {
                                hiZReflectionQualificationProbeRequestAccepted =
                                    false;
                                error =
                                    "Hi-Z reflection qualification probe bound a different target frame";
                                engine.RequestShutdown();
                            }
                            else if (diagnostics.lastPublishedFrameSequence !=
                                    targetSequence ||
                                diagnostics.lastSubmittedFrameSequence !=
                                    targetSequence ||
                                diagnostics.lastPresentedFrameSequence !=
                                    targetSequence)
                            {
                                error =
                                    "Hi-Z reflection qualification target did not retain exact presentation provenance";
                                engine.RequestShutdown();
                            }
                            else if (!hasHiZReflectionCopyPassForTarget(
                                         diagnostics, targetSequence))
                            {
                                error =
                                    "Hi-Z reflection qualification target did not register SSRQualificationRouteMaskCopy";
                                engine.RequestShutdown();
                            }
                            else
                            {
                                hiZReflectionQualificationProbeTargetFrameSequence =
                                    targetSequence;
                            }
                        }
                        if (toonOutlineProbeTargetFrame && waitResult.Reached())
                        {
                            toonOutlineQualificationProbeTargetFrameSequence =
                                targetSequence;
                            if (diagnostics.lastPublishedFrameSequence !=
                                    targetSequence ||
                                diagnostics.lastSubmittedFrameSequence !=
                                    targetSequence ||
                                diagnostics.lastPresentedFrameSequence !=
                                    targetSequence)
                            {
                                error =
                                    "Toon-outline qualification target did not retain exact presentation provenance";
                                engine.RequestShutdown();
                            }
                        }
                        const bool pointCapture = options.roomPointBounce && exposureProbeTargetFrame;
                        const bool pointLightsCapture = options.roomGILights && exposureProbeTargetFrame;
                        const bool transportCapture = pointCapture || pointLightsCapture;
                        if (transportCapture && (!captureQueued || !waitResult.Reached()))
                        {
                            if (error.empty()) error = "Point-light GI capture did not reach its requested frame";
                            engine.RequestShutdown();
                            break;
                        }
                        if ((windowFrame || transportCapture) && captureQueued && waitResult.Reached())
                        {
                            // The screenshot fence may precede the GI readback. Keep the
                            // presentation fixed and let only the Render owner poll fences.
                            while (options.roomGI)
                            {
                                const auto& gi = diagnostics.frameFeatures.diffuseGI;
                                const auto& failure = diagnostics.lastFailure;
                                if (engine.ShouldShutdown() || diagnostics.lifecycle == RenderLifecycleState::Failed ||
                                    (failure.available && failure.runtime.resultClass >= RenderResultClass::FrameFatal))
                                    error = "Render stopped during GI capture";
                                else if (transportCapture && (gi.invalidSamples || gi.failureMask))
                                    error = "Point-light GPU transport failed during capture";
                                else if (!targetSequence || diagnostics.lastPresentedFrameSequence != targetSequence ||
                                         diagnostics.frameFeatures.frameSequence != targetSequence ||
                                         gi.frameSequence > targetSequence || gi.historyFrameSequence > targetSequence ||
                                         gi.environmentHistoryFrameSequence > targetSequence)
                                    error = "GI capture lost its target presentation";
                                else if (transportCapture &&
                                         (diagnostics.lastPublishedFrameSequence != targetSequence ||
                                          diagnostics.lastSubmittedFrameSequence != targetSequence ||
                                          diagnostics.lastCapture.frameSequence != targetSequence ||
                                          diagnostics.frameFeatures.executionReceipt.frameIdentity.frameSequence != targetSequence ||
                                          (gi.pointBounce && gi.pointBounce->frameSequence > targetSequence)))
                                    error = "Point-light GI capture lost its exposure or screenshot frame";
                                else if (std::chrono::steady_clock::now() >= readinessDeadline)
                                {
                                    readinessTimedOut = true;
                                    error = "GI capture exceeded the readiness deadline";
                                }
                                else if (gi.completed && gi.frameSequence == targetSequence &&
                                         gi.historyCommitted && gi.historyFrameSequence == targetSequence &&
                                         (!options.roomGILayers ||
                                          (gi.environmentHistoryCommitted &&
                                           gi.environmentHistoryFrameSequence == targetSequence)) &&
                                         (!transportCapture || hasExposureProbeForTarget(diagnostics, targetSequence)))
                                    break;
                                if (!error.empty())
                                {
                                    error += " (target=" + std::to_string(targetSequence) +
                                        ", GI=" + std::to_string(gi.frameSequence) +
                                        ", history=" + std::to_string(gi.historyFrameSequence) + ")";
                                    break;
                                }
                                diagnostics = frameDriver.PumpRenderProgressOnce();
                            }
                            if (!error.empty())
                            {
                                engine.RequestShutdown();
                                break;
                            }
                            if (pointCapture)
                            {
                                const auto& lights = diagnostics.frameFeatures.executionReceipt.lighting;
                                if (diagnostics.frameFeatures.diffuseGI.failureMask ||
                                    lights.pointLightRequestedCount != 1 || lights.pointLightAdmittedCount != 1 ||
                                    lights.pointLightOverflowCount || lights.spotLightRequestedCount ||
                                    !HasSamplePointBounceCaptureEvidence(MakeSampleRenderDiagnostics(diagnostics, engine),
                                                                         *options.roomPointBounce, targetSequence))
                                {
                                    error = "Point-bounce capture failed its same-frame light, GI or exposure checks";
                                    engine.RequestShutdown();
                                    break;
                                }
                            }
                            if (pointLightsCapture)
                            {
                                const auto& frame = diagnostics.frameFeatures;
                                const auto& lights = frame.executionReceipt.lighting;
                                if (!frame.diffuseGI.pointLightsEnabled ||
                                    frame.diffuseGI.historySampled == (*options.roomGILights == "jump") ||
                                    (options.roomGILayers &&
                                     (!frame.diffuseGI.environmentHistorySampled ||
                                      !frame.diffuseGI.environmentHistoryCommitted ||
                                      frame.diffuseGI.environmentHistoryFrameSequence != targetSequence)) ||
                                    lights.pointLightRequestedCount != frame.diffuseGI.pointLightCount ||
                                    lights.pointLightAdmittedCount != frame.diffuseGI.pointLightCount ||
                                    lights.pointLightOverflowCount || lights.spotLightRequestedCount ||
                                    !sample->ValidateResult(MakeSampleRenderDiagnostics(diagnostics, engine), error))
                                {
                                    if (error.empty()) error = "Missing same-frame point-light GI transport or lighting evidence";
                                    engine.RequestShutdown();
                                    break;
                                }
                            }
                            if (transportCapture)
                                completedRoomGIFrame = std::make_unique<RenderDiagnosticsSnapshot>(diagnostics);
                        }
                        if (completeGIHistory && deterministicEpochActive && sceneGIActivated &&
                            waitResult.Reached() && !captureFrame)
                        {
                            if ((completedHistoryTicks && lastGIHistoryFrame + 1 != targetSequence) ||
                                completedHistoryTicks + 1 != deterministicTick)
                            {
                                error = "Discontinuous Scene GI capture history";
                                engine.RequestShutdown();
                                break;
                            }
                            // Pump completion only. Neither publish another tick nor
                            // replace the final screenshot's diagnostics snapshot.
                            using Clock = std::chrono::steady_clock;
                            auto nextPoll = Clock::now() + std::chrono::milliseconds(16);
                            while (ValidateSceneGIFrame(
                                diagnostics, targetSequence, *options.sceneGI == "lit",
                                options.sceneGISampling.Flags(), options.sceneGISampling.surfaceMode,
                                options.sceneGISampling.radianceMode, options.sceneGISampling.adaptiveMode,
                                SceneGIFrameCheck::WindowHistory, sceneGIFailure))
                            {
                                const auto now = Clock::now();
                                if (now >= readinessDeadline)
                                {
                                    readinessTimedOut = true;
                                    sceneGIFailure = "Scene GI capture history timed out at frame " +
                                        std::to_string(targetSequence);
                                    break;
                                }
                                if (now >= nextPoll && window->GetWindow())
                                {
                                    window->Tick(0.0f);
                                    if (window->ShouldClose())
                                        engine.RequestShutdown();
                                    nextPoll = now + std::chrono::milliseconds(16);
                                }
                                if (engine.ShouldShutdown())
                                {
                                    sceneGIFailure = "Shutdown interrupted Scene GI capture history";
                                    break;
                                }
                                const auto& gi = diagnostics.frameFeatures.diffuseGI;
                                if (gi.completed && gi.frameSequence == targetSequence)
                                    break;
                                diagnostics = frameDriver.PumpRenderProgressOnce();
                                std::this_thread::yield();
                            }
                            if (!sceneGIFailure.empty())
                            {
                                error = sceneGIFailure;
                                engine.RequestShutdown();
                                break;
                            }
                            ++completedHistoryTicks;
                            lastGIHistoryFrame = targetSequence;
                        }
                        if (options.sceneGI && captureFrame)
                        {
                            if (!sceneGIActivated || !captureQueued || !waitResult.Reached())
                            {
                                if (error.empty())
                                    error = "Scene GI capture did not reach the requested presentation";
                                engine.RequestShutdown();
                                break;
                            }
                            if (completeGIHistory && windowFrame && captureRequestId == 1)
                            {
                                if (completedHistoryTicks + 1 != deterministicTick ||
                                    (completedHistoryTicks && lastGIHistoryFrame + 1 != targetSequence))
                                {
                                    error = "Scene GI history is incomplete at the first window frame";
                                    engine.RequestShutdown();
                                    break;
                                }
                                RVX_CORE_INFO("Scene GI capture history: ticks={} lastFrame={} firstCapture={}",
                                              completedHistoryTicks, lastGIHistoryFrame, targetSequence);
                            }
                            // Keep the Direct sequence tied to the accepted capture.
                            // A frame serial alone cannot identify the requested view.
                            const auto& feature = diagnostics.frameFeatures;
                            if (diagnostics.lastCapture.requestId == captureRequestId &&
                                diagnostics.lastCapture.frameSequence == targetSequence &&
                                feature.frameSequence == targetSequence &&
                                feature.instancing.directOpaqueObjectSequenceHash != 0)
                            {
                                RVX_CORE_DEBUG("RVX_CAPTURE_OPAQUE_ORDER frame={} request={} hash={}",
                                               targetSequence, captureRequestId,
                                               feature.instancing.directOpaqueObjectSequenceHash);
                            }
                            // Preserve the final screenshot even on a rejected counter.
                            if (!finishSceneGI(targetSequence, true) && windowFrame && !explicitCaptureTick)
                            {
                                error = sceneGIFailure;
                                engine.RequestShutdown();
                                break;
                            }
                        }
                        if (windowFrame && captureQueued && waitResult.Reached())
                        {
                            windowFrameWritten = temporalCapture.Append(
                                deterministicTick, targetSequence, diagnostics,
                                engine.GetRenderRuntimeDiagnostics(),
                                scene->GetDiagnosticsSnapshot().sceneRuntimeId.GetValue(),
                                requestedRecipe, requestedQuality, validationBuildIdentity, error);
                            if (!windowFrameWritten)
                            {
                                engine.RequestShutdown();
                                break;
                            }
                        }
                        if (captureFrame && captureQueued && waitResult.Reached() &&
                            (!windowFrame || explicitCaptureTick))
                        {
                            captureCarryingFrameSequence =
                                diagnostics.lastCapture.frameSequence;
                            captureExecutionReceipt =
                                diagnostics.frameFeatures.executionReceipt;
                            captureConfigurationRevision =
                                captureExecutionReceipt.has_value() &&
                                    captureExecutionReceipt->available &&
                                    captureExecutionReceipt->frameIdentity
                                            .configurationRevision !=
                                        0
                                    ? captureExecutionReceipt->frameIdentity
                                          .configurationRevision
                                    : 0;
                            const EngineRenderRuntimeDiagnostics
                                captureEngineDiagnostics =
                                    engine.GetRenderRuntimeDiagnostics();
                            const SceneECS::SceneEcsDiagnosticsSnapshot
                                captureSceneDiagnostics =
                                    scene->GetDiagnosticsSnapshot();
                            captureSceneRuntimeId =
                                captureSceneDiagnostics.sceneRuntimeId
                                    .GetValue();
                            captureCameraEntityPacked =
                                captureEngineDiagnostics.cameraIdentity;
                            captureSceneRevision =
                                diagnostics.sceneValues.requiredSceneRevision;
                            captureSurfaceGeneration =
                                diagnostics.surfaceGeneration;
                            if (windowFrame)
                            {
                                screenshotWritten = windowFrameWritten;
                            }
                            else if (!options.common.screenshotPath.empty())
                            {
                                screenshotWritten = WriteSampleScreenshotPPM(
                                    diagnostics.lastCapture,
                                    options.common.screenshotPath,
                                    &error);
                            }
                            if (options.common.pixelProbeEnabled)
                            {
                                pixelProbeCaptured = diagnostics.lastCapture
                                                         .HasMatchingCompletedPixelProbe();
                            }
                        }
                        if (renderQualityBundleTargetFrame &&
                            waitResult.Reached())
                        {
                            const RenderExecutionReceipt& receipt =
                                diagnostics.frameFeatures.executionReceipt;
                            if (!receipt.available || !receipt.graphComposed ||
                                !receipt.executionSucceeded ||
                                !receipt.presented || !receipt.succeeded ||
                                !receipt.IsStructurallyValid() ||
                                receipt.frameIdentity.frameSequence !=
                                    targetSequence ||
                                diagnostics.lastSubmittedFrameSequence !=
                                    targetSequence ||
                                diagnostics.lastPresentedFrameSequence !=
                                    targetSequence)
                            {
                                error =
                                    "GFX24 bundle target did not retain an exact successful presentation receipt";
                                engine.RequestShutdown();
                            }
                            else
                            {
                                const SampleRenderDiagnostics
                                    completedFrameDiagnostics =
                                        MakeSampleRenderDiagnostics(
                                            diagnostics, engine);
                                renderQualityBundleRenderPath =
                                    ResolveActualRenderPath(
                                        sceneOptions.renderPath,
                                        completedFrameDiagnostics);
                                renderQualityBundleInstancingMode =
                                    GetRenderInstancingModeName(
                                        engine.GetRenderFrameSettings()
                                            .instancingMode);
                                if (renderQualityBundleRenderPath ==
                                        "unavailable" ||
                                    renderQualityBundleInstancingMode ==
                                        "Invalid")
                                {
                                    error =
                                        "GFX24 bundle target lacks actual render-path or applied instancing evidence";
                                    engine.RequestShutdown();
                                }
                                renderQualityBundleReceipt = receipt;
                                renderQualityBundleSubmittedFrame =
                                    targetSequence;

                                // The capture is a completion-owned artifact,
                                // so its wait must share the same wall-clock
                                // budget as the surrounding readiness wait.
                                // A fixed iteration count made this path
                                // dependent on scheduler timing and could
                                // busy-poll long after the readiness budget
                                // had expired. PumpRenderProgressOnce already
                                // yields a bounded scheduling quantum; the
                                // deadline below is the single source of
                                // truth for how long the host may wait.
                                while (!engine.ShouldShutdown())
                                {
                                    const auto pollNow =
                                        std::chrono::steady_clock::now();
                                    if (pollNow >= readinessDeadline)
                                    {
                                        readinessTimedOut = true;
                                        error =
                                            "GFX24 bundle capture exceeded the sample readiness deadline (state=" +
                                            std::to_string(static_cast<uint32>(
                                                diagnostics
                                                    .qualificationCapture
                                                    .capture.state)) +
                                            ", requestPending=" +
                                            (diagnostics
                                                     .qualificationCapture
                                                     .requestPending
                                                 ? "true"
                                                 : "false") +
                                            ")";
                                        engine.RequestShutdown();
                                        break;
                                    }

                                    const RenderQualificationCaptureDiagnostics&
                                        qualification =
                                        diagnostics.qualificationCapture;
                                    if (qualification.capture.state ==
                                            QualificationCaptureState::Completed &&
                                        qualification.completedBundle)
                                    {
                                        const QualificationCaptureBundle& bundle =
                                            *qualification.completedBundle;
                                        if (bundle.identity.frameIdentity !=
                                                receipt.frameIdentity ||
                                            bundle.identity.viewIdentity !=
                                                receipt.viewIdentity ||
                                            !bundle.identity.IsValid())
                                        {
                                            error =
                                                "Completed GFX24 bundle identity does not match its frozen presentation receipt";
                                            engine.RequestShutdown();
                                        }
                                        else
                                        {
                                            renderQualityCaptureBundle =
                                                qualification.completedBundle;
                                            renderQualityBundleCompletedFrame =
                                                targetSequence;
                                            renderQualityBundleCompleted = true;
                                        }
                                        break;
                                    }
                                    if (qualification.capture.state ==
                                        QualificationCaptureState::Rejected)
                                    {
                                        error =
                                            "GFX24 bundle capture failed: " +
                                            std::string(
                                                GetQualificationCaptureFailureName(
                                                    qualification.capture.failure));
                                        engine.RequestShutdown();
                                        break;
                                    }
                                    diagnostics =
                                        frameDriver.PumpRenderProgressOnce();
                                }
                                if (!renderQualityBundleCompleted &&
                                    error.empty())
                                {
                                    error =
                                        "GFX24 bundle capture did not reach exact GPU completion";
                                    engine.RequestShutdown();
                                }
                                if (renderQualityBundleCompleted &&
                                    renderQualityCaptureBundle &&
                                    renderQualityBundleReceipt.has_value())
                                {
                                    RenderQualityQualificationWriteRequest
                                        writeRequest;
                                    const uint64 renderQualityBundleCaptureTick =
                                        renderQualityAttachmentSeriesRequested
                                            ? manifest->captureTicks[
                                                  renderQualityAttachmentSeriesNextTick]
                                            : options.captureTick;
                                    std::string renderQualityBundleDirectory;
                                    if (renderQualityAttachmentSeriesRequested)
                                    {
                                        const std::string tickText =
                                            std::to_string(
                                                renderQualityBundleCaptureTick);
                                        renderQualityBundleDirectory = "tick-" +
                                            std::string(
                                                tickText.size() < 6U
                                                    ? 6U - tickText.size()
                                                    : 0U,
                                                '0') +
                                            tickText;
                                        const std::filesystem::path seriesRoot =
                                            options.qualificationSeriesPath
                                                    .has_parent_path()
                                                ? options.qualificationSeriesPath
                                                      .parent_path()
                                                : std::filesystem::path(".");
                                        writeRequest.outputRoot = seriesRoot /
                                            renderQualityBundleDirectory;
                                    }
                                    else
                                    {
                                        writeRequest.outputRoot =
                                            options.qualificationBundlePath
                                                    .has_parent_path()
                                                ? options.qualificationBundlePath
                                                      .parent_path()
                                                : std::filesystem::path(".");
                                    }
                                    writeRequest.sampleId = registeredInfo->id;
                                    writeRequest.cameraBookmarkId =
                                        options.viewBookmarkId;
                                    writeRequest.runId =
                                        renderQualityAttachmentSeriesRequested
                                            ? renderQualityAttachmentSeriesRunId
                                            : ReadEnvironmentString(
                                                  "RVX_VALIDATION_RUN_ID");
                                    writeRequest.renderPath =
                                        renderQualityBundleRenderPath;
                                    writeRequest.instancingMode =
                                        renderQualityBundleInstancingMode;
                                    writeRequest.captureTick =
                                        renderQualityBundleCaptureTick;
                                    writeRequest.visualContractVersion =
                                        manifest->visualContractVersion;
                                    writeRequest.submittedFrame =
                                        renderQualityBundleSubmittedFrame;
                                    writeRequest.completedFrame =
                                        renderQualityBundleCompletedFrame;

                                    RenderQualityQualificationWriteResult
                                        writeResult;
                                    if (!WriteRenderQualityQualificationBundle(
                                            writeRequest,
                                            *renderQualityCaptureBundle,
                                            *renderQualityBundleReceipt,
                                            writeResult,
                                            &error))
                                    {
                                        if (error.empty())
                                        {
                                            error =
                                                "Failed to publish the completed GFX24 qualification bundle";
                                        }
                                        engine.RequestShutdown();
                                    }
                                    else
                                    {
                                        std::error_code expectedError;
                                        std::error_code actualError;
                                        const std::filesystem::path expectedOutput =
                                            renderQualityAttachmentSeriesRequested
                                                ? ((options.qualificationSeriesPath
                                                            .has_parent_path()
                                                        ? options
                                                              .qualificationSeriesPath
                                                              .parent_path()
                                                        : std::filesystem::path(".")) /
                                                   renderQualityBundleDirectory /
                                                   "bundle.json")
                                                : options.qualificationBundlePath;
                                        const std::filesystem::path expected =
                                            std::filesystem::weakly_canonical(
                                                expectedOutput, expectedError);
                                        const std::filesystem::path actual =
                                            std::filesystem::weakly_canonical(
                                                writeResult.bundlePath,
                                                actualError);
                                        if (expectedError || actualError ||
                                            expected != actual)
                                        {
                                            error =
                                                "GFX24 qualification writer published an unexpected manifest path";
                                            engine.RequestShutdown();
                                        }
                                        else
                                        {
                                            if (!renderQualityAttachmentSeriesRequested)
                                            {
                                                renderQualityBundleWritten = true;
                                            }
                                            else
                                            {
                                                const RenderExecutionReceipt
                                                    completedReceipt =
                                                        *renderQualityBundleReceipt;
                                                if (writeResult.bundleSha256.size() !=
                                                        64U ||
                                                    completedReceipt.build.sourceCommit.empty() ||
                                                    completedReceipt.build.preset.empty() ||
                                                    writeResult
                                                            .renderConfigurationIdentity
                                                            .renderConfigurationHash
                                                            .size() != 64U ||
                                                    GetSampleBackendName(
                                                        completedReceipt.backend) !=
                                                        renderQualityAttachmentSeriesHardware
                                                            .backend ||
                                                    (!renderQualityAttachmentSeriesSourceCommit
                                                          .empty() &&
                                                     (renderQualityAttachmentSeriesSourceCommit !=
                                                          completedReceipt.build.sourceCommit ||
                                                      renderQualityAttachmentSeriesPreset !=
                                                          completedReceipt.build.preset)) ||
                                                    (!renderQualityAttachmentSeriesConfiguration
                                                          .renderConfigurationHash
                                                          .empty() &&
                                                     renderQualityAttachmentSeriesConfiguration !=
                                                         writeResult
                                                             .renderConfigurationIdentity))
                                                {
                                                    error =
                                                        "GFX24 attachment series bundle does not share frozen build, runtime configuration, or hardware identity";
                                                    engine.RequestShutdown();
                                                }
                                                else
                                                {
                                                    renderQualityAttachmentSeriesSourceCommit =
                                                        completedReceipt.build.sourceCommit;
                                                    renderQualityAttachmentSeriesPreset =
                                                        completedReceipt.build.preset;
                                                    renderQualityAttachmentSeriesConfiguration =
                                                        writeResult
                                                            .renderConfigurationIdentity;
                                                    RenderQualityAttachmentSeriesTick seriesTick;
                                                    seriesTick.captureTick =
                                                        renderQualityBundleCaptureTick;
                                                    seriesTick.bundleId =
                                                        renderQualityCaptureBundle
                                                            ->identity.bundleId;
                                                    seriesTick.bundlePath =
                                                        renderQualityBundleDirectory +
                                                        "/bundle.json";
                                                    seriesTick.bundleSha256 =
                                                        writeResult.bundleSha256;
                                                    seriesTick
                                                        .receiptSha256 =
                                                        writeResult
                                                            .renderExecutionReceiptSha256;
                                                    seriesTick.frameSequence =
                                                        completedReceipt.frameIdentity
                                                            .frameSequence;
                                                    seriesTick.submittedFrame =
                                                        renderQualityBundleSubmittedFrame;
                                                    seriesTick.completedFrame =
                                                        renderQualityBundleCompletedFrame;
                                                    renderQualityAttachmentSeriesTicks
                                                        .push_back(std::move(seriesTick));
                                                    ++renderQualityAttachmentSeriesNextTick;
                                                    renderQualityBundleRequestAccepted = false;
                                                    renderQualityBundleCompleted = false;
                                                    renderQualityCaptureBundle.reset();
                                                    renderQualityBundleReceipt.reset();
                                                    renderQualityBundleSubmittedFrame = 0;
                                                    renderQualityBundleCompletedFrame = 0;
                                                    if (renderQualityAttachmentSeriesNextTick ==
                                                        manifest->captureTicks.size())
                                                    {
                                                        RenderQualityAttachmentSeriesWriteRequest
                                                            seriesRequest;
                                                        seriesRequest.outputPath =
                                                            options.qualificationSeriesPath;
                                                        seriesRequest.sourceCommit =
                                                            renderQualityAttachmentSeriesSourceCommit;
                                                        seriesRequest.runId =
                                                            renderQualityAttachmentSeriesRunId;
                                                        seriesRequest.preset =
                                                            renderQualityAttachmentSeriesPreset;
                                                        seriesRequest.qualificationIdentity = {
                                                            .sampleId = registeredInfo->id,
                                                            .pipeline = GetRenderPipelineRecipeName(
                                                                completedReceipt.resolvedRecipe),
                                                            .quality = GetRenderQualityTierName(
                                                                completedReceipt.quality),
                                                            .backend = GetSampleBackendName(
                                                                completedReceipt.backend),
                                                            .view = options.viewBookmarkId,
                                                            .visualContractVersion =
                                                                manifest->visualContractVersion};
                                                        seriesRequest.hardwareIdentity =
                                                            renderQualityAttachmentSeriesHardware;
                                                        seriesRequest
                                                            .renderConfigurationIdentity =
                                                            renderQualityAttachmentSeriesConfiguration;
                                                        seriesRequest.manifestSha256 = std::string(
                                                            m_registry.GetManifestContentSha256());
                                                        seriesRequest.ticks =
                                                            renderQualityAttachmentSeriesTicks;
                                                        RenderQualityAttachmentSeriesWriteResult
                                                            seriesResult;
                                                        if (!WriteRenderQualityAttachmentSeries(
                                                                seriesRequest,
                                                                seriesResult,
                                                                &error))
                                                        {
                                                            if (error.empty())
                                                            {
                                                                error =
                                                                    "Failed to publish the completed GFX24 attachment series";
                                                            }
                                                            engine.RequestShutdown();
                                                        }
                                                        else
                                                        {
                                                            std::error_code expectedSeriesError;
                                                            std::error_code actualSeriesError;
                                                            const std::filesystem::path expectedSeries =
                                                                std::filesystem::weakly_canonical(
                                                                    options
                                                                        .qualificationSeriesPath,
                                                                    expectedSeriesError);
                                                            const std::filesystem::path actualSeries =
                                                                std::filesystem::weakly_canonical(
                                                                    seriesResult.seriesPath,
                                                                    actualSeriesError);
                                                            if (expectedSeriesError ||
                                                                actualSeriesError ||
                                                                expectedSeries != actualSeries ||
                                                                seriesResult.seriesSha256.size() !=
                                                                    64U)
                                                            {
                                                                error =
                                                                    "GFX24 attachment series writer published an unexpected manifest path";
                                                                engine.RequestShutdown();
                                                            }
                                                            else
                                                            {
                                                                captureExecutionReceipt =
                                                                    completedReceipt;
                                                                captureCarryingFrameSequence =
                                                                    completedReceipt
                                                                        .frameIdentity
                                                                        .frameSequence;
                                                                captureSceneRuntimeId =
                                                                    completedReceipt
                                                                        .viewIdentity
                                                                        .sceneRuntimeId;
                                                                captureCameraEntityPacked =
                                                                    completedReceipt
                                                                        .viewIdentity
                                                                        .cameraEntityPacked;
                                                                captureSceneRevision =
                                                                    completedReceipt
                                                                        .frameIdentity
                                                                        .sceneRevision;
                                                                captureSurfaceGeneration =
                                                                    completedReceipt
                                                                        .frameIdentity
                                                                        .surfaceGeneration;
                                                                captureConfigurationRevision =
                                                                    completedReceipt
                                                                        .frameIdentity
                                                                        .configurationRevision;
                                                                renderQualityAttachmentSeriesWritten = true;
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        if (!waitResult.Reached() ||
                            (!options.common.screenshotPath.empty() &&
                             captureFrame && captureQueued &&
                             !(windowFrame ? windowFrameWritten : screenshotWritten)) ||
                            (options.common.pixelProbeEnabled && captureFrame &&
                             captureQueued && !pixelProbeCaptured))
                        {
                            if (error.empty())
                            {
                                error = captureFrame && captureQueued &&
                                                !diagnostics.lastCapture.message.empty()
                                            ? diagnostics.lastCapture.message
                                            : "Finite sample frame did not complete: " +
                                                  DescribeFrameWait(
                                                      waitResult,
                                                      targetSequence);
                            }
                            engine.RequestShutdown();
                        }
                    }

                    if ((benchmarkSeriesEnabled || profileSceneGI) && !error.empty())
                    {
                        // Keep the original exact-wait failure (including a
                        // suspended window). No stale frame may enter the series.
                        break;
                    }
                    if (options.sceneGI && sceneGIActivated && !benchmarkSeriesEnabled && !options.HasPerformanceSession() &&
                        options.common.frames > 0 && options.common.screenshotPath.empty() &&
                        hasCompletedRequestedTicks() && !finishSceneGI(diagnostics.lastPresentedFrameSequence, false))
                    {
                        error = sceneGIFailure;
                        engine.RequestShutdown();
                        break;
                    }
                    SampleRenderDiagnostics frameReadinessDiagnostics =
                        MakeSampleRenderDiagnostics(diagnostics, engine,
                            presentedEngine ? &*presentedEngine : nullptr);
                    const bool roomGISsrCapture = options.roomGISsr && captureQueued &&
                        (screenshotWritten || pixelProbeCaptured);
                    const bool roomGISsrFinalPresentation = options.roomGISsr && options.common.frames > 0 &&
                        options.common.screenshotPath.empty() && !options.common.pixelProbeEnabled &&
                        hasCompletedRequestedTicks() && HasSampleRoomGISsrWarmupEvidence(frameReadinessDiagnostics);
                    if (error.empty() && (roomGISsrCapture || roomGISsrFinalPresentation))
                    {
                        const uint64 target = roomGISsrCapture
                            ? captureCarryingFrameSequence : diagnostics.lastPresentedFrameSequence;
                        // A delayed GI readback belongs to its submitting frame. Keep this
                        // presentation fixed while the Render owner observes its GPU fence.
                        const auto matchesCapture = [&]()
                        {
                            if (!options.roomGILayers)
                                return HasSampleRoomGISsrCaptureEvidence(frameReadinessDiagnostics, target);
                            if (!options.roomGILights)
                                return false;
                            const auto& mode = *options.roomGILights;
                            const uint32 lights = mode == "off" ? 0u : (mode == "red" || mode == "blue") ? 1u : 2u;
                            return HasSampleRoomLayeredSsrCaptureEvidence(
                                frameReadinessDiagnostics, target, lights, mode == "jump");
                        };
                        while (!matchesCapture())
                        {
                            const auto& failure = diagnostics.lastFailure;
                            if (diagnostics.lifecycle == RenderLifecycleState::Failed ||
                                (failure.available && failure.runtime.resultClass >= RenderResultClass::FrameFatal))
                            {
                                error = "Render runtime failed while waiting for room GI/SSR";
                                if (failure.available)
                                {
                                    error += " (code=" + std::to_string(static_cast<uint32>(failure.runtime.code)) +
                                        ", nativeError=" + std::to_string(failure.runtime.nativeError) +
                                        ", context=" + failure.context + ", message=" + failure.runtime.message + ")";
                                }
                            }
                            else if (target == 0)
                                error = "Room GI/SSR capture has no target frame";
                            else if (diagnostics.lastPresentedFrameSequence > target)
                                error = "A newer presentation superseded the room GI/SSR capture target";
                            else if (diagnostics.lastPresentedFrameSequence < target)
                                error = "Room GI/SSR capture target has no matching presentation";
                            else if (engine.ShouldShutdown())
                                error = "Engine shutdown interrupted the room GI/SSR capture wait";
                            else if (std::chrono::steady_clock::now() >= readinessDeadline)
                            {
                                readinessTimedOut = true;
                                error = "Room GI/SSR capture exceeded the readiness deadline";
                            }
                            if (!error.empty())
                            {
                                error += " (target=" + std::to_string(target) +
                                    ", presented=" + std::to_string(diagnostics.lastPresentedFrameSequence) +
                                    ", GI=" + std::to_string(frameReadinessDiagnostics.diffuseGIFrameSequence) +
                                    ", SSR=" + std::to_string(frameReadinessDiagnostics.presentedSSRTrace.frameSequence) + ")";
                                break;
                            }
                            diagnostics = frameDriver.PumpRenderProgressOnce();
                            frameReadinessDiagnostics = MakeSampleRenderDiagnostics(diagnostics, engine);
                        }
                        // This enclosed room used to present a nearly uniform
                        // rear wall after the tour moved the camera outside.
                        // Only qualify the finalized view, never a delayed warmup.
                        if (error.empty() && options.showcaseTour && options.sampleId == "authored-living-room" &&
                            options.showcaseProfile == SampleShowcaseProfile::Cinematic &&
                            frameReadinessDiagnostics.diffuseGIHits <
                                frameReadinessDiagnostics.diffuseGIRays / 100u +
                                (frameReadinessDiagnostics.diffuseGIRays % 100u != 0))
                        {
                            error = "Living room tour GI hit rate below 1% at frame " + std::to_string(target);
                        }
                        if (!error.empty())
                        {
                            engine.RequestShutdown();
                            break;
                        }
                        completedRoomGIFrame = std::make_unique<RenderDiagnosticsSnapshot>(diagnostics);
                    }
                    sample->ObserveDiagnostics(
                        frameReadinessDiagnostics,
                        context.assessment);
                    sampleReadiness = sample->GetReadiness(
                        frameReadinessDiagnostics);
                    sampleReady = sampleReadiness.IsReady();
                    readinessReason = sampleReady
                                          ? std::string{}
                                          : sampleReadiness.reason;
                    if (sampleReadiness.IsFailed())
                    {
                        readinessFailed = true;
                        error = readinessReason.empty()
                                    ? "Sample asynchronous asset activation failed"
                                    : readinessReason;
                        engine.RequestShutdown();
                    }
                    if (sampleReady &&
                        !firstModelFramePresentedRecorded &&
                        diagnostics.lastPresentedFrameSequence > 0)
                    {
                        Diagnostics::RecordTraceInstant(
                            startupTraceContext,
                            "FirstModelFramePresented",
                            {{"frameSequence",
                              diagnostics.lastPresentedFrameSequence}});
                        firstModelFramePresentedRecorded = true;
                    }
                    if (sampleReady &&
                        diagnostics.lastPresentedFrameSequence > 0 &&
                        !assessmentStableRecorded)
                    {
                        if (!assessmentActionAppliedRecorded)
                        {
                            static_cast<void>(assessmentSession.RecordCheckpoint(
                                AssessmentCheckpoints::ActionApplied));
                            assessmentActionAppliedRecorded = true;
                        }
                        static_cast<void>(assessmentSession.RecordCheckpoint(
                            AssessmentCheckpoints::ScenarioStable));
                        static_cast<void>(RecordRuntimeAssessmentSnapshot(
                            assessmentSession, worldRequirements.world.features.physics,
                            AssessmentCheckpoints::ScenarioStable,
                            scene,
                            &resourceDiagnosticsView,
                            runtimeServices,
                            &diagnostics,
                            &engine,
                            1,
                            requireGpuTiming));
                        assessmentStableRecorded = true;
                    }

                    if (renderQualityPerformanceRequestAccepted && !options.showcaseGpuPassReportPath.empty())
                    {
                        const uint64 source = diagnostics.lastPresentedFrameSequence;
                        const auto& observed = frameReadinessDiagnostics;
                        if (!sampleReady || !deterministicEpochActive || source == 0 ||
                            diagnostics.lastPublishedFrameSequence != source ||
                            diagnostics.lastSubmittedFrameSequence != source ||
                            diagnostics.surfaceWidth != options.common.width ||
                            diagnostics.surfaceHeight != options.common.height ||
                            !observed.opaqueExecutionCompleted ||
                            (!showcasePassObservations.empty() &&
                             source != showcasePassObservations.back().sourceFrameSequence + 1))
                        {
                            error = "Showcase GPU profiling lost scene readiness, extent or exact presentation";
                            engine.RequestShutdown();
                            break;
                        }
                        if (profileSceneGI)
                        {
                            // The arming presentation is outside the session. Check every subsequent
                            // source, including the first warm-up frame, without waiting on its readback.
                            if (!sceneGIActivated || !sceneGIProfileStartFrame || source <= sceneGIProfileStartFrame ||
                                source - sceneGIProfileStartFrame != renderQualityPerformanceHostFrames ||
                                renderQualityPerformanceHostFrames != showcasePassObservations.size() + 1u ||
                                deterministicTick != options.captureTick + renderQualityPerformanceHostFrames ||
                                !ValidateSceneGIFrame(diagnostics, source, false, options.sceneGISampling.Flags(),
                                                      options.sceneGISampling.surfaceMode, options.sceneGISampling.radianceMode,
                                                      options.sceneGISampling.adaptiveMode, SceneGIFrameCheck::Presentation, sceneGIFailure))
                            {
                                if (sceneGIFailure.empty())
                                    sceneGIFailure = "Scene GI profiling skipped a session presentation";
                                error = sceneGIFailure;
                                engine.RequestShutdown();
                                break;
                            }
                        }
                        showcasePassObservations.push_back({
                            .sourceFrameSequence = source,
                            .selectedTier = observed.renderPolicySelectedTier,
                            .executedTier = observed.renderPolicyExecutedTier,
                            .tierFallbackReason = observed.renderPolicyTierFallbackReason,
                            .directOpaqueDraws = observed.gpuDrivenOpaqueDirectDrawCount,
                            .indirectOpaqueBatches = observed.gpuDrivenOpaqueIndirectBatchCount,
                            .indirectSourcePackets = observed.gpuDrivenOpaqueSubmittedSourcePacketCount,
                            .visibleObjects = observed.visibleObjectCount,
                            .directionalShadowDraws = observed.directionalShadowDrawCount,
                            .localShadowDraws = observed.localShadowCasterDrawCount,
                            .sceneGIExecuted = profileSceneGI,
                        });
                    }

                    if (benchmarkSeriesEnabled)
                    {
                        if (!deterministicEpochActive)
                        {
                            if (!sampleReady && executedFrames >= readinessWaitBudget.maximumFrames)
                            {
                                error = "Benchmark readiness exceeded its frame budget: " + readinessReason;
                                engine.RequestShutdown();
                                break;
                            }
                            continue;
                        }

                        const uint64 sequence = diagnostics.lastPresentedFrameSequence;
                        if (options.sceneGI &&
                            !ValidateSceneGIFrame(diagnostics, sequence, *options.sceneGI == "lit",
                                                  options.sceneGISampling.Flags(), options.sceneGISampling.surfaceMode,
                                                  options.sceneGISampling.radianceMode, options.sceneGISampling.adaptiveMode,
                                                  SceneGIFrameCheck::Presentation, error))
                        {
                            engine.RequestShutdown();
                            break;
                        }
                        if (benchmarkSurfaceGeneration == 0)
                        {
                            benchmarkSurfaceGeneration = diagnostics.surfaceGeneration;
                        }
                        const RenderCpuFrameTimingDiagnostics& cpu = diagnostics.cpuFrameTiming;
                        if (!sampleReady || sequence == 0 ||
                            diagnostics.surfaceGeneration != benchmarkSurfaceGeneration ||
                            diagnostics.surfaceWidth != options.common.width ||
                            diagnostics.surfaceHeight != options.common.height ||
                            cpu.sourceFrameSequence != sequence || !cpu.phases.IsAvailable() ||
                            ResolveActualRenderPath(options.renderPath, frameReadinessDiagnostics) !=
                                GetSampleRenderPathName(options.renderPath))
                        {
                            error = "Benchmark tick " + std::to_string(deterministicTick) +
                                    " lost its presented frame, surface, timing or executed path: " +
                                    readinessReason;
                            engine.RequestShutdown();
                            break;
                        }

                        if (deterministicTick > BenchmarkWarmupFrames)
                        {
                            const uint64 presentIntervalNs = cpu.presentIntervalNanoseconds;
                            if (options.showcaseProfile != SampleShowcaseProfile::Legacy &&
                                presentIntervalNs == 0)
                            {
                                error = "Showcase benchmark is missing the native presentation interval";
                                engine.RequestShutdown();
                                break;
                            }
                            if (!benchmarkFrames.empty() && sequence != benchmarkFrames.back().sequence + 1u)
                            {
                                error = "Benchmark frame sequence is discontinuous at tick " +
                                    std::to_string(deterministicTick) + ", previous=" +
                                    std::to_string(benchmarkFrames.back().sequence) + ", presented=" +
                                    std::to_string(sequence) + ", published=" +
                                    std::to_string(diagnostics.lastPublishedFrameSequence);
                                engine.RequestShutdown();
                                break;
                            }
                            if (captureGraphSetup &&
                                (!cpu.phases.GetValue()->handoff || !cpu.graphSetup ||
                                 !cpu.graphSetup->complete ||
                                 cpu.graphSetup->sourceFrameSequence != sequence ||
                                 cpu.graphSetup->measurements.empty()))
                            {
                                error = "The detailed render setup sample is unavailable or belongs to another frame";
                                engine.RequestShutdown();
                                break;
                            }
                            SampleBenchmarkFrame& frame = benchmarkFrames.emplace_back();
                            frame.preparedAhead = ahead.has_value();
                            frame.tick = deterministicTick;
                            frame.sequence = sequence;
                            frame.cpu = *cpu.phases.GetValue();
                            frame.presentIntervalNs = presentIntervalNs;
                            frame.graphSetup = cpu.graphSetup;
                            frame.visibleObjects = frameReadinessDiagnostics.visibleObjectCount;
                            frame.packetReferenceCount =
                                diagnostics.frameFeatures.policy.selectedPlan.packetReferenceCount;
                            frame.executedTier = frameReadinessDiagnostics.renderPolicyExecutedTier;
                            frame.selectedTier = frameReadinessDiagnostics.renderPolicySelectedTier;
                            frame.tierFallbackReason = frameReadinessDiagnostics.renderPolicyTierFallbackReason;
                            frame.directOpaqueDraws = frameReadinessDiagnostics.gpuDrivenOpaqueDirectDrawCount;
                            frame.virtualGeometryBatches = frameReadinessDiagnostics.virtualGeometryBatchCount;
                            frame.virtualGeometryCommands = frameReadinessDiagnostics.virtualGeometryCommandCount;
                            if (geometryRequested &&
                                !IsSampleShowcaseSubmissionReady(options.renderPath, frameReadinessDiagnostics))
                            {
                                error = "Invalid mixed geometry submission for measured presentation";
                                engine.RequestShutdown();
                                break;
                            }
                            frame.indirectOpaqueBatches = frameReadinessDiagnostics.gpuDrivenOpaqueIndirectBatchCount;
                            frame.indirectSourcePackets = frameReadinessDiagnostics.gpuDrivenOpaqueSubmittedSourcePacketCount;
                            frame.deferredInstancing = frameReadinessDiagnostics.deferredInstancing;
                            if (frameReadinessDiagnostics.opaqueExecutedDrawCountAvailable)
                            {
                                frame.opaqueDraws = frameReadinessDiagnostics.opaqueExecutedDrawCount;
                            }
                            frame.directionalShadowDraws = frameReadinessDiagnostics.directionalShadowDrawCount;
                            frame.localShadowDraws = frameReadinessDiagnostics.localShadowCasterDrawCount;
                            frame.gpuSceneAllocationBytes = frameReadinessDiagnostics.gpuSceneAllocationBytes;
                            frame.gpuSceneUploadBytes = frameReadinessDiagnostics.gpuSceneFrameUploadBytes;
                            frame.deviceLocalBudgetBytes = cpu.deviceLocalBudgetBytes;
                            frame.deviceLocalUsageBytes = cpu.deviceLocalUsageBytes;
                            frame.memoryQuerySupported = cpu.memoryQuerySupported;
                            frame.memoryQueryNanoseconds = cpu.memoryQueryNanoseconds;
                            frame.sampleUpdateNs = sampleUpdateNs;
                            frame.engineTickNs = engineTickNs;
                            frame.frameWaitNs = hostWaitNs;
                            frame.extractionNs = diagnostics.frameFeatures.extraction.extractionDurationNanoseconds;
                            frame.hostToSampleNs = hostElapsed(hostBegin);
                        }
                        RecordBenchmarkGpuTiming(benchmarkFrames,
                                                 diagnostics.recentGpuFrameTimingSamples);
                        if (benchmarkFrames.size() < options.common.frames)
                            continue;

                        // Keep the scene alive and issue no replacement frames when
                        // waiting for the last measured Graphics completion.
                        while (!benchmarkFrames.back().gpu &&
                               std::none_of(benchmarkFrames.begin(), benchmarkFrames.end(),
                                   [](const SampleBenchmarkFrame& frame) { return frame.gpuReadbackFailed; }) &&
                               !engine.ShouldShutdown() &&
                               std::chrono::steady_clock::now() < readinessDeadline)
                        {
                            diagnostics = frameDriver.PumpRenderProgressOnce();
                            RecordBenchmarkGpuTiming(benchmarkFrames,
                                                 diagnostics.recentGpuFrameTimingSamples);
                            std::this_thread::yield();
                        }
                        const size_t gpuSampleCount = static_cast<size_t>(std::count_if(
                            benchmarkFrames.begin(), benchmarkFrames.end(),
                            [](const SampleBenchmarkFrame& frame) { return frame.gpu.has_value(); }));
                        if (gpuSampleCount != benchmarkFrames.size())
                        {
                            error = "Benchmark Graphics timing coverage was insufficient: " +
                                    std::to_string(gpuSampleCount) + "/" +
                                    std::to_string(benchmarkFrames.size());
                        }
                        if (options.sceneGI && error.empty() && !finishSceneGI(benchmarkFrames.back().sequence, false))
                            error = sceneGIFailure;
                        engine.RequestShutdown();
                        break;
                    }

                    if (sampleReady && lifetimeQualification)
                    {
                        if (!lifetimeReadyStarted)
                        {
                            lifetimeReadyStart =
                                std::chrono::steady_clock::now();
                            lifetimeReadyStarted = true;
                            lifetimeSurface.Begin(diagnostics.surfaceWidth,
                                                  diagnostics.surfaceHeight,
                                                  diagnostics.surfaceGeneration);
                        }

                        const auto surfaceObservation = lifetimeSurface.Observe(
                            diagnostics.surfaceWidth, diagnostics.surfaceHeight,
                            diagnostics.surfaceGeneration);
                        if (surfaceObservation == SampleSurfaceObservation::UnexpectedChange)
                        {
                            error = "Unexpected native surface change during lifetime qualification: expected=" +
                                std::to_string(lifetimeSurface.GetExpectedWidth()) + "x" +
                                std::to_string(lifetimeSurface.GetExpectedHeight()) + " actual=" +
                                std::to_string(diagnostics.surfaceWidth) + "x" +
                                std::to_string(diagnostics.surfaceHeight) + " generation=" +
                                std::to_string(diagnostics.surfaceGeneration);
                            lifetimeQualification->Fail(error);
                            engine.RequestShutdown();
                        }
                        if (surfaceObservation == SampleSurfaceObservation::ResizeAccepted)
                        {
                            // The post-wait diagnostics already contain the
                            // renderer-accepted extent, while the ordinary
                            // sample viewport callback runs at the start of
                            // the next outer tick. Begin lifetime settling
                            // now so this first resized frame is never checked
                            // against the prior extent's allocation plateau.
                            lifetimeQualification->NotifyResize();
                            resizePending = false;
                        }

                        const uint64 elapsedMs = static_cast<uint64>(
                            std::chrono::duration_cast<
                                std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() -
                                lifetimeReadyStart)
                                .count());
                        lifetimeQualification->Observe(
                            diagnostics,
                            CaptureSampleProcessMemory(),
                            elapsedMs);

                        // A qualification resize may leave the native surface
                        // at its alternate extent when the observation window
                        // completes. Restore the requested baseline before
                        // queuing the final capture so capture metadata, the
                        // swap chain, and the sample camera agree on one extent.
                        if (lifetimeQualification->IsComplete() &&
                            !lifetimeQualification->HasFailed() &&
                            !options.common.screenshotPath.empty() &&
                            !resizePending &&
                            (diagnostics.surfaceWidth != options.common.width ||
                             diagnostics.surfaceHeight != options.common.height))
                        {
                            pendingResizeWidth = options.common.width;
                            pendingResizeHeight = options.common.height;
                            if (!lifetimeSurface.Request(pendingResizeWidth, pendingResizeHeight) ||
                                !window->RequestResize(pendingResizeWidth,
                                                       pendingResizeHeight))
                            {
                                lifetimeQualification->Fail(
                                    "Failed to restore the capture surface extent");
                                error =
                                    "Failed to restore the capture surface extent";
                                engine.RequestShutdown();
                            }
                            else
                            {
                                resizePending = true;
                            }
                        }

                        if (lifetimeQualification->IsComplete() &&
                            !lifetimeQualification->HasFailed() &&
                            !options.common.screenshotPath.empty() &&
                            !qualificationCapturePrepared &&
                            !resizePending &&
                            diagnostics.surfaceWidth == options.common.width &&
                            diagnostics.surfaceHeight == options.common.height)
                        {
                            if (!sample->PrepareQualificationCapture(
                                    context, error))
                            {
                                if (error.empty())
                                {
                                    error =
                                        "Sample failed to prepare its deterministic qualification capture";
                                }
                                lifetimeQualification->Fail(error);
                                engine.RequestShutdown();
                            }
                            else
                            {
                                qualificationCapturePrepared = true;
                            }
                        }

                        if (lifetimeQualification->HasFailed())
                        {
                            const auto& failures =
                                lifetimeQualification->GetReport().failures;
                            error = failures.empty()
                                        ? "Model Viewer lifetime qualification failed"
                                        : failures.front();
                            engine.RequestShutdown();
                        }
                        else if (!resizePending &&
                                 lifetimeQualification->ShouldRequestResize())
                        {
                            const uint32 alternateWidth =
                                options.common.width + 32u;
                            const uint32 alternateHeight =
                                options.common.height + 18u;
                            pendingResizeWidth = resizeToAlternateExtent
                                                     ? alternateWidth
                                                     : options.common.width;
                            pendingResizeHeight = resizeToAlternateExtent
                                                      ? alternateHeight
                                                      : options.common.height;
                            resizeToAlternateExtent =
                                !resizeToAlternateExtent;
                            if (!lifetimeSurface.Request(pendingResizeWidth, pendingResizeHeight) ||
                                !window->RequestResize(pendingResizeWidth,
                                                       pendingResizeHeight))
                            {
                                lifetimeQualification->Fail(
                                    "Formal native window resize request failed");
                                error =
                                    "Formal native window resize request failed";
                                engine.RequestShutdown();
                            }
                            else
                            {
                                resizePending = true;
                            }
                        }
                    }

                    if (options.HasPerformanceSession() &&
                        !renderQualityPerformanceRequestAccepted &&
                        HasMissedRenderQualityPerformanceSessionStart(
                            sampleReady,
                            deterministicEpochActive,
                            deterministicTick,
                            options.captureTick))
                    {
                        error = sampleReady
                            ? "GFX24 performance session missed its declared deterministic session-start tick"
                            : "GFX24 performance sample was not Ready at its declared deterministic session-start tick";
                        engine.RequestShutdown();
                        break;
                    }

                    if (options.HasPerformanceSession() &&
                        !renderQualityPerformanceRequestAccepted &&
                        ShouldArmRenderQualityPerformanceSession(
                            sampleReady,
                            deterministicEpochActive,
                            deterministicTick,
                            options.captureTick))
                    {
                        std::error_code outputExistsError;
                        if (std::filesystem::exists(
                                options.GetPerformanceReportPath(),
                                outputExistsError) ||
                            outputExistsError)
                        {
                            error =
                                "GFX24 performance output already exists or cannot be inspected";
                            engine.RequestShutdown();
                            break;
                        }

                        renderQualityPerformanceHostProvenance.runId =
                            ReadEnvironmentString("RVX_VALIDATION_RUN_ID");
                        renderQualityPerformanceHostProvenance.adapterName =
                            diagnostics.adapterName;
                        renderQualityPerformanceHostProvenance.driverVersion =
                            diagnostics.driverVersion;
                        renderQualityPerformanceHostProvenance.osBuild =
                            options.qualificationPerformanceOsBuild;
                        renderQualityPerformanceHostProvenance.capabilityHash =
                            diagnostics.capabilityReportSha256;
                        if (renderQualityPerformanceHostProvenance.runId.empty() ||
                            renderQualityPerformanceHostProvenance.adapterName.empty() ||
                            renderQualityPerformanceHostProvenance.driverVersion.empty() ||
                            renderQualityPerformanceHostProvenance.osBuild.empty() ||
                            renderQualityPerformanceHostProvenance.capabilityHash.empty())
                        {
                            error =
                                "GFX24 performance session cannot freeze complete host provenance";
                            engine.RequestShutdown();
                            break;
                        }
                        if (profileSceneGI)
                            sceneGIProfileStartFrame = diagnostics.lastPresentedFrameSequence;
                        renderQualityPerformanceRequestAccepted =
                            render->RequestRenderQualityPerformanceSession();
                        if (!renderQualityPerformanceRequestAccepted)
                        {
                            error =
                                "Render runtime rejected the GFX24 performance session request";
                            engine.RequestShutdown();
                            break;
                        }
                        // The scene readiness timeout and this fixed
                        // completion-owned run are independent budgets.  A
                        // slow but valid resource activation must not consume
                        // the time reserved for its 360 session submissions
                        // and terminal GPU drain.
                        renderQualityPerformanceDeadline =
                            std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(
                                readinessWaitBudget.timeoutMs);
                        // Per-presentation waits must use the same session deadline.
                        readinessDeadline = *renderQualityPerformanceDeadline;
                        // The request is consumed by the Render owner. Begin
                        // regular exact Graphics submissions on the next host
                        // iteration so no pre-session frame is counted.
                        continue;
                    }

                    if (ShouldDeferGenericFiniteCompletion(
                            renderQualityPerformanceRequestAccepted))
                    {
                        // Performance owns its exact 60 + 300 submission
                        // lifetime.  The generic finite-frame completion
                        // policy below would otherwise see its one-frame
                        // host sentinel as complete after the first measured
                        // submission and tear down the session before its
                        // Render-owned evidence can drain.
                        continue;
                    }

                    // A drain-capable sample has proved all ordinary scene,
                    // resource, and upload conditions on a completed frame.
                    // Do not let another normal host tick manufacture a new
                    // submission-retirement entry before the final capture
                    // frame is queued.
                    const bool finalDrainQualificationReady =
                        lifetimeQualification == nullptr &&
                        CanBeginFinalRenderDrain(
                            executedFrames,
                            options.common.frames,
                            readinessWaitBudget.maximumFrames);
                    if (temporalCapture.Enabled() && deterministicEpochActive &&
                        (!sampleReady || (windowFrame && !windowFrameWritten)))
                    {
                        if (error.empty())
                            error = "Temporal capture lost a frame or sample readiness in the deterministic epoch";
                        engine.RequestShutdown();
                        break;
                    }
                    if (!temporalCapture.Enabled() && effectiveReadyWait && !sampleReady &&
                        finalDrainQualificationReady &&
                        std::chrono::steady_clock::now() < readinessDeadline &&
                        sample->ShouldBeginFinalRenderDrain(
                            frameReadinessDiagnostics))
                    {
                        finalRenderDrainRequested = true;
                        continue;
                    }

                    if (options.common.frames == 0)
                    {
                        continue;
                    }
                    if (!effectiveReadyWait &&
                        hasCompletedRequestedTicks())
                    {
                        engine.RequestShutdown();
                    }
                    else if (effectiveReadyWait)
                    {
                        const bool readyAndCaptured =
                            sampleReady &&
                            (options.common.screenshotPath.empty() ||
                             screenshotWritten) &&
                            (!options.common.pixelProbeEnabled ||
                             pixelProbeCaptured) &&
                            (options.qualificationBundlePath.empty() ||
                             renderQualityBundleWritten) &&
                            (options.qualificationSeriesPath.empty() ||
                             renderQualityAttachmentSeriesWritten) &&
                            (!qualificationEnabled ||
                             (gpuSceneCullingQualificationTargetFrameSequence != 0 &&
                              hasQualificationComparison(
                                  frameReadinessDiagnostics) &&
                              qualificationMatchesTargetFrame(
                                  frameReadinessDiagnostics,
                                  gpuSceneCullingQualificationTargetFrameSequence))) &&
                            (!exposureQualificationProbeEnabled ||
                             (exposureQualificationProbeTargetFrameSequence != 0 &&
                              hasExposureProbeForTarget(
                                  diagnostics,
                                  exposureQualificationProbeTargetFrameSequence))) &&
                            (!ambientOcclusionQualificationProbeEnabled ||
                             (ambientOcclusionQualificationProbeTargetFrameSequence != 0 &&
                              hasAmbientOcclusionProbeForTarget(
                                  diagnostics,
                                  ambientOcclusionQualificationProbeTargetFrameSequence))) &&
                            (!hiZReflectionQualificationProbeEnabled ||
                             (hiZReflectionQualificationProbeTargetFrameSequence != 0 &&
                              hasHiZReflectionProbeForTarget(
                                  diagnostics,
                                  hiZReflectionQualificationProbeTargetFrameSequence))) &&
                            (!toonOutlineQualificationProbeEnabled ||
                             (toonOutlineQualificationProbeTargetFrameSequence != 0 &&
                              hasToonOutlineProbeForTarget(
                                  diagnostics,
                                  toonOutlineQualificationProbeTargetFrameSequence)));
                        const bool requestedRunComplete =
                            lifetimeQualification
                                ? lifetimeQualification->IsComplete() &&
                                      !lifetimeQualification->HasFailed()
                                : hasCompletedRequestedTicks();
                        if (requestedRunComplete &&
                            readyAndCaptured)
                        {
                            engine.RequestShutdown();
                        }
                        else if (!sampleReady &&
                                 (executedFrames >=
                                      readinessWaitBudget.maximumFrames ||
                                  std::chrono::steady_clock::now() >=
                                      readinessDeadline))
                        {
                            readinessTimedOut = true;
                            error = "Sample readiness wait expired";
                            if (!readinessReason.empty())
                            {
                                error += ": " + readinessReason;
                            }
                            engine.RequestShutdown();
                        }
                    }
                }
            }

            // Capture the completed scenario while Render is still live.
            // Teardown below publishes the empty-scene revision before the
            // completion-owned render runtime is drained.
            if (completedSceneGIFrame)
                diagnostics = std::move(*completedSceneGIFrame);
            else
                diagnostics = completedRoomGIFrame
                    ? std::move(*completedRoomGIFrame) : render->GetDiagnosticsSnapshot();

            SampleRenderDiagnostics sampleRenderDiagnostics =
                MakeSampleRenderDiagnostics(
                    diagnostics,
                    engine);
            if (resourceConfig.useCookedRasterOrder && options.common.diagnostics &&
                diagnostics.frameFeatures.available && diagnostics.frameFeatures.rendered &&
                diagnostics.frameFeatures.frameSequence == diagnostics.lastPresentedFrameSequence &&
                diagnostics.lastPresentedFrameSequence != 0)
            {
                sampleRenderDiagnostics.recordedOpaqueSourceOrderHash =
                    diagnostics.frameFeatures.instancing.recordedOpaqueSourceOrderHash;
                sampleRenderDiagnostics.recordedCookedOrderPackets =
                    diagnostics.frameFeatures.instancing.recordedCookedOrderPackets;
            }
            if (qualificationEnabled)
            {
                if (directRasterReadbackQualificationEnabled)
                {
                    sampleRenderDiagnostics
                        .directOpaqueRasterReadbackQualificationTargetFrameSequence =
                        gpuSceneCullingQualificationTargetFrameSequence;
                    sampleRenderDiagnostics
                        .directOpaqueRasterReadbackQualificationTargetPublishedSequence =
                        gpuSceneCullingQualificationTargetPublishedSequence;
                    sampleRenderDiagnostics
                        .directOpaqueRasterReadbackQualificationTargetSubmittedSequence =
                        gpuSceneCullingQualificationTargetSubmittedSequence;
                    sampleRenderDiagnostics
                        .directOpaqueRasterReadbackQualificationTargetPresentedSequence =
                        gpuSceneCullingQualificationTargetPresentedSequence;
                }
                else
                {
                    sampleRenderDiagnostics.gpuSceneQualificationTargetFrameSequence =
                        gpuSceneCullingQualificationTargetFrameSequence;
                    sampleRenderDiagnostics.gpuSceneQualificationTargetPublishedSequence =
                        gpuSceneCullingQualificationTargetPublishedSequence;
                    sampleRenderDiagnostics.gpuSceneQualificationTargetSubmittedSequence =
                        gpuSceneCullingQualificationTargetSubmittedSequence;
                    sampleRenderDiagnostics.gpuSceneQualificationTargetPresentedSequence =
                        gpuSceneCullingQualificationTargetPresentedSequence;
                }
            }
            if (setupSucceeded)
            {
                sample->ObserveDiagnostics(
                    sampleRenderDiagnostics,
                    context.assessment);
            }
            const RenderFrameFeatureDiagnostics& features =
                diagnostics.frameFeatures;
            sampleReadiness = setupSucceeded
                                  ? sample->GetReadiness(
                                        sampleRenderDiagnostics)
                                  : SampleReadiness::Failed(
                                        error.empty()
                                            ? "Sample setup failed"
                                            : error);
            sampleReady = setupSucceeded && sampleReadiness.IsReady();
            readinessReason = sampleReady
                                  ? std::string{}
                                  : sampleReadiness.reason;
            if (sampleReadiness.IsFailed() && error.empty())
            {
                error = readinessReason.empty()
                            ? "Sample asynchronous asset activation failed"
                            : readinessReason;
            }
            std::string validationError;
            bool sampleResultValid =
                setupSucceeded && sampleReady &&
                sample->ValidateResult(sampleRenderDiagnostics,
                                       validationError);
            if (options.sceneGI)
            {
                // Interactive shutdown has no designated final presentation.
                // Keep observed failures, but never wait for or invent a readback.
                const bool requireReadback = options.common.frames > 0 ||
                    !options.common.screenshotPath.empty() || benchmarkSeriesEnabled;
                if (sceneGIFailure.empty())
                    sceneGIFailure = SceneGITransportFailure(features.diffuseGI);
                if (sceneGIFailure.empty() && (!sceneGIActivated || !features.diffuseGIRequested))
                    sceneGIFailure = "Scene GI was not active on the presented frame";
                if (sceneGIFailure.empty() && sampleRenderDiagnostics.sceneGI &&
                    (!MatchesSampleSceneGISampling(*sampleRenderDiagnostics.sceneGI, options.sceneGISampling.Flags(),
                                                   diagnostics.surfaceWidth, diagnostics.surfaceHeight,
                                                   options.sceneGISampling.surfaceMode,
                                                   sampleRenderDiagnostics.diffuseGIFrameSequence,
                                                   options.sceneGISampling.radianceMode, options.sceneGISampling.adaptiveMode,
                                                   HasSampleSceneGIAdaptiveHistory(sampleRenderDiagnostics.diffuseGIHistorySampled,
                                                                                   features.executionReceipt.postProcess)) ||
                     (options.sceneGISampling.gatherProbes &&
                      (diagnostics.surfaceWidth != options.common.width ||
                       diagnostics.surfaceHeight != options.common.height)) ||
                     (options.sceneGISampling.Flags() && !HasSampleSceneGISamplingBudget(
                         *sampleRenderDiagnostics.sceneGI, sampleRenderDiagnostics.diffuseGIRays,
                         sampleRenderDiagnostics.diffuseGIHits, sampleRenderDiagnostics.diffuseGITransmissionSegments))))
                    sceneGIFailure = "Presented scene GI sampling evidence disagrees with the request";
                if (sceneGIFailure.empty() && (diagnostics.lifecycle == RenderLifecycleState::Failed ||
                    (diagnostics.lastFailure.available &&
                     diagnostics.lastFailure.runtime.resultClass >= RenderResultClass::FrameFatal)))
                    sceneGIFailure = "Scene GI ended with a render failure";
                if (sceneGIFailure.empty() && requireReadback &&
                    (!completedSceneGIFrame || !sceneGITarget ||
                     (!options.common.screenshotPath.empty() && sceneGITarget != captureCarryingFrameSequence)))
                    sceneGIFailure = "Scene GI has no completed readback bound to the requested final frame";
                if (sceneGIFailure.empty() && benchmarkSeriesEnabled &&
                    (benchmarkFrames.empty() || benchmarkFrames.back().sequence != sceneGITarget ||
                     features.executionReceipt.frameIdentity.frameSequence != sceneGITarget ||
                     !features.executionReceipt.IsStructurallyValid() || !sampleRenderDiagnostics.sceneGI))
                    sceneGIFailure = "Scene GI benchmark lost its last measured execution receipt";
                if (sceneGIFailure.empty() && profileSceneGI &&
                    (!showcaseGpuReportPublished || showcasePassObservations.size() != showcaseSessionFrames ||
                     showcasePassObservations.back().sourceFrameSequence != sceneGITarget ||
                     features.executionReceipt.frameIdentity.frameSequence != sceneGITarget ||
                     !features.executionReceipt.IsStructurallyValid() || !sampleRenderDiagnostics.sceneGI))
                    sceneGIFailure = "Scene GI profiling lost its last measured execution receipt";
                if (!sceneGIFailure.empty())
                {
                    sampleResultValid = false;
                    validationError = sceneGIFailure;
                }
            }
            if (options.captureGeometrySurfaces)
            {
                if (SampleVirtualGeometry::MatchingSurfaces(diagnostics.lastCapture,
                        captureCarryingFrameSequence, options.captureWindow) &&
                    captureCarryingFrameSequence == diagnostics.lastPresentedFrameSequence &&
                    captureCarryingFrameSequence == diagnostics.lastSubmittedFrameSequence)
                    sampleRenderDiagnostics.geometrySurfaces = diagnostics.lastCapture.geometrySurfaces;
                else
                {
                    sampleResultValid = false;
                    validationError = "Missing GBuffer, depth or velocity for the presented frame";
                }
            }
            if (geometryRequested)
            {
                sampleRenderDiagnostics.virtualGeometryDiagnostic = resourceSubsystem->GetVirtualGeometryDiagnostic();
                if (options.internalMixedWorld && !sampleRenderDiagnostics.virtualGeometryDiagnostic.empty() &&
                    resourceSubsystem->GetVirtualGeometryState() == Resource::VirtualGeometryMeshState::Fallback)
                {
                    RVX_CORE_INFO("RVX_MIXED_PAGE_REJECT diagnostic={}",
                                  sampleRenderDiagnostics.virtualGeometryDiagnostic);
                }
                const auto activity = resourceSubsystem->GetVirtualGeometryPageActivity();
                if (activity && activity->copied)
                {
                    const auto& pages = activity->pages;
                    sampleRenderDiagnostics.geometryPageActivity = SampleGeometryPageActivity{
                        activity->assetId.value, activity->sourceRevision, activity->streamGeneration,
                        activity->epoch, activity->meshIndex, activity->firstPage, activity->pageCount,
                        activity->waitTicks, pages.submitted, pages.published, pages.evicted,
                        pages.inFlight, pages.residentPages, activity->handle.slot,
                        activity->handle.generation, activity->committedContentRevision,
                        activity->enqueueRetries};
                }
                if (sampleResultValid && (benchmarkSeriesEnabled || !options.common.screenshotPath.empty()) &&
                    (!activity || !activity->copied || !activity->assetId.IsValid() ||
                     !activity->streamGeneration || !activity->sourceRevision || !activity->epoch ||
                     !activity->handle.IsValid() || !activity->committedContentRevision ||
                     !sampleRenderDiagnostics.workBudget.enabled ||
                     activity->epoch != sampleRenderDiagnostics.workBudget.accounting.epoch ||
                     !activity->waitTicks || activity->meshIndex != geometry.source.meshIndex ||
                     !activity->pageCount || activity->pages.submitted != activity->pageCount ||
                     activity->pages.published != activity->pageCount || activity->pages.evicted != activity->pageCount ||
                     activity->pages.inFlight || activity->pages.residentPages))
                {
                    sampleResultValid = false;
                    validationError = "Missing complete CPU mesh page activity for this generation";
                }
                if (sampleResultValid && benchmarkSeriesEnabled &&
                    (benchmarkFrames.empty() ||
                     resourceSubsystem->GetVirtualGeometryState() != Resource::VirtualGeometryMeshState::Ready ||
                     std::any_of(benchmarkFrames.begin(), benchmarkFrames.end(), [](const auto& frame)
                     {
                         return frame.virtualGeometryBatches != 1u || !frame.virtualGeometryCommands ||
                             frame.opaqueDraws.has_value() || !frame.directOpaqueDraws ||
                             frame.indirectOpaqueBatches || frame.indirectSourcePackets;
                     })))
                {
                    sampleResultValid = false;
                    validationError = "Virtual geometry benchmark lost a selected submission on a measured frame";
                }
                if (sampleResultValid && !options.common.screenshotPath.empty())
                {
                    const auto& e = sampleRenderDiagnostics.virtualGeometry;
                    if (!sampleRenderDiagnostics.virtualGeometryRequested || !e ||
                        !activity || e->meshAssetId != activity->assetId.value ||
                        e->meshContentRevision != activity->committedContentRevision ||
                        e->meshSourceRevision != activity->sourceRevision ||
                        e->meshSlot != activity->handle.slot || e->meshGeneration != activity->handle.generation ||
                        e->streamGeneration != activity->streamGeneration ||
                        e->firstPage != activity->firstPage || e->pageCount != activity->pageCount ||
                        !SampleVirtualGeometry::Matches(diagnostics.lastCapture, captureCarryingFrameSequence,
                            options.captureWindow, sampleRenderDiagnostics.virtualGeometryBatchCount,
                            sampleRenderDiagnostics.virtualGeometryCommandCount) ||
                        e->frameSequence != diagnostics.lastPresentedFrameSequence ||
                        e->frameSequence != diagnostics.lastSubmittedFrameSequence ||
                        e->modelDigest != geometry.source.modelDigest || e->meshDigest != geometry.source.meshDigest ||
                        e->directoryDigest != geometry.directoryDigest || e->meshIndex != geometry.source.meshIndex ||
                        !e->visibleTriangles || !e->nonEmptyCommands ||
                        resourceSubsystem->GetVirtualGeometryState() != Resource::VirtualGeometryMeshState::Ready)
                    {
                        sampleResultValid = false;
                        validationError = "Virtual geometry target did not produce a verified, non-empty capture: " +
                            sampleRenderDiagnostics.virtualGeometryDiagnostic;
                    }
                }
            }
            if (sampleResultValid && options.roomGlobalIBL &&
                (!HasSamplePresentedRoomGlobalIBL(sampleRenderDiagnostics, diagnostics.lastPresentedFrameSequence) ||
                 !features.executionReceipt.lighting.iblExecutionReady ||
                 features.executionReceipt.frameIdentity.frameSequence != diagnostics.lastPresentedFrameSequence))
            {
                sampleResultValid = false;
                validationError = "Global IBL control requires a current texture IBL presentation without local probes or GI";
            }
            sampleValidationFailed =
                setupSucceeded && sampleReady && !sampleResultValid;
            if (!sampleResultValid && error.empty())
            {
                error = validationError.empty()
                            ? "Sample-specific completion contract failed"
                            : validationError;
            }
            if (!options.showcaseGpuPassReportPath.empty() && !showcaseGpuReportPublished && error.empty())
            {
                error = "Showcase GPU pass diagnostics ended before completion";
            }
            bool succeeded = error.empty() && sampleResultValid &&
                              diagnostics.backend != RHIBackendType::None &&
                              diagnostics.lastPresentedFrameSequence > 0 &&
                             features.available && features.renderAttempted &&
                             features.rendered && features.graphBuilt &&
                             features.graphCompiled &&
                             features.executionReceipt.available &&
                             features.executionReceipt.presented &&
                             features.executionReceipt.succeeded;
            if (lifetimeQualification)
            {
                if (!lifetimeQualification->IsComplete())
                {
                    lifetimeQualification->Fail(
                        error.empty()
                            ? "Lifetime qualification ended before completion"
                            : error);
                }
                succeeded &= lifetimeQualification->GetReport().pass;
            }
            if (options.common.backend != RHIBackendType::Auto)
            {
                succeeded &= diagnostics.backend == options.common.backend;
            }
            if (!options.common.screenshotPath.empty())
            {
                succeeded &= screenshotWritten;
            }
            if (succeeded && options.mediumStudy)
            {
                const auto observed = engine.GetRenderFrameSettings().volumetricLighting;
                const auto& request = context.renderSettings.volumetricLighting;
                if (observed.enabled != request.enabled || observed.density != request.density ||
                    observed.anisotropy != request.anisotropy || observed.temporalBlend != request.temporalBlend ||
                    observed.maxDistanceMeters != request.maxDistanceMeters ||
                    observed.heightFogBaseMeters != request.heightFogBaseMeters ||
                    observed.heightFogFalloffPerMeter != request.heightFogFalloffPerMeter ||
                    observed.enableTemporalReprojection != request.enableTemporalReprojection ||
                    observed.enableDirectionalShadowing != request.enableDirectionalShadowing ||
                    observed.enableLocalShadowing != request.enableLocalShadowing)
                {
                    succeeded = false;
                    error = "Medium settings changed before the reference presentation";
                }
                else
                {
                    RVX_CORE_INFO("RVX_MEDIA84 frame={} mode={} active={} sun={} local={} density={} "
                                  "g={} maxDistance={} base={} falloff={} temporal={} blend={}",
                        captureCarryingFrameSequence, *options.mediumStudy, observed.enabled ? 1 : 0,
                        observed.enableDirectionalShadowing ? 1 : 0, observed.enableLocalShadowing ? 1 : 0,
                        observed.density, observed.anisotropy, observed.maxDistanceMeters,
                        observed.heightFogBaseMeters, observed.heightFogFalloffPerMeter,
                        observed.enableTemporalReprojection ? 1 : 0, observed.temporalBlend);
                }
            }
            if (succeeded && options.displayStudy)
            {
                succeeded = SampleDisplayStudy::Write(options.common.screenshotPath, *options.displayStudy,
                    context.renderSettings.postProcess, diagnostics, captureCarryingFrameSequence, error);
            }
            if (options.common.pixelProbeEnabled)
            {
                succeeded &= pixelProbeCaptured &&
                             diagnostics.lastCapture
                                 .HasMatchingCompletedPixelProbe();
                if (!pixelProbeCaptured && error.empty())
                {
                    error = diagnostics.lastCapture.pixelProbe.message.empty()
                                ? "Pixel probe did not complete for the final capture frame"
                                : diagnostics.lastCapture.pixelProbe.message;
                }
            }
            if (qualificationEnabled)
            {
                const bool qualificationCompared =
                    hasQualificationComparison(sampleRenderDiagnostics);
                const bool qualificationMatched =
                    hasQualificationMatch(sampleRenderDiagnostics);
                succeeded &= gpuSceneCullingQualificationRequestAccepted &&
                             gpuSceneCullingQualificationTargetFrameSequence != 0 &&
                             gpuSceneCullingQualificationTargetPublishedSequence ==
                                 gpuSceneCullingQualificationTargetFrameSequence &&
                             gpuSceneCullingQualificationTargetSubmittedSequence ==
                                 gpuSceneCullingQualificationTargetFrameSequence &&
                             gpuSceneCullingQualificationTargetPresentedSequence ==
                                 gpuSceneCullingQualificationTargetFrameSequence &&
                             qualificationMatchesTargetFrame(
                                 sampleRenderDiagnostics,
                                 gpuSceneCullingQualificationTargetFrameSequence) &&
                             qualificationCompared && qualificationMatched;
                if (!gpuSceneCullingQualificationRequestAccepted &&
                    error.empty())
                {
                    error = directRasterReadbackQualificationEnabled
                        ? "Render runtime rejected the explicit Direct Opaque raster readback qualification request"
                        : "Render runtime rejected the explicit GPUScene culling qualification request";
                }
                else if (!qualificationCompared && error.empty())
                {
                    error = directRasterReadbackQualificationEnabled
                        ? "Direct Opaque raster readback qualification did not reach a post-fence comparison"
                        : "GPUScene culling qualification did not reach a post-fence comparison";
                }
                else if (!qualificationMatched && error.empty())
                {
                    error = directRasterReadbackQualificationEnabled
                        ? "Direct Opaque raster readback qualification reported a value mismatch"
                        : "GPUScene culling qualification reported a value mismatch";
                }
            }
            if (exposureQualificationProbeEnabled)
            {
                if (options.roomGILights &&
                    (!completedRoomGIFrame ||
                     exposureQualificationProbeTargetFrameSequence != captureCarryingFrameSequence ||
                     sampleRenderDiagnostics.diffuseGIFrameSequence != captureCarryingFrameSequence ||
                     !sampleRenderDiagnostics.pointLightsEnabled ||
                     (options.roomGILayers &&
                      (!sampleRenderDiagnostics.diffuseGIEnvironmentHistorySampled ||
                       !sampleRenderDiagnostics.diffuseGIEnvironmentHistoryCommitted ||
                       sampleRenderDiagnostics.diffuseGIEnvironmentHistoryFrameSequence != captureCarryingFrameSequence))))
                {
                    succeeded = false;
                    if (error.empty()) error = "Missing final point-light GI evidence on the captured exposure frame";
                }
                if (options.roomPointBounce &&
                    (!completedRoomGIFrame || exposureQualificationProbeTargetFrameSequence != captureCarryingFrameSequence ||
                     !HasSamplePointBounceCaptureEvidence(sampleRenderDiagnostics, *options.roomPointBounce,
                                                          captureCarryingFrameSequence)))
                {
                    succeeded = false;
                    if (error.empty()) error = "Missing final point-bounce evidence on the captured exposure frame";
                }
                const bool exposureProbeCompleted =
                    exposureQualificationProbeTargetFrameSequence != 0 &&
                    hasExposureProbeForTarget(
                        diagnostics,
                        exposureQualificationProbeTargetFrameSequence) &&
                    captureExecutionReceipt.has_value() &&
                    captureExecutionReceipt->frameIdentity.frameSequence ==
                        exposureQualificationProbeTargetFrameSequence &&
                    captureExecutionReceipt->postProcess.exposureProbeRequested &&
                    captureExecutionReceipt->postProcess.exposureProbeReady;
                succeeded &= exposureQualificationProbeRequestAccepted &&
                             exposureProbeCompleted;
                if (!exposureQualificationProbeRequestAccepted && error.empty())
                {
                    error =
                        "Render runtime rejected the explicit exposure qualification probe";
                }
                else if (!exposureProbeCompleted && error.empty())
                {
                    error =
                        "Exposure qualification probe did not complete for the capture frame";
                }
            }
            if (ambientOcclusionQualificationProbeEnabled)
            {
                const bool ambientOcclusionProbeCompleted =
                    ambientOcclusionQualificationProbeTargetFrameSequence != 0 &&
                    hasAmbientOcclusionProbeForTarget(
                        diagnostics,
                        ambientOcclusionQualificationProbeTargetFrameSequence) &&
                    captureExecutionReceipt.has_value() &&
                    captureExecutionReceipt->frameIdentity.frameSequence ==
                        ambientOcclusionQualificationProbeTargetFrameSequence &&
                    captureExecutionReceipt->ambientOcclusion.probeRequested &&
                    captureExecutionReceipt->ambientOcclusion.probeReady;
                succeeded &= ambientOcclusionQualificationProbeRequestAccepted &&
                             ambientOcclusionProbeCompleted;
                if (!ambientOcclusionQualificationProbeRequestAccepted &&
                    error.empty())
                {
                    error =
                        "Render runtime rejected the explicit ambient-occlusion qualification probe";
                }
                else if (!ambientOcclusionProbeCompleted && error.empty())
                {
                    error =
                        "Ambient-occlusion qualification probe did not complete for the capture frame";
                }
            }
            if (hiZReflectionQualificationProbeEnabled)
            {
                const bool hiZReflectionProbeCompleted =
                    hiZReflectionQualificationProbeTargetFrameSequence != 0 &&
                    hasHiZReflectionProbeForTarget(
                        diagnostics,
                        hiZReflectionQualificationProbeTargetFrameSequence) &&
                    captureExecutionReceipt.has_value() &&
                    captureExecutionReceipt->frameIdentity.frameSequence ==
                        hiZReflectionQualificationProbeTargetFrameSequence;
                succeeded &= hiZReflectionQualificationProbeRequestAccepted &&
                             hiZReflectionProbeCompleted;
                if (!hiZReflectionQualificationProbeRequestAccepted &&
                    error.empty())
                {
                    error =
                        "Render runtime rejected the explicit Hi-Z reflection qualification probe";
                }
                else if (!hiZReflectionProbeCompleted && error.empty())
                {
                    error =
                        "Hi-Z reflection qualification probe did not complete for the capture frame";
                }
            }
            if (toonOutlineQualificationProbeEnabled)
            {
                const bool toonOutlineProbeCompleted =
                    toonOutlineQualificationProbeTargetFrameSequence != 0 &&
                    hasToonOutlineProbeForTarget(
                        diagnostics,
                        toonOutlineQualificationProbeTargetFrameSequence) &&
                    captureExecutionReceipt.has_value() &&
                    captureExecutionReceipt->frameIdentity.frameSequence ==
                        toonOutlineQualificationProbeTargetFrameSequence &&
                    captureExecutionReceipt->toonLighting.IsExecutionReady() &&
                    captureExecutionReceipt->toonOutline.IsQualificationReady();
                succeeded &= toonOutlineQualificationProbeRequestAccepted &&
                             toonOutlineProbeCompleted;
                if (!toonOutlineQualificationProbeRequestAccepted &&
                    error.empty())
                {
                    error =
                        "Render runtime rejected the explicit Toon-outline qualification probe";
                }
                else if (!toonOutlineProbeCompleted && error.empty())
                {
                    error =
                        "Toon-outline qualification probe did not complete for the capture frame";
                }
            }
            if (!succeeded && error.empty())
            {
                error = "Sample did not produce a presented, compiled render frame";
            }

            if (!setupSucceeded)
            {
                static_cast<void>(assessmentSession.RecordFinding(
                    MakeHostFinding(
                        "SAMPLE.SETUP.FAILED",
                        "SAMPLE",
                        "SAMPLE.SCENARIO.COMPLETED",
                        AssessmentCheckpoints::ScenarioSetup,
                        FindingClass::ContractViolation,
                        FindingSeverity::Error,
                        FindingConfidence::Confirmed,
                        "Sample setup did not establish the requested scenario.",
                        "Setup completes and the scenario can enter its update loop.",
                        error.empty() ? "Setup returned false." : error,
                        true,
                        "The assessment scenario was not established.")));
            }
            if (readinessFailed)
            {
                static_cast<void>(assessmentSession.RecordFinding(
                    MakeHostFinding(
                        "SAMPLE.READINESS.FAILED",
                        "SAMPLE",
                        "SAMPLE.SCENARIO.COMPLETED",
                        AssessmentCheckpoints::ScenarioStable,
                        FindingClass::ContractViolation,
                        FindingSeverity::Error,
                        FindingConfidence::Confirmed,
                        "Sample readiness entered a terminal failure state.",
                        "The scenario reaches Ready with all required assets resident.",
                        readinessReason.empty() ? error : readinessReason,
                        true,
                        "A failed readiness state invalidates the qualification run.")));
            }
            if (readinessTimedOut)
            {
                static_cast<void>(assessmentSession.RecordFinding(
                    MakeHostFinding(
                        "SAMPLE.READINESS.TIMEOUT",
                        "SAMPLE",
                        "SAMPLE.SCENARIO.COMPLETED",
                        AssessmentCheckpoints::ScenarioStable,
                        FindingClass::ContractViolation,
                        FindingSeverity::Error,
                        FindingConfidence::Confirmed,
                        "Sample readiness did not complete within the bounded run.",
                        "The scenario reaches Ready before its frame and time limits.",
                        error,
                        true,
                        "The requested assessment actions never reached a stable checkpoint.")));
            }
            if (sampleValidationFailed)
            {
                static_cast<void>(assessmentSession.RecordFinding(
                    MakeHostFinding(
                        "SAMPLE.VALIDATION.FAILED",
                        "SAMPLE",
                        "SAMPLE.SCENARIO.COMPLETED",
                        AssessmentCheckpoints::ScenarioStable,
                        FindingClass::ContractViolation,
                        FindingSeverity::Error,
                        FindingConfidence::Confirmed,
                        "The sample-specific completion contract failed.",
                        "ValidateResult accepts the fully resident, presented scenario.",
                        validationError.empty() ? error : validationError,
                        true,
                        "The scenario-specific architecture probe failed.")));
            }

            const AssetContentVerificationSummary assetContentVerification =
                BuildAssetContentVerificationSummary(
                    resolvedAssets,
                    models,
                    environments,
                    animations,
                    particleEffects,
                    assessmentSession);
            const auto primaryModelContentReceipt =
                GetModelContentVerificationReceipt(models, resolvedAssets.model);
            // Preserve the long-standing Model primary-asset contract, but do
            // not manufacture a Model identity for effect-only scenarios.
            // A mixed scenario keeps its selected Model as primary; otherwise
            // the explicitly selected effect becomes the report's primary
            // asset and is backed by its own owner-thread verification receipt.
            const ResolvedSampleAsset* primaryAsset =
                resolvedAssets.model.selected ? &resolvedAssets.model : nullptr;
            std::optional<Resource::ResourceContentVerificationReceipt>
                primaryAssetContentReceipt = primaryModelContentReceipt;
            if (primaryAsset == nullptr && !sceneOptions.effectAssetId.empty())
            {
                const auto selectedEffect = std::find_if(
                    resolvedAssets.effects.begin(),
                    resolvedAssets.effects.end(),
                    [&sceneOptions](const ResolvedSampleAsset& asset)
                    {
                        return asset.selected &&
                               asset.entry.id == sceneOptions.effectAssetId;
                    });
                if (selectedEffect != resolvedAssets.effects.end())
                {
                    primaryAsset = &*selectedEffect;
                    primaryAssetContentReceipt =
                        GetEffectContentVerificationReceipt(
                            particleEffects, *selectedEffect);
                }
            }
            const SceneECS::SceneEcsDiagnosticsSnapshot reportSceneDiagnostics =
                scene->GetDiagnosticsSnapshot();
            const WorldEcsRuntimeServicesDiagnostics reportServiceDiagnostics =
                runtimeServices->GetRuntimeDiagnostics();

            SampleReport report;
            // The report is refined by successive fail-closed conjunctions
            // below.  Start from the neutral value so a fully successful run
            // is not permanently forced to false by the default member value.
            report.pass = true;
            report.schemaVersion = options.deterministicContractActive
                                       ? RVX_SAMPLE_REPORT_SCHEMA_VERSION
                                       : (options.common.pixelProbeEnabled &&
                                                  !options.common
                                                       .directOpaqueRasterReadbackQualificationEnabled
                                              ? RVX_SAMPLE_REPORT_PIXEL_PROBE_SCHEMA_VERSION
                                              : RVX_SAMPLE_REPORT_PRE_VISUAL_CONTRACT_SCHEMA_VERSION);
            report.validationRunId =
                ReadEnvironmentString("RVX_VALIDATION_RUN_ID");
            report.scenario.contractRevision = 0;
            report.scenario.phase = "not-applicable";
            report.sampleName = registeredInfo->id;
            report.category = "visual";
            report.showcaseProfile = options.showcaseProfile;
            report.roomGlobalIBL = options.roomGlobalIBL;
            report.showcaseTour = options.showcaseTour;
            report.requestedBackend = options.common.backend;
            report.backend = diagnostics.backend;
            startupTimeline.SetMetadata(
                "backend",
                std::string(GetSampleBackendName(diagnostics.backend)));
            if (resourceSubsystem != nullptr)
            {
                const Resource::ModelTextureStreamingStats streaming =
                    resourceSubsystem->GetManager()
                        .GetModelTextureStreamingStats();
                startupTimeline.SetMetadata(
                    "modelTextureDecodedByteBudget",
                    streaming.decodedByteBudget);
                startupTimeline.SetMetadata(
                    "modelTexturePeakDecodedBytes",
                    streaming.peakReservedDecodedBytes);
                startupTimeline.SetMetadata(
                    "modelTextureReservedDecodedBytes",
                    streaming.reservedDecodedBytes);
                startupTimeline.SetMetadata(
                    "modelTextureCompletedDecodedBytes",
                    streaming.completedDecodedBytes);
                startupTimeline.SetMetadata(
                    "modelTextureMaxConcurrentDecodes",
                    static_cast<uint64>(streaming.maxConcurrentDecodes));
                startupTimeline.SetMetadata(
                    "modelTextureActiveDecodes",
                    static_cast<uint64>(streaming.activeDecodes));
                startupTimeline.SetMetadata(
                    "modelTexturePeakConcurrentDecodes",
                    static_cast<uint64>(streaming.peakActiveDecodes));
                startupTimeline.SetMetadata(
                    "modelTextureQueuedDecodes",
                    static_cast<uint64>(streaming.queuedDecodes));
                startupTimeline.SetMetadata(
                    "modelTexturePendingPublications",
                    static_cast<uint64>(streaming.pendingPublications));
                startupTimeline.SetMetadata(
                    "modelTextureCompletedDecodes",
                    streaming.completedDecodes);
                startupTimeline.SetMetadata(
                    "modelTextureFailedDecodes",
                    streaming.failedDecodes);
                startupTimeline.SetMetadata(
                    "modelTextureCancelledDecodes",
                    streaming.cancelledDecodes);
            }
            report.frameCount = executedFrames;
            report.submittedFrameSequence =
                diagnostics.lastSubmittedFrameSequence;
            report.presentedFrameSequence =
                diagnostics.lastPresentedFrameSequence;
            report.width = options.common.width;
            report.height = options.common.height;
            report.quality = options.common.quality;
            report.requestedRenderPath =
                GetSampleRenderPathName(sceneOptions.renderPath);
            // Retain the established field as a compatibility alias. It must
            // never be repurposed to report the observed execution path.
            report.renderPath = report.requestedRenderPath;
            report.actualRenderPath = ResolveActualRenderPath(
                sceneOptions.renderPath, sampleRenderDiagnostics);
            if (report.actualRenderPath == "direct" && sampleRenderDiagnostics.virtualGeometryBatchCount)
                report.actualRenderPath = "direct+virtual-geometry";
            // Performance qualification is intentionally mutually exclusive
            // with screenshot, pixel-probe, and visual-bundle production. Its
            // own immutable report binds the manifest, fixed epoch, build,
            // backend, and every completion-owned execution-receipt digest.
            // Do not require a visual capture receipt after that report has
            // already published successfully.
            // An unbounded interactive bookmark is not a visual capture.
            if (options.deterministicContractActive && !liveBistro && !playback && !benchmarkSeriesEnabled &&
                (!options.sceneGI || !options.common.screenshotPath.empty()) &&
                !(geometryRequested && options.common.frames == 0 && options.common.screenshotPath.empty()) &&
                !options.HasPerformanceSession())
            {
                SampleVisualContractReceipt receipt;
                receipt.manifestSchema =
                    std::string(RVX_SAMPLE_MANIFEST_SCHEMA);
                receipt.manifestSchemaVersion =
                    m_registry.GetManifestSchemaVersion();
                receipt.manifestContentSha256 =
                    std::string(m_registry.GetManifestContentSha256());
                receipt.visualContractVersion =
                    manifest->visualContractVersion;
                receipt.domain = manifest->domain;
                receipt.intent = manifest->intent;
                receipt.requestedPipeline = sceneOptions.pipelineRecipe;
                const RenderExecutionReceipt* executionReceipt =
                    captureExecutionReceipt.has_value()
                        ? &*captureExecutionReceipt
                        : nullptr;
                if (executionReceipt != nullptr)
                {
                    receipt.renderExecutionReceipt = *executionReceipt;
                }
                RenderPipelineRecipe requestedRenderRecipe{};
                RenderQualityTier requestedRenderQuality{};
                SamplePipelineRecipe observedSampleRecipe{};
                const bool requestedProfileMapped =
                    TryMapSamplePipelineRecipe(
                        sceneOptions.pipelineRecipe,
                        requestedRenderRecipe) &&
                    TryMapSampleQualityTier(
                        sceneOptions.qualityTier,
                        requestedRenderQuality);
                const bool observedRecipeMapped =
                    TryMapRenderPipelineRecipe(
                        executionReceipt != nullptr
                            ? executionReceipt->resolvedRecipe
                            : RenderPipelineRecipe::Count,
                        observedSampleRecipe);
                const bool validationBuildIdentityAccepted =
                    validationBuildIdentity.IsEmpty()
                        ? executionReceipt != nullptr &&
                              executionReceipt->build.IsEmpty()
                        : validationBuildIdentity.IsStructurallyValid() &&
                              executionReceipt != nullptr &&
                              executionReceipt->build ==
                                  validationBuildIdentity;
                const bool executionMatchesCapture =
                    requestedProfileMapped && observedRecipeMapped &&
                    executionReceipt != nullptr &&
                    executionReceipt->IsStructurallyValid() &&
                    executionReceipt->available &&
                    executionReceipt->graphComposed &&
                    executionReceipt->executionSucceeded &&
                    executionReceipt->presented &&
                    executionReceipt->succeeded &&
                    executionReceipt->frameIdentity.frameSequence ==
                        captureCarryingFrameSequence &&
                    executionReceipt->frameIdentity.sceneRevision ==
                        captureSceneRevision &&
                    executionReceipt->frameIdentity.surfaceGeneration ==
                        captureSurfaceGeneration &&
                    executionReceipt->frameIdentity.configurationRevision ==
                        captureConfigurationRevision &&
                    executionReceipt->viewIdentity.sceneRuntimeId ==
                        captureSceneRuntimeId &&
                    executionReceipt->viewIdentity.cameraEntityPacked ==
                        captureCameraEntityPacked &&
                    executionReceipt->viewIdentity.subViewIndex == 0 &&
                    executionReceipt->viewIdentity.role == ViewRole::Main &&
                    executionReceipt->backend == diagnostics.backend &&
                    executionReceipt->requestedRecipe ==
                        requestedRenderRecipe &&
                    executionReceipt->resolvedRecipe ==
                        requestedRenderRecipe &&
                    executionReceipt->quality == requestedRenderQuality &&
                    executionReceipt->profileHash ==
                        ComputeRenderPipelineProfileHash(
                            executionReceipt->resolvedRecipe,
                            requestedRenderQuality) &&
                    validationBuildIdentityAccepted;
                if (executionMatchesCapture)
                {
                    receipt.observedPipeline = observedSampleRecipe;
                }
                receipt.quality = options.qualityTier;
                receipt.cameraBookmarkId = options.viewBookmarkId;
                receipt.fixedTimeNumerator = options.fixedTimeNumerator;
                receipt.fixedTimeDenominator = options.fixedTimeDenominator;
                receipt.deterministicSeed = options.deterministicSeed;
                receipt.captureTick =
                    static_cast<uint32>(options.captureTick);
                receipt.captureCarryingFrameSequence =
                    captureCarryingFrameSequence;
                receipt.captureSceneRuntimeId = captureSceneRuntimeId;
                receipt.captureCameraEntityPacked =
                    captureCameraEntityPacked;
                receipt.captureSceneRevision = captureSceneRevision;
                receipt.captureSurfaceGeneration =
                    captureSurfaceGeneration;
                receipt.captureConfigurationRevision =
                    captureConfigurationRevision;
                receipt.deterministicQualification =
                    manifest->deterministicQualification && !(options.sceneGI && options.captureTick == 8);
                receipt.satisfied =
                    options.manifestContractResolved &&
                    options.viewBookmarkResolved &&
                    options.captureTickResolved &&
                    deterministicEpochActive && deterministicCameraApplied &&
                    deterministicTick >= options.captureTick &&
                    captureCarryingFrameSequence != 0 &&
                    captureConfigurationRevision != 0 &&
                    captureCarryingFrameSequence <=
                        diagnostics.lastPresentedFrameSequence &&
                    receipt.observedPipeline.has_value() &&
                    receipt.manifestContentSha256.size() == 64u &&
                    ((!options.common.screenshotPath.empty() &&
                      screenshotWritten) ||
                     (options.common.pixelProbeEnabled &&
                      pixelProbeCaptured) ||
                     renderQualityAttachmentSeriesWritten);
                if (!receipt.satisfied)
                {
                    succeeded = false;
                    if (error.empty())
                    {
                        error =
                            "The deterministic Sample visual contract did not produce exact execution evidence";
                    }
                }
                report.visualContractReceipt = std::move(receipt);
            }
            report.ecsDiagnostics = MakeEcsRuntimeDiagnostics(
                reportSceneDiagnostics, reportServiceDiagnostics);
            report.physicsDiagnosticsAvailable =
                reportServiceDiagnostics.available &&
                reportServiceDiagnostics.physicsInitialized;
            if (report.physicsDiagnosticsAvailable)
            {
                report.requestedPhysicsBackend = GetPhysicsBackendName(
                    reportServiceDiagnostics.requestedPhysicsBackend);
                report.actualPhysicsBackend = GetPhysicsBackendName(
                    reportServiceDiagnostics.activePhysicsBackend);
                report.physicsBackendFallbackActive =
                    reportServiceDiagnostics.physicsBackendFallbackActive;
            }
            report.diagnostics = options.common.diagnostics;
            report.screenshotPath = options.common.screenshotPath;
            if (primaryAsset != nullptr)
            {
                report.assetId = primaryAsset->entry.id;
                report.assetPath = primaryAsset->entry.resolvedPath;
                report.assetKind =
                    GetSampleAssetKindName(primaryAsset->entry.kind);
                report.catalogPath = primaryAsset->catalogPath;
                report.assetRoot = primaryAsset->assetRoot;
                report.assetLicenseSpdx =
                    primaryAsset->entry.license.spdxId;
                report.assetLicenseFile =
                    primaryAsset->entry.license.resolvedFile;
                report.assetSourceName = primaryAsset->entry.source.name;
                report.assetSourceUri = primaryAsset->entry.source.uri;
                report.assetAuthor = primaryAsset->entry.source.author;
                report.assetAttribution = primaryAsset->entry.attribution;
                report.assetRedistributable =
                    primaryAsset->entry.redistributable;
                report.assetLoaded =
                    primaryAssetContentReceipt.has_value() &&
                    primaryAssetContentReceipt->IsVerified();
            }
            report.readiness.waitRequested = effectiveReadyWait;
            report.readiness.ready = sampleReady;
            report.readiness.minimumFrames = options.common.frames;
            report.readiness.maximumFrames = effectiveReadyWait
                                                 ? readinessWaitBudget.maximumFrames
                                                 : options.common.frames;
            report.readiness.timeoutMs = effectiveReadyWait
                                             ? readinessWaitBudget.timeoutMs
                                             : 0;
            report.readiness.reason = readinessReason;
            report.runtimeComposition = runtimeComposition;
            if (resolvedAssets.model.selected)
            {
                report.assets.push_back(MakeReportAsset("model",
                                                        resolvedAssets.model,
                                                        primaryModelContentReceipt));
            }
            for (const ResolvedSampleAsset& additional :
                 resolvedAssets.additionalModels)
            {
                report.assets.push_back(MakeReportAsset(
                    "gallery-model",
                    additional,
                    GetModelContentVerificationReceipt(models, additional)));
            }
            if (resolvedAssets.environment.selected)
            {
                report.assets.push_back(MakeReportAsset(
                    "environment",
                    resolvedAssets.environment,
                    GetEnvironmentContentVerificationReceipt(
                        environments, resolvedAssets.environment)));
            }
            for (const ResolvedSampleAsset& animation :
                 resolvedAssets.animations)
            {
                report.assets.push_back(MakeReportAsset(
                    "animation",
                    animation,
                    GetAnimationContentVerificationReceipt(
                        animations, animation)));
            }
            for (const ResolvedSampleAsset& effect : resolvedAssets.effects)
            {
                report.assets.push_back(MakeReportAsset(
                    "effect", effect,
                    GetEffectContentVerificationReceipt(particleEffects, effect)));
            }
            report.renderDiagnostics = sampleRenderDiagnostics;
            report.roomPointBounce = options.roomPointBounce;
            report.includeRoomGISsrDiagnostics = options.roomGISsr ||
                (options.sceneGI && context.renderSettings.postProcess.enableSSR);
            report.sceneGIRequest = options.sceneGI;
            report.sceneGISamples = options.sceneGISamples;
            report.sceneGISamplingFlags = options.sceneGISampling.Flags();
            report.sceneGISurfaceMode = options.sceneGISampling.surfaceMode;
            report.sceneGIRadianceMode = options.sceneGISampling.radianceMode;
            report.sceneGIAdaptiveMode = options.sceneGISampling.adaptiveMode;
            if (options.sceneGI && (benchmarkSeriesEnabled || profileSceneGI) && sceneGIFailure.empty())
                report.sceneGIExecutionReceipt = features.executionReceipt;
            if (options.common.pixelProbeEnabled)
            {
                report.pixelProbe =
                    MakeSamplePixelProbeReport(diagnostics.lastCapture);
            }
            report.pass = report.pass && succeeded;

            SampleFeatureReporter reporter(report);
            sample->AppendReport(reporter);
            if (options.roomGlobalIBL)
            {
                reporter.ResourceDiagnostic("Explicit --room-global-ibl control uses the authored environment without local probes");
            }
            AppendRuntimeReport(diagnostics, reporter);
            reporter.ResourceDiagnostic(
                "requested backend=" +
                std::string(GetSampleBackendName(options.common.backend)));
            reporter.ResourceDiagnostic(
                "realized backend=" +
                std::string(GetSampleBackendName(diagnostics.backend)));
            if (!error.empty())
            {
                reporter.ResourceDiagnostic("failure=" + error);
            }

            static_cast<void>(assessmentSession.RecordCheckpoint(
                AssessmentCheckpoints::TeardownBefore));
            static_cast<void>(RecordRuntimeAssessmentSnapshot(
                assessmentSession, worldRequirements.world.features.physics,
                AssessmentCheckpoints::TeardownBefore,
                scene,
                &resourceDiagnosticsView,
                runtimeServices,
                &diagnostics,
                &engine,
                1,
                requireGpuTiming));

            // Samples release their exact request refs before the Engine starts
            // the World-owned shutdown protocol.  The presentation camera stays
            // live until the composition has published every removal snapshot.
            // The final presentation and its report are already frozen. Removal frames
            // have no environment atlas once the sample cancels its requests.
            if (engine.GetRenderFrameSettings().enableLocalIrradiance ||
                engine.GetRenderFrameSettings().rayTracing.enableSceneGI)
            {
                RenderFrameSettings teardownSettings = engine.GetRenderFrameSettings();
                teardownSettings.enableLocalIrradiance = false;
                // The last image and its qualified counters have already been
                // captured. Removal frames must not reference a cancelled IBL.
                if (teardownSettings.rayTracing.enableSceneGI)
                    teardownSettings.rayTracing = {};
                if (!engine.SetRenderFrameSettings(teardownSettings))
                {
                    constexpr const char* failure =
                        "Engine rejected disabling environment-dependent lighting before sample teardown";
                    succeeded = false;
                    report.pass = false;
                    if (error.empty())
                    {
                        error = failure;
                    }
                    reporter.ResourceDiagnostic(failure);
                    RVX_CORE_ERROR("{}", failure);
                }
            }
            sample->Shutdown(context);
            const bool baselineCameraRestored = cameras->Activate(engineBaselineCamera);
            static_cast<void>(sceneLifetime.RequestDestroyAll());
            sample.reset();

            const auto rejectedDiagnosticGraph = [&]()
            {
                if (options.showcaseGpuPassReportPath.empty() || !diagnostics.HasUnsubmittedGraphFailure())
                    return false;
                succeeded = false;
                if (error.empty())
                    error = "The diagnostic graph was rejected during resource retirement";
                return true;
            };
            const uint32 teardownPumpFrameLimit =
                std::max<uint32>(120u, readinessWaitBudget.maximumFrames);
            const auto teardownDeadline = std::chrono::steady_clock::now() +
                std::chrono::milliseconds(std::max<uint32>(
                    5000u, readinessWaitBudget.timeoutMs));
            RetirementSurfaceGuard retirementSurface;
            const auto canPublishRemoval = [&]()
            {
                if (!retirementSurface.failure.empty())
                    return false;
                const auto backend = report.backend == RHIBackendType::None ||
                    report.backend == RHIBackendType::Auto ? resolvedBackend : report.backend;
                const auto surface = window && window->IsInitialized() && window->GetWindow()
                    ? window->CaptureRenderSurface() : HAL::NativeSurfaceDesc{};
                if (retirementSurface.CanRetry(surface, backend, report, error))
                    return true;
                // Leave all ownership checks intact. Engine shutdown can
                // drain through the backend when presentation is unavailable.
                succeeded = false;
                static_cast<void>(assessmentSession.RecordFinding(MakeHostFinding(
                    "SAMPLE.RETIREMENT.SURFACE_UNAVAILABLE",
                    "SAMPLE",
                    "ENGINE.TEARDOWN.CLEAN",
                    AssessmentCheckpoints::TeardownBefore,
                    FindingClass::ContractViolation,
                    FindingSeverity::Error,
                    FindingConfidence::Confirmed,
                    "Pending sample removals lost the presentation surface.",
                    "Removal frames can be published until ownership is retired.",
                    retirementSurface.failure,
                    true,
                    "A forced backend drain cannot qualify this capture.")));
                return false;
            };
            // A fast update thread can exhaust the entire teardown budget
            // while a single owner iteration is processing the removal batch.
            // Give Render up to one simulation step to poll its completions.
            // Only the original ECS and Resource checks below declare success.
            const auto tickRetirement = [&]()
            {
                const auto iteration = diagnostics.pumpIterationCount;
                diagnostics = frameDriver.TickOnce(sampleDeltaTime);
                const auto waitUntil = std::min(teardownDeadline,
                    std::chrono::steady_clock::now() +
                        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                            std::chrono::duration<float32>(sampleDeltaTime)));
                while (diagnostics.lifecycle == RenderLifecycleState::Running &&
                       diagnostics.pumpIterationCount == iteration &&
                       std::chrono::steady_clock::now() < waitUntil)
                {
                    diagnostics = frameDriver.PumpRenderProgressOnce();
                }
            };
            uint32 teardownPumpFrames = 0;
            // Activate writes the next ECS snapshot. Publish one removal-capable
            // frame before observing the selected camera or lifetime receipts.
            tickRetirement();
            ++teardownPumpFrames;
            while (!rejectedDiagnosticGraph() &&
                   teardownPumpFrames < teardownPumpFrameLimit &&
                   std::chrono::steady_clock::now() < teardownDeadline)
            {
                sceneLifetime.Collect();
                const WorldEcsRuntimeServicesDiagnostics serviceDiagnostics =
                    runtimeServices->GetRuntimeDiagnostics();
                const bool requestsDrained =
                    serviceDiagnostics.trackedModelRequestCount == 0 &&
                    serviceDiagnostics.trackedEnvironmentRequestCount == 0 &&
                    serviceDiagnostics.trackedAnimationRequestCount == 0 &&
                    serviceDiagnostics.activeAnimationRequestCount == 0;
                if (!sceneLifetime.HasUnresolvedDestroyWork() && requestsDrained)
                {
                    break;
                }
                if (!canPublishRemoval())
                    break;
                tickRetirement();
                ++teardownPumpFrames;
            }

            sceneLifetime.Collect();
            const SampleSceneLifetimeDiagnostics scopeDiagnostics =
                sceneLifetime.GetDiagnostics();
            const SceneECS::SceneEcsDiagnosticsSnapshot postSceneDiagnostics =
                scene->GetDiagnosticsSnapshot();
            const WorldEcsRuntimeServicesDiagnostics serviceDiagnostics =
                runtimeServices->GetRuntimeDiagnostics();
            const bool requestsDrained =
                serviceDiagnostics.trackedModelRequestCount == 0 &&
                serviceDiagnostics.trackedEnvironmentRequestCount == 0 &&
                serviceDiagnostics.trackedAnimationRequestCount == 0 &&
                serviceDiagnostics.activeAnimationRequestCount == 0;
            const bool scopeDrained = !sceneLifetime.HasUnresolvedDestroyWork();

            static_cast<void>(assessmentSession.RecordCheckpoint(
                AssessmentCheckpoints::TeardownSceneComplete));
            static_cast<void>(RecordRuntimeAssessmentSnapshot(
                assessmentSession, worldRequirements.world.features.physics,
                AssessmentCheckpoints::TeardownSceneComplete,
                scene,
                &resourceDiagnosticsView,
                runtimeServices,
                &diagnostics,
                &engine,
                1,
                requireGpuTiming));
            if (!scopeDrained || !requestsDrained)
            {
                succeeded = false;
                static_cast<void>(assessmentSession.RecordFinding(MakeHostFinding(
                    "SAMPLE.ECS_SCOPE.TEARDOWN_INCOMPLETE",
                    "SAMPLE",
                    "ENGINE.TEARDOWN.CLEAN",
                    AssessmentCheckpoints::TeardownSceneComplete,
                    FindingClass::LifetimeLeak,
                    FindingSeverity::Error,
                    FindingConfidence::Confirmed,
                    "Sample ECS ownership did not quiesce before World shutdown.",
                    "Sample entities recycle and all Engine-owned request handles drain.",
                    "owned=" + std::to_string(scopeDiagnostics.ownedEntityCount) +
                        ", alive=" + std::to_string(scopeDiagnostics.aliveEntityCount) +
                        ", pending=" + std::to_string(scopeDiagnostics.pendingDestroyEntityCount) +
                        ", trackedModels=" + std::to_string(serviceDiagnostics.trackedModelRequestCount) +
                        ", trackedEnvironments=" + std::to_string(serviceDiagnostics.trackedEnvironmentRequestCount) +
                        ", trackedAnimations=" + std::to_string(serviceDiagnostics.trackedAnimationRequestCount),
                    true,
                    "World teardown would conceal unresolved ECS ownership.")));
            }
            if (!baselineCameraRestored || cameras->GetActiveCamera() != engineBaselineCamera)
            {
                succeeded = false;
                static_cast<void>(assessmentSession.RecordFinding(MakeHostFinding(
                    "SCENE.TEARDOWN.BASELINE_CAMERA_MISMATCH",
                    "SCENE",
                    "ENGINE.TEARDOWN.CLEAN",
                    AssessmentCheckpoints::TeardownSceneComplete,
                    FindingClass::StaleIdentity,
                    FindingSeverity::Error,
                    FindingConfidence::Confirmed,
                    "Sample teardown altered the host ECS camera selection.",
                    "The exact baseline camera remains selected.",
                    "restore=" + std::string(baselineCameraRestored ? "true" : "false"),
                    true,
                    "A sample changed the host-owned ECS camera state.")));
            }
            if (postSceneDiagnostics.entityCount != engineBaselineScene.entityCount ||
                postSceneDiagnostics.pendingDestroyCount != engineBaselineScene.pendingDestroyCount ||
                postSceneDiagnostics.cleanupRequiredCount != engineBaselineScene.cleanupRequiredCount ||
                postSceneDiagnostics.retiringCount != engineBaselineScene.retiringCount ||
                postSceneDiagnostics.recyclableCount != engineBaselineScene.recyclableCount)
            {
                succeeded = false;
                Finding finding = MakeHostFinding(
                    "SCENE.TEARDOWN.RESIDUAL_ENTITIES",
                    "SCENE",
                    "ENGINE.TEARDOWN.CLEAN",
                    AssessmentCheckpoints::TeardownSceneComplete,
                    FindingClass::LifetimeLeak,
                    FindingSeverity::Error,
                    FindingConfidence::Confirmed,
                    "ECS teardown retained sample-owned entities.",
                    "ECS lifecycle counts return to the baseline.",
                    "baselineEntities=" + std::to_string(engineBaselineScene.entityCount) +
                        ", observedEntities=" + std::to_string(postSceneDiagnostics.entityCount) +
                        ", pending=" + std::to_string(postSceneDiagnostics.pendingDestroyCount) +
                        ", cleanup=" + std::to_string(postSceneDiagnostics.cleanupRequiredCount) +
                        ", retiring=" + std::to_string(postSceneDiagnostics.retiringCount),
                    true,
                    "Sample ECS entities survived the teardown boundary.");
                finding.frameBegin = DiagnosticValue<uint64>::Available(executedFrames);
                finding.frameEnd = DiagnosticValue<uint64>::Available(engine.GetFrameNumber());
                finding.sceneRevision = DiagnosticValue<uint64>::Available(
                    postSceneDiagnostics.sceneSnapshotRevision);
                static_cast<void>(assessmentSession.RecordFinding(std::move(finding)));
            }

            engine.DestroyWorld(worldRequirements.world.name);
            uint32 worldShutdownPumpFrames = 0;
            while (engine.GetWorld(worldRequirements.world.name) != nullptr &&
                   !rejectedDiagnosticGraph() &&
                   worldShutdownPumpFrames < teardownPumpFrameLimit &&
                   std::chrono::steady_clock::now() < teardownDeadline &&
                   canPublishRemoval())
            {
                tickRetirement();
                ++worldShutdownPumpFrames;
            }
            const bool worldDestroyed =
                engine.GetWorld(worldRequirements.world.name) == nullptr;
            if (!worldDestroyed)
            {
                succeeded = false;
                static_cast<void>(assessmentSession.RecordFinding(MakeHostFinding(
                    "ENGINE.ECS_WORLD.TEARDOWN_INCOMPLETE",
                    "ENGINE",
                    "ENGINE.TEARDOWN.CLEAN",
                    AssessmentCheckpoints::TeardownRenderDrained,
                    FindingClass::LifetimeLeak,
                    FindingSeverity::Error,
                    FindingConfidence::Confirmed,
                    "Engine did not complete the ECS World shutdown drain.",
                    "The named World is absent after bounded owner ticks.",
                    "pumpFrames=" + std::to_string(worldShutdownPumpFrames),
                    true,
                    "Engine shutdown cannot proceed with an unresolved ECS World.")));
            }
            diagnostics = frameDriver.PumpRenderProgressOnce();
            static_cast<void>(assessmentSession.RecordCheckpoint(
                AssessmentCheckpoints::TeardownRenderDrained));
            static_cast<void>(RecordRuntimeAssessmentSnapshot(
                assessmentSession, worldRequirements.world.features.physics,
                AssessmentCheckpoints::TeardownRenderDrained,
                nullptr,
                &resourceDiagnosticsView,
                nullptr,
                &diagnostics,
                &engine,
                worldDestroyed ? 0 : 1,
                requireGpuTiming));
            if (diagnostics.lastPresentedFrameSequence == 0)
            {
                static_cast<void>(assessmentSession.RecordFinding(
                    MakeHostFinding(
                        "RENDER.FRAME.NOT_PRESENTED",
                        "RENDER",
                        "ENGINE.FRAME.PRESENTED",
                        AssessmentCheckpoints::ScenarioStable,
                        FindingClass::ContractViolation,
                        FindingSeverity::Error,
                        FindingConfidence::Confirmed,
                        "The scenario never presented a complete frame.",
                        "Presented frame sequence is greater than zero.",
                        "presented sequence=0",
                        true,
                        "No complete frame reached presentation.")));
            }
            else
            {
                static_cast<void>(assessmentSession.RecordInvariantObservation(
                    {{AssessmentCode("ENGINE.FRAME.PRESENTED"),
                      "At least one fully submitted frame reaches presentation."},
                     AssessmentCheckpoints::ScenarioStable}));
            }
            if (diagnostics.nativeValidation.available &&
                (diagnostics.nativeValidation.errorCount != 0 ||
                 diagnostics.nativeValidation.corruptionCount != 0))
            {
                static_cast<void>(assessmentSession.RecordFinding(
                    MakeHostFinding(
                        "RHI.VALIDATION.ERROR",
                        "RHI",
                        "ENGINE.TEARDOWN.CLEAN",
                        AssessmentCheckpoints::TeardownRenderDrained,
                        FindingClass::ContractViolation,
                        diagnostics.nativeValidation.corruptionCount != 0
                            ? FindingSeverity::Fatal
                            : FindingSeverity::Error,
                        FindingConfidence::Confirmed,
                        "The native validation layer reported errors.",
                        "Native validation error and corruption counts are zero.",
                        "errors=" +
                            std::to_string(
                                diagnostics.nativeValidation.errorCount) +
                            ", corruption=" +
                            std::to_string(
                                diagnostics.nativeValidation.corruptionCount),
                        true,
                        "DX12 Debug Layer or Vulkan Validation reported an error.")));
            }
            const bool assetContentHashRequired =
                !options.assessmentBaselinePath.empty() ||
                options.assessmentProfile ==
                    SampleAssessmentProfile::Qualification ||
                options.assessmentProfile ==
                    SampleAssessmentProfile::Benchmark;
            const bool deviceIdentityAvailable =
                !diagnostics.adapterName.empty() &&
                !diagnostics.driverVersion.empty() &&
                diagnostics.driverVersion != "driver-unavailable";
            if (!deviceIdentityAvailable)
            {
                static_cast<void>(assessmentSession.RecordFinding(
                    MakeHostFinding(
                        "INSTRUMENTATION.DEVICE_IDENTITY.UNAVAILABLE",
                        "INSTRUMENTATION",
                        "INSTRUMENTATION.REQUIRED_AVAILABLE",
                        AssessmentCheckpoints::EngineBaseline,
                        FindingClass::InstrumentationGap,
                        assetContentHashRequired ? FindingSeverity::Error
                                                 : FindingSeverity::Warning,
                        FindingConfidence::Confirmed,
                        "Backend device identity is incomplete.",
                        "Adapter and driver identifiers are both available.",
                        "adapter='" + diagnostics.adapterName +
                            "', driver='" + diagnostics.driverVersion + "'",
                        assetContentHashRequired,
                        assetContentHashRequired
                            ? "Baseline, qualification, and benchmark comparisons require adapter and driver identity."
                            : std::string{})));
            }

            const bool assetContentIdentityAvailable =
                assetContentVerification.allSelectedAssetsVerified &&
                assessmentSession.BindVerifiedAssetSet(
                    assetContentVerification.assetSet);
            if (!assetContentIdentityAvailable)
            {
                static_cast<void>(assessmentSession.RecordFinding(
                    MakeHostFinding(
                        "INSTRUMENTATION.ASSET_CONTENT_HASH.UNAVAILABLE",
                        "INSTRUMENTATION",
                        "INSTRUMENTATION.REQUIRED_AVAILABLE",
                        AssessmentCheckpoints::EngineBaseline,
                        FindingClass::InstrumentationGap,
                        assetContentHashRequired ? FindingSeverity::Error
                                                 : FindingSeverity::Warning,
                        FindingConfidence::Confirmed,
                        "The selected workload does not provide a verified portable asset-content fingerprint.",
                        "The workload fingerprint contains a verified source/cooked content hash for every selected asset.",
                        "assetSet=" +
                            (assetContentVerification.assetSet.empty()
                                 ? std::string("unavailable")
                                 : assetContentVerification.assetSet),
                        assetContentHashRequired,
                        assetContentHashRequired
                            ? "Baseline, qualification, and benchmark comparisons require verified asset content identity."
                            : std::string{})));
            }
            if (!assetContentHashRequired ||
                (deviceIdentityAvailable && assetContentIdentityAvailable))
            {
                static_cast<void>(assessmentSession.RecordInvariantObservation(
                    {{AssessmentCode("INSTRUMENTATION.REQUIRED_AVAILABLE"),
                      "Required diagnostics explicitly report availability."},
                     AssessmentCheckpoints::TeardownRenderDrained}));
            }

            if (!options.assessmentBaselinePath.empty())
            {
                std::string baselineError;
                const std::optional<AssessmentFingerprint> baseline =
                    ReadAssessmentFingerprint(
                        options.assessmentBaselinePath, baselineError);
                if (!baseline.has_value())
                {
                    static_cast<void>(assessmentSession.RecordFinding(
                        MakeHostFinding(
                            "ASSESSMENT.BASELINE.UNREADABLE",
                            "INSTRUMENTATION",
                            "INSTRUMENTATION.REQUIRED_AVAILABLE",
                            AssessmentCheckpoints::ScenarioStable,
                            FindingClass::InstrumentationGap,
                            FindingSeverity::Error,
                            FindingConfidence::Confirmed,
                            "The requested assessment baseline could not be read.",
                            "A complete RVX.FrameworkAssessmentReport fingerprint is readable.",
                            baselineError,
                            true,
                            "The explicitly requested baseline was unavailable.")));
                }
                else
                {
                    const BaselineComparisonResult comparison =
                        assessmentSession.CompareBaseline(*baseline);
                    if (!comparison.IsComparable())
                    {
                        static_cast<void>(assessmentSession.RecordFinding(
                            MakeHostFinding(
                                "ASSESSMENT.BASELINE.FINGERPRINT_MISMATCH",
                                "INSTRUMENTATION",
                                "INSTRUMENTATION.REQUIRED_AVAILABLE",
                                AssessmentCheckpoints::ScenarioStable,
                                FindingClass::InstrumentationGap,
                                FindingSeverity::Error,
                                FindingConfidence::Confirmed,
                                "The baseline fingerprint is not comparable.",
                                "Sample, revision, backend, device, render configuration, verified assets, and platform match exactly.",
                                comparison.reason,
                                true,
                                "An explicitly requested baseline requires a compatible schema-v2 fingerprint.")));
                    }
                }
            }

            uint32 engineShutdownAttempts = 0;
            do
            {
                engine.Shutdown();
                ++engineShutdownAttempts;
                if (engine.IsInitialized())
                {
                    diagnostics = frameDriver.PumpRenderProgressOnce();
                }
            } while (engine.IsInitialized() &&
                     engineShutdownAttempts < teardownPumpFrameLimit &&
                     std::chrono::steady_clock::now() < teardownDeadline);
            const EngineShutdownDiagnostics& shutdownDiagnostics =
                engine.GetLastShutdownDiagnostics();
            const RenderDiagnosticsSnapshot finalRenderDiagnostics =
                render->GetDiagnosticsSnapshot();
            report.renderDiagnostics.shutdownWorkBudget = finalRenderDiagnostics.workBudget;
            const RenderNativeValidationDiagnostics& finalNativeValidation =
                finalRenderDiagnostics.nativeValidation;
            report.renderDiagnostics.nativeValidationAvailable =
                finalNativeValidation.available;
            report.renderDiagnostics.nativeValidationEnabled =
                finalNativeValidation.enabled;
            report.renderDiagnostics.nativeValidationReadComplete =
                finalNativeValidation.readComplete;
            report.renderDiagnostics.nativeValidationWarningCount =
                finalNativeValidation.warningCount;
            report.renderDiagnostics.nativeValidationErrorCount =
                finalNativeValidation.errorCount;
            report.renderDiagnostics.nativeValidationCorruptionCount =
                finalNativeValidation.corruptionCount;
            static_cast<void>(assessmentSession.RecordCheckpoint(
                AssessmentCheckpoints::EngineShutdownComplete));
            AssessmentSnapshot shutdownSnapshot;
            shutdownSnapshot.checkpoint =
                AssessmentCheckpoints::EngineShutdownComplete;
            shutdownSnapshot.metrics.push_back(MakeAssessmentMetric(
                "ENGINE.WORLD_COUNT", "count",
                "World count at the checkpoint.",
                static_cast<uint64>(
                    shutdownDiagnostics.worldCountAfterShutdown)));
            shutdownSnapshot.metrics.push_back(MakeAssessmentMetric(
                "ENGINE.SHUTDOWN_CLEAN", "boolean",
                "Whether Engine shutdown satisfied all lifetime gates.",
                shutdownDiagnostics.clean));
            const ResourceShutdownDiagnostics& resourceShutdownDiagnostics =
                resourceSubsystem->GetLastShutdownDiagnostics();
            if (resourceShutdownDiagnostics.available)
            {
                shutdownSnapshot.metrics.push_back(MakeAssessmentMetric(
                    "RESOURCE.SHUTDOWN_CLEAN",
                    "boolean",
                    "Whether Resource shutdown retired CPU and completion-owned work.",
                    resourceShutdownDiagnostics.clean));
            }
            else
            {
                shutdownSnapshot.metrics.push_back(
                    MakeUnavailableAssessmentMetric(
                        "RESOURCE.SHUTDOWN_CLEAN",
                        "boolean",
                        "Whether Resource shutdown retired CPU and completion-owned work.",
                        "ResourceSubsystem did not retain a shutdown snapshot."));
            }
            static_cast<void>(assessmentSession.RecordSnapshot(
                std::move(shutdownSnapshot)));
            if (!resourceShutdownDiagnostics.available ||
                !resourceShutdownDiagnostics.clean)
            {
                const ResourceDiagnosticsSnapshot& remaining =
                    resourceShutdownDiagnostics.afterManagerShutdown;
                static_cast<void>(assessmentSession.RecordFinding(
                    MakeHostFinding(
                        "RESOURCE.TEARDOWN.NOT_CLEAN",
                        "RESOURCE",
                        "ENGINE.TEARDOWN.CLEAN",
                        AssessmentCheckpoints::EngineShutdownComplete,
                        FindingClass::LifetimeLeak,
                        FindingSeverity::Fatal,
                        FindingConfidence::Confirmed,
                        "ResourceSubsystem did not quiesce its CPU and GPU handoff domains.",
                        "ResourceManager is stopped, its lifecycle callback is detached, and no operation, job, publication, lease, or retirement remains.",
                        "available=" +
                            std::string(resourceShutdownDiagnostics.available
                                            ? "true"
                                            : "false") +
                            ", managerStopped=" +
                            (resourceShutdownDiagnostics.managerStopped
                                 ? "true"
                                 : "false") +
                            ", activeOperations=" +
                            std::to_string(remaining.activeOperations) +
                            ", pendingJobs=" +
                            std::to_string(remaining.pendingAsyncJobs) +
                            ", pendingRetirements=" +
                            std::to_string(remaining.pendingRetirementCount) +
                            ", activeLeases=" +
                            std::to_string(remaining.activeLeaseCount),
                        true,
                        "Resource lifetime work survived ResourceSubsystem shutdown.")));
            }
            if (!shutdownDiagnostics.available || !shutdownDiagnostics.clean)
            {
                if (!options.showcaseGpuPassReportPath.empty())
                {
                    succeeded = false;
                    if (error.empty())
                        error = "The GPU pass diagnostic run did not finish a clean engine shutdown";
                }
                static_cast<void>(assessmentSession.RecordFinding(
                    MakeHostFinding(
                        "ENGINE.TEARDOWN.NOT_CLEAN",
                        "ENGINE",
                        "ENGINE.TEARDOWN.CLEAN",
                        AssessmentCheckpoints::EngineShutdownComplete,
                        FindingClass::LifetimeLeak,
                        FindingSeverity::Fatal,
                        FindingConfidence::Confirmed,
                        "Engine shutdown did not retire all owned lifetime domains.",
                        "No Worlds, active World, JobSystem, or Render runtime remains.",
                        "worlds=" +
                            std::to_string(
                                shutdownDiagnostics.worldCountAfterShutdown) +
                            ", activeWorldCleared=" +
                            (shutdownDiagnostics.activeWorldCleared ? "true"
                                                                    : "false") +
                            ", subsystemsStopped=" +
                            (shutdownDiagnostics.subsystemsStopped ? "true"
                                                                   : "false") +
                            ", resourceClean=" +
                            (shutdownDiagnostics.resourceSubsystemClean
                                 ? "true"
                                 : "false") +
                            ", jobSystemStopped=" +
                            (shutdownDiagnostics.jobSystemStopped ? "true"
                                                                   : "false"),
                        true,
                        "Engine-owned work survived PostEngineShutdown.")));
            }
            else
            {
                static_cast<void>(assessmentSession.RecordInvariantObservation(
                    {{AssessmentCode("ENGINE.TEARDOWN.CLEAN"),
                      "Scene, render, jobs, and worlds retire before shutdown ends."},
                     AssessmentCheckpoints::EngineShutdownComplete}));
            }

            if (finalNativeValidation.available &&
                (finalNativeValidation.errorCount != 0 ||
                 finalNativeValidation.corruptionCount != 0))
            {
                succeeded = false;
                if (error.empty())
                {
                    error =
                        "Native graphics validation reported an error during shutdown";
                }
                static_cast<void>(assessmentSession.RecordFinding(
                    MakeHostFinding(
                        "RHI.VALIDATION.SHUTDOWN_ERROR",
                        "RHI",
                        "ENGINE.TEARDOWN.CLEAN",
                        AssessmentCheckpoints::EngineShutdownComplete,
                        FindingClass::ContractViolation,
                        finalNativeValidation.corruptionCount != 0
                            ? FindingSeverity::Fatal
                            : FindingSeverity::Error,
                        FindingConfidence::Confirmed,
                        "The final native validation snapshot reported errors after RHI child teardown.",
                        "Final native validation error and corruption counts are zero.",
                        "errors=" +
                            std::to_string(finalNativeValidation.errorCount) +
                            ", corruption=" +
                            std::to_string(
                                finalNativeValidation.corruptionCount),
                        true,
                        "Shutdown validation failures must fail the Sample process and report.")));
            }

            const SampleAssessmentReport assessmentReport =
                assessmentSession.Finalize();
            bool assessmentReportWritten = true;
            if (options.HasFrameworkAssessment())
            {
                std::string assessmentError;
                assessmentReportWritten = FrameworkAssessmentJsonWriter::WriteFile(
                    options.assessmentReportPath,
                    assessmentReport,
                    &assessmentError);
                if (!assessmentReportWritten)
                {
                    RVX_CORE_ERROR("{}", assessmentError);
                }
            }

            uint32 blockingFindingCount = 0;
            uint32 advisoryFindingCount = 0;
            for (const Finding& finding : assessmentReport.findings)
            {
                if (finding.IsBlocking())
                {
                    ++blockingFindingCount;
                }
                else
                {
                    ++advisoryFindingCount;
                }
            }
            report.assessment.enabled = options.HasFrameworkAssessment();
            report.assessment.reportPath = options.assessmentReportPath;
            report.assessment.blockGrade =
                GetAssessmentBlockGradeCode(assessmentReport.blockGrade);
            report.assessment.findingCount = static_cast<uint32>(
                assessmentReport.findings.size());
            report.assessment.advisoryCount = advisoryFindingCount;
            report.assessment.blockingCount = blockingFindingCount;
            report.assessment.droppedEventCount =
                assessmentReport.droppedEventCount;
            report.assessment.pass =
                !IsBlockingGrade(assessmentReport.blockGrade);
            if (options.HasFrameworkAssessment())
            {
                succeeded &= report.assessment.pass && assessmentReportWritten;
                if (!report.assessment.pass && error.empty())
                {
                    error = "Framework assessment reported a blocking finding";
                }
            }
            if (benchmarkSeriesEnabled && succeeded &&
                (benchmarkFrames.size() != options.common.frames ||
                 !WriteBenchmarkFrameSeries(options, benchmarkSurfaceGeneration, benchmarkFrames)))
            {
                succeeded = false;
                error = "Could not publish the complete benchmark frame series";
            }
            report.pass = report.pass && succeeded;

            bool reportWritten = true;
            if (!options.common.reportPath.empty())
            {
                std::string reportError;
                reportWritten = (temporalCapture.Enabled() || !options.showcaseGpuPassReportPath.empty())
                    ? SampleTemporalCapture::WriteNew(options.common.reportPath, [&](const auto& temporary)
                      {
                          return WriteSampleReportJson(report, temporary, &reportError);
                      }, reportError)
                    : WriteSampleReportJson(report, options.common.reportPath, &reportError);
                if (!reportWritten)
                {
                    RVX_CORE_ERROR("{}", reportError);
                }
            }
            if (options.common.diagnostics && options.common.reportPath.empty())
            {
                WriteSampleReportJson(std::cout, report);
            }

            if (lifetimeQualification)
            {
                std::string lifetimeReportError;
                lifetimeReportWritten =
                    WriteSampleLifetimeQualificationReport(
                        lifetimeQualification->GetReport(),
                        options.lifetimeReportPath,
                        &lifetimeReportError);
                if (!lifetimeReportWritten)
                {
                    RVX_CORE_ERROR("{}", lifetimeReportError);
                }
            }

            const bool startupReportWritten = startupTimeline.Finalize();
            if (!startupReportWritten)
            {
                RVX_CORE_ERROR("Failed to write startup timeline report");
            }
            if (temporalCapture.Enabled() && succeeded && report.pass &&
                reportWritten && lifetimeReportWritten && startupReportWritten && assessmentReportWritten &&
                !temporalCapture.Publish(error))
            {
                succeeded = false;
            }

            if (!succeeded)
            {
                RVX_CORE_ERROR("Sample '{}' failed: {}",
                               registeredInfo->id,
                               error);
            }
            Log::Shutdown();
            return succeeded && reportWritten && lifetimeReportWritten &&
                           startupReportWritten && assessmentReportWritten
                       ? 0
                       : 1;
        }

        RVX_CORE_ERROR("{}", error);
        static_cast<void>(assessmentSession.RecordFinding(MakeHostFinding(
            "SAMPLE.HOST.WORLD_SETUP_FAILED",
            "ENGINE",
            "SAMPLE.HOST.INITIALIZED",
            AssessmentCheckpoints::EngineBaseline,
            FindingClass::ContractViolation,
            FindingSeverity::Fatal,
            FindingConfidence::Confirmed,
            "The Sample World or active ECS camera could not be established.",
            "A configured World, authoritative ECS scene, and active camera are available.",
            error,
            true,
            "The scenario cannot execute without its World and Camera ownership boundary.")));
        sample.reset();
        if (world != nullptr)
        {
            engine.DestroyWorld(worldRequirements.world.name);
            for (uint32 pump = 0;
                 pump < 120u && engine.GetWorld(worldRequirements.world.name) != nullptr;
                 ++pump)
            {
                engine.Tick(sampleDeltaTime);
            }
        }
        engine.Shutdown();
        static_cast<void>(assessmentSession.RecordCheckpoint(
            AssessmentCheckpoints::EngineShutdownComplete));
        AssessmentSnapshot failedShutdownSnapshot;
        failedShutdownSnapshot.checkpoint =
            AssessmentCheckpoints::EngineShutdownComplete;
        failedShutdownSnapshot.metrics.push_back(MakeAssessmentMetric(
            "ENGINE.WORLD_COUNT",
            "count",
            "World count at the checkpoint.",
            static_cast<uint64>(
                engine.GetLastShutdownDiagnostics().worldCountAfterShutdown)));
        failedShutdownSnapshot.metrics.push_back(MakeAssessmentMetric(
            "ENGINE.SHUTDOWN_CLEAN",
            "boolean",
            "Whether Engine shutdown satisfied all lifetime gates.",
            engine.GetLastShutdownDiagnostics().clean));
        static_cast<void>(assessmentSession.RecordSnapshot(
            std::move(failedShutdownSnapshot)));
        const SampleAssessmentReport failedAssessment =
            assessmentSession.Finalize();
        if (options.HasFrameworkAssessment())
        {
            std::string assessmentError;
            if (!FrameworkAssessmentJsonWriter::WriteFile(
                    options.assessmentReportPath,
                    failedAssessment,
                    &assessmentError))
            {
                RVX_CORE_ERROR("{}", assessmentError);
            }
        }
        static_cast<void>(startupTimeline.Finalize());
        Log::Shutdown();
        return 1;
    }
} // namespace RVX
