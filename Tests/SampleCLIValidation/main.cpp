#include "Render/GPUScene/GPUSceneDiagnostics.h"
#include "Render/Material/MaterialSystem.h"
#include "Engine/RenderRuntimeDiagnostics.h"
#include "HAL/Window/NativeSurface.h"
#include "Samples/FrameworkAssessment.h"
#include "Samples/RuntimeFrameDriver.h"
#include "Samples/SampleCLI.h"
#include "Samples/SampleLifetimeQualification.h"
#include "Samples/SampleManifest.h"
#include "Samples/SampleRenderPathPolicy.h"
#include "Samples/SampleRunner.h"
#include "Samples/SampleScenarioDiagnostics.h"
#include "Samples/SampleScreenshotWriter.h"
#include "Samples/SampleShowcase.h"
#include "Samples/SampleSurfaceQualification.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <utility>

namespace RVX
{
    struct RuntimeFrameDriverTestAccess
    {
        [[nodiscard]] static uint64 BindLoadingFrame(
            RuntimeFrameWaitRequest& request,
            const RenderDiagnosticsSnapshot& diagnostics,
            const EngineRenderRuntimeDiagnostics& producer) noexcept
        {
            return RuntimeFrameDriver::BindLoadingFrame(request, diagnostics, producer);
        }

        [[nodiscard]] static bool UsesFullTick(
            const RuntimeFrameWaitRequest& request,
            const RenderDiagnosticsSnapshot& diagnostics,
            const EngineRenderRuntimeDiagnostics& engineDiagnostics = {}) noexcept
        {
            return RuntimeFrameDriver::SelectTickAction(
                       request, diagnostics, engineDiagnostics) ==
                   RuntimeFrameDriver::TickAction::Full;
        }

        [[nodiscard]] static bool UsesProgressPoll(
            const RuntimeFrameWaitRequest& request,
            const RenderDiagnosticsSnapshot& diagnostics,
            const EngineRenderRuntimeDiagnostics& engineDiagnostics = {}) noexcept
        {
            return RuntimeFrameDriver::SelectTickAction(
                       request, diagnostics, engineDiagnostics) ==
                   RuntimeFrameDriver::TickAction::ProgressPoll;
        }

        [[nodiscard]] static bool ObservesOnly(
            const RuntimeFrameWaitRequest& request,
            const RenderDiagnosticsSnapshot& diagnostics,
            const EngineRenderRuntimeDiagnostics& engineDiagnostics = {}) noexcept
        {
            return RuntimeFrameDriver::SelectTickAction(
                       request, diagnostics, engineDiagnostics) ==
                   RuntimeFrameDriver::TickAction::Observe;
        }

        [[nodiscard]] static bool HasReached(
            const RuntimeFrameWaitRequest& request,
            const RenderDiagnosticsSnapshot& diagnostics) noexcept
        {
            return RuntimeFrameDriver::HasReached(request, diagnostics);
        }

        [[nodiscard]] static std::optional<RuntimeFrameWaitCode>
        ResolveWaitOutcome(
            const RuntimeFrameWaitRequest& request,
            const RenderDiagnosticsSnapshot& diagnostics) noexcept
        {
            return RuntimeFrameDriver::ResolveWaitOutcome(request, diagnostics);
        }

        [[nodiscard]] static bool IsPublicationBlockedBySuspendedSurface(
            const RuntimeFrameWaitRequest& request,
            const RenderDiagnosticsSnapshot& diagnostics,
            const EngineRenderRuntimeDiagnostics& engineDiagnostics,
            const HAL::NativeSurfaceDesc& surface) noexcept
        {
            return RuntimeFrameDriver::IsPublicationBlockedBySuspendedSurface(
                request, diagnostics, engineDiagnostics, surface);
        }
    };

    struct SampleRunnerTestAccess
    {
        [[nodiscard]] static bool RequiresSceneGIWindowCompletion(const SampleRunnerCLIOptions& options)
        {
            return SampleRunner::RequiresSceneGIWindowCompletion(options);
        }

        [[nodiscard]] static bool ValidateSceneGIFrame(
            const RenderDiagnosticsSnapshot& snapshot, uint64 target, bool lit, uint32 samplingFlags,
            RenderSceneGISurfaceMode surfaceMode, RenderSceneGIRadianceMode radianceMode,
            RenderSceneGIAdaptiveMode adaptiveMode, bool readback, std::string& error)
        {
            return SampleRunner::ValidateSceneGIFrame(snapshot, target, lit, samplingFlags, surfaceMode,
                                                      radianceMode, adaptiveMode, readback ? SampleRunner::SceneGIFrameCheck::Readback
                    : SampleRunner::SceneGIFrameCheck::Presentation, error);
        }

        [[nodiscard]] static bool ValidateGIWindowHistory(
            const RenderDiagnosticsSnapshot& snapshot, bool lit, std::string& error)
        {
            return SampleRunner::ValidateSceneGIFrame(snapshot, 120, lit, 0,
                RenderSceneGISurfaceMode::Disabled, RenderSceneGIRadianceMode::Disabled,
                RenderSceneGIAdaptiveMode::Disabled, SampleRunner::SceneGIFrameCheck::WindowHistory, error);
        }

        using RetirementSurface = SampleRunner::RetirementSurfaceGuard;

        [[nodiscard]] static uint64 ResolveFrameWaitTargetSequence(
            uint64 publishedBeforeOuterTick,
            uint64 publishedAfterOuterTick) noexcept
        {
            return SampleRunner::ResolveFrameWaitTargetSequence(
                publishedBeforeOuterTick, publishedAfterOuterTick);
        }

        [[nodiscard]] static bool CanBeginFinalRenderDrain(
            uint32 executedFrames,
            uint32 minimumFrames,
            uint32 maximumFrames) noexcept
        {
            return SampleRunner::CanBeginFinalRenderDrain(
                executedFrames, minimumFrames, maximumFrames);
        }

        [[nodiscard]] static bool ShouldArmRenderQualityPerformanceSession(
            bool sampleReady,
            bool deterministicEpochActive,
            uint64 deterministicTick,
            uint64 sessionStartTick) noexcept
        {
            return SampleRunner::ShouldArmRenderQualityPerformanceSession(
                sampleReady,
                deterministicEpochActive,
                deterministicTick,
                sessionStartTick);
        }

        [[nodiscard]] static bool HasMissedRenderQualityPerformanceSessionStart(
            bool sampleReady,
            bool deterministicEpochActive,
            uint64 deterministicTick,
            uint64 sessionStartTick) noexcept
        {
            return SampleRunner::HasMissedRenderQualityPerformanceSessionStart(
                sampleReady,
                deterministicEpochActive,
                deterministicTick,
                sessionStartTick);
        }

        [[nodiscard]] static bool ShouldDeferGenericFiniteCompletion(
            bool renderQualityPerformanceActive) noexcept
        {
            return SampleRunner::ShouldDeferGenericFiniteCompletion(
                renderQualityPerformanceActive);
        }

        static void ConfigureFrameWaitPolicy(
            bool deterministicEpochActive,
            float32 deltaTime,
            RuntimeFrameWaitRequest& request) noexcept
        {
            SampleRunner::ConfigureFrameWaitPolicy(
                deterministicEpochActive, deltaTime, request);
        }

        [[nodiscard]] static bool ResolveManifestContract(
            const SampleScenarioManifest& manifest,
            SampleRunnerCLIOptions& options,
            std::string& outError)
        {
            return SampleRunner::ResolveManifestContract(
                manifest, options, outError);
        }

        [[nodiscard]] static bool ValidateManifestAssessmentContract(
            const SampleScenarioManifest& manifest,
            const SampleAssessmentContract& contract,
            std::string& outError)
        {
            return SampleRunner::ValidateManifestAssessmentContract(
                manifest, contract, outError);
        }

        [[nodiscard]] static bool ApplyHiZReflectionQualificationProfile(
            std::string_view sampleId,
            bool probeEnabled,
            SampleScenarioManifest& manifest,
            SampleAssessmentContract& contract,
            std::string& outError)
        {
            return SampleRunner::ApplyHiZReflectionQualificationProfile(
                sampleId, probeEnabled, manifest, contract, outError);
        }

        [[nodiscard]] static uint64 ResolveSceneRemovalPublicationSequence(
            uint64 removalSceneRevision,
            const EngineRenderRuntimeDiagnostics& diagnostics) noexcept
        {
            return SampleRunner::ResolveSceneRemovalPublicationSequence(
                removalSceneRevision, diagnostics);
        }

        [[nodiscard]] static bool HasCompletedSceneRemovalPublication(
            bool engineInitialized,
            bool deadlineExpired,
            uint64 removalSceneRevision,
            uint64 removalPublicationSequence,
            const RenderDiagnosticsSnapshot& diagnostics) noexcept
        {
            return SampleRunner::HasCompletedSceneRemovalPublication(
                engineInitialized,
                deadlineExpired,
                removalSceneRevision,
                removalPublicationSequence,
                diagnostics);
        }
    };
} // namespace RVX

namespace
{
    RVX::RenderDiagnosticsSnapshot MakeLifetimeSnapshot(
        RVX::uint64 sequence,
        RVX::uint32 textureAllocations = 4)
    {
        RVX::RenderDiagnosticsSnapshot diagnostics;
        diagnostics.frameFeatures.available = true;
        diagnostics.frameFeatures.gpuUsedMemory = 256ULL * 1024ULL * 1024ULL;
        diagnostics.nativeValidation.available = true;
        diagnostics.nativeValidation.enabled = true;
        diagnostics.nativeValidation.readComplete = true;
        auto& graph = diagnostics.renderGraphLifetime;
        graph.available = true;
        graph.frameSequence = sequence;
        graph.planHash = 0x12345678ULL;
        graph.physicalRealizationCount = 7;
        graph.physicalTextureAllocationCount = textureAllocations;
        graph.physicalBufferAllocationCount = 3;
        graph.totalPooledMemoryBytes = 64ULL * 1024ULL * 1024ULL;
        graph.transientViewCount = 12;
        graph.inFlightTextureLeases = 2;
        graph.inFlightBufferLeases = 1;
        graph.leaseCommitCount = sequence * 2ULL;
        graph.completionRetirementCount = sequence;
        graph.descriptors.renderTargets.activeDescriptors = 2;
        graph.descriptors.renderTargets.peakActiveDescriptors = 2;
        graph.descriptors.depthStencils.activeDescriptors = 5;
        graph.descriptors.depthStencils.peakActiveDescriptors = 5;
        return diagnostics;
    }

    RVX::RenderExecutionReceipt MakeSuccessfulRenderExecutionReceipt(
        RVX::uint64 frameSequence = 91)
    {
        RVX::RenderExecutionReceipt receipt;
        receipt.schemaVersion = 8;
        receipt.available = true;
        receipt.graphComposed = true;
        receipt.executionSucceeded = true;
        receipt.presented = true;
        receipt.succeeded = true;
        receipt.build.sourceCommit = std::string(40, 'a');
        receipt.build.preset = "win_x64_pr_debug";
        receipt.frameIdentity.frameSequence = frameSequence;
        receipt.frameIdentity.sceneRevision = 17;
        receipt.frameIdentity.surfaceGeneration = 3;
        receipt.frameIdentity.configurationRevision = 5;
        receipt.viewIdentity.sceneRuntimeId = 7;
        receipt.viewIdentity.cameraEntityPacked = 0x0000000200000001ULL;
        receipt.viewIdentity.subViewIndex = 0;
        receipt.viewIdentity.role = RVX::ViewRole::Main;
        receipt.backend = RVX::RHIBackendType::DX12;
        receipt.requestedRecipe = RVX::RenderPipelineRecipe::DeferredQuality;
        receipt.resolvedRecipe = RVX::RenderPipelineRecipe::DeferredQuality;
        receipt.quality = RVX::RenderQualityTier::High;
        receipt.profileHash = RVX::ComputeRenderPipelineProfileHash(
            receipt.resolvedRecipe, receipt.quality);
        receipt.deferredOpaque.available = true;
        receipt.deferredOpaque.status =
            RVX::RenderDeferredOpaqueExecutionStatus::Completed;
        receipt.deferredOpaque.plannedPacketCount = 2;
        receipt.deferredOpaque.executedPacketCount = 2;
        receipt.lighting.lightingPlanIdentity = 0xABCDULL;
        receipt.lighting.sceneLightStateHash = 0x1234ULL;
        receipt.lighting.primaryDirectionalLightId = 27;
        receipt.lighting.pointLightRequestedCount = 3;
        receipt.lighting.pointLightAdmittedCount = 2;
        receipt.lighting.pointLightCapacity = 2;
        receipt.lighting.pointLightOverflowCount = 1;
        receipt.lighting.spotLightRequestedCount = 2;
        receipt.lighting.spotLightAdmittedCount = 2;
        receipt.lighting.spotLightCapacity = 4;
        receipt.lighting.spotLightOverflowCount = 0;
        receipt.lighting.csmRequested = true;
        receipt.lighting.csmInputsReady = true;
        receipt.lighting.csmExecutionReady = true;
        receipt.lighting.iblRequested = true;
        receipt.lighting.iblInputsReady = true;
        receipt.lighting.iblExecutionReady = true;
        receipt.deformation.deformationContentHash = 0x5678ULL;
        receipt.deformation.skinnedObjectCount = 1;
        receipt.deformation.paletteMatrixCount = 64;
        receipt.deformation.previousPaletteObjectCount = 1;
        receipt.deformation.currentPaletteBufferReady = true;
        receipt.deformation.previousPaletteBufferReady = true;
        receipt.deformation.opaqueSkinnedDrawCount = 1;
        receipt.deformation.shadowSkinnedDrawCount = 2;
        receipt.deformation.velocitySkinnedDrawCount = 1;
        receipt.deformation.velocityPreviousPaletteDrawCount = 1;
        receipt.postProcess.postProcessContentHash = 0x9ABCu;
        receipt.postProcess.exposureStateContentHash = 0xE120u;
        receipt.postProcess.toneMapExposureStateHash = 0xE120u;
        receipt.postProcess.bloomExposureStateHash = 0xE120u;
        receipt.postProcess.taaExposureStateHash = 0;
        receipt.postProcess.exposureMode = RVX::RenderExposureMode::ManualEV100;
        receipt.postProcess.exposureRequested = true;
        receipt.postProcess.exposurePipelineReady = true;
        receipt.postProcess.exposureInputsReady = true;
        receipt.postProcess.exposureExecuted = true;
        receipt.postProcess.exposureHistogramPassCount = 0;
        receipt.postProcess.exposureAdaptationPassCount = 1;
        receipt.postProcess.exposureHistoryAvailableBefore = true;
        receipt.postProcess.exposureHistorySampled = true;
        receipt.postProcess.exposureHistoryCandidateProduced = true;
        receipt.postProcess.exposureHistoryCommitted = true;
        receipt.postProcess.exposureHistoryAbandoned = false;
        receipt.postProcess.exposureHistoryResetReasons =
            RVX::RenderHistoryResetReason::None;
        receipt.postProcess.exposureProbeRequested = true;
        receipt.postProcess.exposureProbeReady = true;
        receipt.postProcess.targetEV100 = 10.0f;
        receipt.postProcess.adaptedEV100 = 10.0f;
        receipt.postProcess.exposureScale = 0.0008138021f;
        receipt.postProcess.preExposure = 0.0008138021f;
        receipt.postProcess.previousPreExposure = 0.0008138021f;
        receipt.postProcess.toneMapPassCount = 1;
        receipt.postProcess.bloomPassCount = 1;
        receipt.postProcess.colorGradingPassCount = 1;
        receipt.postProcess.fxaaPassCount = 1;
        receipt.postProcess.taaPassCount = 0;
        receipt.postProcess.antiAliasingMode =
            RVX::RenderAntiAliasingMode::FXAA;
        receipt.postProcess.inputColorDomain =
            RVX::PostProcessColorDomain::SceneLinearHDR;
        receipt.postProcess.plannedOutputColorDomain =
            RVX::PostProcessColorDomain::DisplayEncodedLDR;
        receipt.postProcess.storedOutputColorDomain =
            RVX::PostProcessColorDomain::DisplayEncodedLDR;
        receipt.postProcess.finalOutputFormat = RVX::RHIFormat::RGBA8_UNORM;
        receipt.postProcess.toneMappingTransfer =
            RVX::PostProcessTransfer::SceneLinearToDisplayEncoded;
        receipt.postProcess.presentationTransfer =
            RVX::PostProcessTransfer::SceneLinearToDisplayEncoded;
        receipt.postProcess.hdrInputReady = true;
        receipt.postProcess.displayLinearOutputReady = false;
        receipt.postProcess.encodedOutputReady = true;
        receipt.postProcess.fallbackUsed = false;

        RVX::RenderFeatureExecutionReceipt feature;
        feature.featureId = RVX::BuiltinRenderFeatureIds::LegacyForwardMainChain;
        feature.featureSchemaVersion = 1;
        feature.phase = RVX::RenderFeaturePhase::Geometry;
        feature.requirement = RVX::RenderFeatureRequirement::Required;
        feature.readiness.compiled = true;
        feature.readiness.hardwareSupported = true;
        feature.readiness.implementationSupported = true;
        feature.readiness.pipelineReady = true;
        feature.readiness.inputsReady = true;
        feature.readiness.executed = true;
        feature.selected = true;
        feature.graphPassCount = 2;
        feature.executedGraphPassCount = 2;
        feature.contractCompletedWithoutGraphWork = false;
        feature.graphPassNames = {"DepthPrepass", "OpaquePass"};
        receipt.features.push_back(std::move(feature));
        return receipt;
    }

    RVX::RenderExecutionReceipt MakeSuccessfulToonRenderExecutionReceipt(
        RVX::uint64 frameSequence = 91)
    {
        RVX::RenderExecutionReceipt receipt =
            MakeSuccessfulRenderExecutionReceipt(frameSequence);
        receipt.schemaVersion = 11;
        receipt.toonLighting.requested = true;
        receipt.toonLighting.pipelineReady = true;
        receipt.toonLighting.inputsReady = true;
        receipt.toonLighting.executed = true;
        receipt.toonLighting.programFamilyHash =
            RVX::GetMaterialProgramFamilyValueIdentity("toon-lit-v2");
        receipt.toonLighting.materialCount = 1;
        receipt.toonLighting.drawCount = 2;
        receipt.toonLighting.forwardShadedDrawCount = 2;
        receipt.toonLighting.deferredShadedDrawCount = 0;
        receipt.toonLighting.standardLitFallbackCount = 0;
        receipt.toonLighting.materialFallbackCount = 0;
        receipt.toonLighting.bandsApplied = true;
        receipt.toonLighting.specularThresholdApplied = true;
        receipt.toonLighting.rimApplied = true;
        receipt.toonLighting.shadowTintApplied = true;
        receipt.toonLighting.materialTableSchemaVersion = 1;
        receipt.toonLighting.materialTableContentHash = 0x7001ULL;

        receipt.toonOutline.requested = true;
        receipt.toonOutline.pipelineReady = true;
        receipt.toonOutline.inputsReady = true;
        receipt.toonOutline.executed = true;
        receipt.toonOutline.depthInputReady = true;
        receipt.toonOutline.worldNormalInputReady = true;
        receipt.toonOutline.materialIdentityInputReady = true;
        receipt.toonOutline.materialTableInputReady = true;
        receipt.toonOutline.temporalOrderingValidated = true;
        receipt.toonOutline.taaSequenceIndex = 3;
        receipt.toonOutline.outlineSequenceIndex = 4;
        receipt.toonOutline.toneMapSequenceIndex = 5;
        receipt.toonOutline.eligibleToonMaterialCount = 1;
        receipt.toonOutline.qualificationRequested = true;
        receipt.toonOutline.qualificationReady = true;
        receipt.toonOutline.outlinedPixelCount = 128;
        receipt.toonOutline.nonToonAffectedPixelCount = 0;
        receipt.toonOutline.resolutionAware = true;
        receipt.toonOutline.renderWidth = 640;
        receipt.toonOutline.renderHeight = 360;
        receipt.toonOutline.settingsHash = 0x7002ULL;
        receipt.toonOutline.materialTableContentHash = 0x7001ULL;
        receipt.toonOutline.fallbackUsed = false;
        return receipt;
    }

    RVX::RenderExecutionReceipt MakeSuccessfulCurrentToonRenderExecutionReceipt(
        RVX::uint64 frameSequence = 91)
    {
        RVX::RenderExecutionReceipt receipt =
            MakeSuccessfulToonRenderExecutionReceipt(frameSequence);
        receipt.schemaVersion =
            RVX::RVX_RENDER_EXECUTION_RECEIPT_SCHEMA_VERSION;
        return receipt;
    }

    RVX::RenderExecutionReceipt MakeSuccessfulHybridRayTracingReceipt(
        RVX::uint64 frameSequence = 91)
    {
        RVX::RenderExecutionReceipt receipt =
            MakeSuccessfulRenderExecutionReceipt(frameSequence);
        receipt.schemaVersion =
            RVX::RVX_RENDER_EXECUTION_RECEIPT_SCHEMA_VERSION;
        receipt.requestedRecipe = RVX::RenderPipelineRecipe::HybridRayTracing;
        receipt.resolvedRecipe = RVX::RenderPipelineRecipe::HybridRayTracing;
        receipt.quality = RVX::RenderQualityTier::High;
        receipt.profileHash = RVX::ComputeRenderPipelineProfileHash(
            receipt.resolvedRecipe, receipt.quality);

        RVX::RenderHybridRayTracingExecutionReceipt& hybrid =
            receipt.hybridRayTracing;
        hybrid.available = true;
        hybrid.planIdentityHash = 0x484252544C4153ULL;
        hybrid.scenePreparationGeneration = 7;
        hybrid.sceneStructuralHash = 0x5343454E455254ULL;
        hybrid.frameIdentity = receipt.frameIdentity;
        hybrid.viewIdentity = receipt.viewIdentity;
        hybrid.fullResolution = {1280, 720};
        hybrid.halfResolution = {640, 360};
        hybrid.historyResetReasons = RVX::RenderHistoryResetReason::None;
        hybrid.recipe = receipt.resolvedRecipe;
        hybrid.quality = receipt.quality;
        hybrid.profileHash = receipt.profileHash;
        hybrid.shadowRoute =
            RVX::RenderHybridRayTracingShadowRoute::RayTraced;
        hybrid.reflectionRoute =
            RVX::RenderHybridRayTracingReflectionRoute::RayTraced;
        hybrid.graphExecutionSucceeded = true;
        hybrid.sceneBuildAccepted = true;
        hybrid.shadowDispatchRecorded = true;
        hybrid.reflectionDispatchRecorded = true;
        hybrid.spatialDenoiseRecorded = true;
        hybrid.temporalResolveRecorded = true;
        hybrid.compositeRecorded = true;
        hybrid.compositeUsedDenoisedSource = true;
        hybrid.submissionAccepted = true;
        hybrid.presentationQualified = true;
        hybrid.succeeded = true;
        return receipt;
    }

    RVX::RenderDiagnosticsSnapshot MakeSuccessfulToonDiagnosticsSnapshot(
        RVX::uint64 frameSequence = 91)
    {
        RVX::RenderDiagnosticsSnapshot snapshot;
        snapshot.frameFeatures.available = true;
        snapshot.frameFeatures.frameSequence = frameSequence;
        snapshot.frameFeatures.executionReceipt =
            MakeSuccessfulCurrentToonRenderExecutionReceipt(frameSequence);
        snapshot.lastPresentedFrameSequence = frameSequence;
        return snapshot;
    }

    RVX::SamplePostProcessExecutionDiagnostics
        MakeQualifiedPostProcessActualExecution(
            RVX::uint64 frameSequence = 91)
    {
        RVX::SamplePostProcessExecutionDiagnostics diagnostics;
        diagnostics.available = true;
        diagnostics.executionReceiptSchemaVersion =
            RVX::RVX_RENDER_EXECUTION_RECEIPT_SCHEMA_VERSION;
        diagnostics.executionReceiptStructurallyValid = true;
        diagnostics.executionReceiptAvailable = true;
        diagnostics.executionReceiptGraphComposed = true;
        diagnostics.executionReceiptExecutionSucceeded = true;
        diagnostics.executionReceiptPresented = true;
        diagnostics.executionReceiptSucceeded = true;
        diagnostics.frameFeatureSequence = frameSequence;
        diagnostics.receiptFrameSequence = frameSequence;
        diagnostics.lastPresentedFrameSequence = frameSequence;
        diagnostics.presentedFrameAligned = true;
        diagnostics.mainView = true;
        diagnostics.sceneRuntimeId = 7;
        diagnostics.cameraEntityPacked = 0x0000000200000001ULL;
        diagnostics.subViewIndex = 0;
        diagnostics.postProcessFeatureFound = true;
        diagnostics.postProcessFeatureSelected = true;
        diagnostics.postProcessFeatureExecuted = true;
        diagnostics.postProcessFeatureFallbackUsed = false;
        diagnostics.postProcessFeatureGraphPassCount = 4;
        diagnostics.postProcessFeatureExecutedGraphPassCount = 4;
        diagnostics.postProcessReceiptStructurallyValid = true;
        diagnostics.planContentHash = 0x9ABCu;
        diagnostics.exposureStateContentHash = 0xE120u;
        diagnostics.toneMapExposureStateHash = 0xE120u;
        diagnostics.bloomExposureStateHash = 0xE120u;
        diagnostics.taaExposureStateHash = 0;
        diagnostics.exposureMode = RVX::RenderExposureMode::ManualEV100;
        diagnostics.exposureRequested = true;
        diagnostics.exposurePipelineReady = true;
        diagnostics.exposureInputsReady = true;
        diagnostics.exposureExecuted = true;
        diagnostics.exposureHistogramPassCount = 0;
        diagnostics.exposureAdaptationPassCount = 1;
        diagnostics.exposureHistoryAvailableBefore = true;
        diagnostics.exposureHistorySampled = true;
        diagnostics.exposureHistoryCandidateProduced = true;
        diagnostics.exposureHistoryCommitted = true;
        diagnostics.exposureHistoryAbandoned = false;
        diagnostics.exposureHistoryResetReasons =
            RVX::RenderHistoryResetReason::None;
        diagnostics.exposureProbeRequested = true;
        diagnostics.exposureProbeReady = true;
        diagnostics.targetEV100 = 10.0f;
        diagnostics.adaptedEV100 = 10.0f;
        diagnostics.exposureScale = 0.0008138021f;
        diagnostics.preExposure = 0.0008138021f;
        diagnostics.previousPreExposure = 0.0008138021f;
        diagnostics.toneMappingPassCount = 1;
        diagnostics.bloomPassCount = 1;
        diagnostics.colorGradingPassCount = 1;
        diagnostics.fxaaPassCount = 1;
        diagnostics.taaPassCount = 0;
        diagnostics.antiAliasingMode = RVX::RenderAntiAliasingMode::FXAA;
        diagnostics.inputColorDomain =
            RVX::PostProcessColorDomain::SceneLinearHDR;
        diagnostics.plannedOutputColorDomain =
            RVX::PostProcessColorDomain::DisplayEncodedLDR;
        diagnostics.storedOutputColorDomain =
            RVX::PostProcessColorDomain::DisplayEncodedLDR;
        diagnostics.finalOutputFormat = RVX::RHIFormat::RGBA8_UNORM;
        diagnostics.toneMappingTransfer =
            RVX::PostProcessTransfer::SceneLinearToDisplayEncoded;
        diagnostics.presentationTransfer =
            RVX::PostProcessTransfer::SceneLinearToDisplayEncoded;
        diagnostics.hdrInputReady = true;
        diagnostics.displayLinearOutputReady = false;
        diagnostics.encodedOutputReady = true;
        diagnostics.fallbackUsed = false;
        return diagnostics;
    }

    RVX::SamplePostProcessExecutionDiagnostics
        MakeQualifiedTemporalAAActualExecution(
            RVX::uint64 frameSequence = 92)
    {
        RVX::SamplePostProcessExecutionDiagnostics diagnostics =
            MakeQualifiedPostProcessActualExecution(frameSequence);
        diagnostics.postProcessFeatureGraphPassCount = 3;
        diagnostics.postProcessFeatureExecutedGraphPassCount = 3;
        diagnostics.bloomPassCount = 0;
        diagnostics.colorGradingPassCount = 0;
        diagnostics.fxaaPassCount = 0;
        diagnostics.taaPassCount = 1;
        diagnostics.antiAliasingMode = RVX::RenderAntiAliasingMode::TAA;
        diagnostics.taaRequested = true;
        diagnostics.taaPipelineReady = true;
        diagnostics.taaInputsReady = true;
        diagnostics.taaExecuted = true;
        diagnostics.historyAvailableBefore = true;
        diagnostics.historySampled = true;
        diagnostics.historyCandidateProduced = true;
        diagnostics.historyCommitted = true;
        diagnostics.currentJitterPixels = RVX::Vec2(0.25f, -0.125f);
        diagnostics.previousJitterPixels = RVX::Vec2(-0.25f, 0.125f);
        diagnostics.taaResolveGraphPassCount = 1;
        diagnostics.taaHistoryStoreGraphPassCount = 0;
        diagnostics.taaExposureStateHash = diagnostics.exposureStateContentHash;
        return diagnostics;
    }

    RVX::SampleHiZReflectionExecutionDiagnostics
        MakeQualifiedHiZReflectionActualExecution(
            RVX::uint64 frameSequence = 91)
    {
        RVX::SampleHiZReflectionExecutionDiagnostics diagnostics;
        diagnostics.available = true;
        diagnostics.executionReceiptSchemaVersion =
            RVX::RVX_RENDER_EXECUTION_RECEIPT_SCHEMA_VERSION;
        diagnostics.executionReceiptStructurallyValid = true;
        diagnostics.executionReceiptAvailable = true;
        diagnostics.executionReceiptGraphComposed = true;
        diagnostics.executionReceiptExecutionSucceeded = true;
        diagnostics.executionReceiptPresented = true;
        diagnostics.executionReceiptSucceeded = true;
        diagnostics.frameFeatureSequence = frameSequence;
        diagnostics.receiptFrameSequence = frameSequence;
        diagnostics.lastPresentedFrameSequence = frameSequence;
        diagnostics.presentedFrameAligned = true;
        diagnostics.mainView = true;
        diagnostics.graphExecutionFinalized = true;
        diagnostics.requested = true;
        diagnostics.supported = true;
        diagnostics.scheduled = true;
        diagnostics.executed = true;
        diagnostics.hiZBuilt = true;
        diagnostics.globalIBLReady = true;
        diagnostics.fallbackChainResolved = true;
        diagnostics.screenSpaceRequested = true;
        diagnostics.screenSpaceTraceInputsReady = true;
        diagnostics.screenSpaceTraceScheduled = true;
        diagnostics.halfResolutionTrace = true;
        diagnostics.guidedUpscaleScheduled = true;
        diagnostics.guidedUpscaleExecuted = true;
        diagnostics.screenSpaceApplied = true;
        diagnostics.probesApplied = true;
        diagnostics.reflectionRouteEvidenceReady = true;
        diagnostics.routeMaskRadianceSchemaVersion = 1;
        diagnostics.localProbeRadianceQualified = true;
        diagnostics.globalIBLRadianceQualified = true;
        diagnostics.readyProbeCount = 1;
        diagnostics.hiZMipCount = 6;
        diagnostics.hiZGraphPassCount = 6;
        diagnostics.traceGraphPassCount = 1;
        diagnostics.resolveGraphPassCount = 1;
        diagnostics.traceExtent = {641, 361};
        diagnostics.resolvedExtent = {1281, 721};
        diagnostics.reflectionFrameSequence = frameSequence;
        diagnostics.reflectionPlanIdentity = 0x101ULL;
        diagnostics.lightingPlanIdentity = 0x202ULL;
        diagnostics.configurationIdentity = 0x303ULL;
        diagnostics.pipelineIdentity = 0x404ULL;
        diagnostics.depthPyramidIdentity = 0x505ULL;
        diagnostics.reflectionSurfaceIdentity = 0x606ULL;
        diagnostics.exposureStateContentHash = 0x707ULL;
        diagnostics.screenSpaceHitPixelCount = 17;
        diagnostics.localProbePixelCount = 23;
        diagnostics.globalIBLPixelCount = 24;
        diagnostics.reflectionReadbackSampleCount = 76;
        diagnostics.reflectionRouteSampleCount = 64;
        diagnostics.backgroundPixelCount = 5;
        diagnostics.nonReflectivePixelCount = 7;
        return diagnostics;
    }

    TEST(SampleCLIValidation, ParsesCommonOptions)
    {
        const char* argv[] = {
            "BasicRHI",
            "--backend",
            "vulkan",
            "--smoke",
            "--frames",
            "1",
            "--screenshot",
            "actual.ppm",
            "--pixel-probe",
            "162",
            "19",
            "--report",
            "report.json",
            "--width",
            "320",
            "--height",
            "180",
            "--quality",
            "low",
            "--toon-outline-qualification-probe",
            "--translucency-qualification-probe",
            "--diagnostics",
            "--no-validation",
        };

        RVX::SampleCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleCLI(
            static_cast<int>(std::size(argv)),
            argv,
            options,
            &error))
            << error;

        EXPECT_EQ(options.backend, RVX::RHIBackendType::Vulkan);
        EXPECT_TRUE(options.smoke);
        EXPECT_EQ(options.frames, 1u);
        EXPECT_EQ(options.screenshotPath, "actual.ppm");
        EXPECT_TRUE(options.pixelProbeEnabled);
        EXPECT_EQ(options.pixelProbeX, 162u);
        EXPECT_EQ(options.pixelProbeY, 19u);
        EXPECT_EQ(options.reportPath, "report.json");
        EXPECT_EQ(options.width, 320u);
        EXPECT_EQ(options.height, 180u);
        EXPECT_EQ(options.quality, "low");
        EXPECT_TRUE(options.toonOutlineQualificationProbeEnabled);
        EXPECT_TRUE(options.translucencyQualificationProbeEnabled);
        EXPECT_TRUE(options.diagnostics);
        EXPECT_FALSE(options.enableValidation);
    }

    TEST(SampleCLIValidation, SceneCaptureDefaultsToQHD)
    {
        const char* argv[] = {"RenderVerseSamples", "--sample", "stylized-materials", "--screenshot", "scene.ppm"};
        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error)) << error;
        EXPECT_EQ(options.common.width, 2560u);
        EXPECT_EQ(options.common.height, 1440u);
    }

    TEST(SampleCLIValidation, BorderlessWindowIsOptIn)
    {
        const char* defaultArgs[] = {"RenderVerseSamples"};
        RVX::SampleRunnerCLIOptions defaultOptions;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(defaultArgs)), defaultArgs, defaultOptions, &error))
            << error;
        EXPECT_FALSE(defaultOptions.common.borderlessWindow);

        const char* captureArgs[] = {
            "RenderVerseSamples", "--borderless-window", "--width", "3840", "--height", "2160"};
        RVX::SampleRunnerCLIOptions captureOptions;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(captureArgs)), captureArgs, captureOptions, &error))
            << error;
        EXPECT_TRUE(captureOptions.common.borderlessWindow);
        EXPECT_EQ(captureOptions.common.width, 3840u);
        EXPECT_EQ(captureOptions.common.height, 2160u);
    }

    TEST(SampleCLIValidation,
         PostProcessActualExecutionRejectsSchedulingAndReceiptFailures)
    {
        RVX::SamplePostProcessExecutionDiagnostics diagnostics =
            MakeQualifiedPostProcessActualExecution();
        EXPECT_TRUE(diagnostics.IsQualificationReady());

        // The public post-process contract admits only the current receipt
        // ABI. This prevents an old producer from being relabelled as a
        // complete current-frame qualification.
        diagnostics.executionReceiptSchemaVersion = 10;
        EXPECT_FALSE(diagnostics.IsQualificationReady());

        diagnostics.executionReceiptSchemaVersion =
            RVX::RVX_RENDER_EXECUTION_RECEIPT_SCHEMA_VERSION;
        EXPECT_TRUE(diagnostics.IsQualificationReady());

        diagnostics.executionReceiptSchemaVersion = 7;
        EXPECT_FALSE(diagnostics.IsQualificationReady());

        // Graph registration alone is not execution evidence.
        diagnostics = MakeQualifiedPostProcessActualExecution();
        diagnostics.postProcessFeatureExecuted = false;
        diagnostics.postProcessFeatureExecutedGraphPassCount = 0;
        EXPECT_FALSE(diagnostics.IsQualificationReady());

        diagnostics = MakeQualifiedPostProcessActualExecution();
        diagnostics.postProcessReceiptStructurallyValid = false;
        EXPECT_FALSE(diagnostics.IsQualificationReady());

        diagnostics = MakeQualifiedPostProcessActualExecution();
        diagnostics.presentedFrameAligned = false;
        EXPECT_FALSE(diagnostics.IsQualificationReady());

        // A claimed structural result cannot bypass the projected color contract.
        diagnostics = MakeQualifiedPostProcessActualExecution();
        diagnostics.plannedOutputColorDomain =
            RVX::PostProcessColorDomain::DisplayLinearLDR;
        EXPECT_FALSE(diagnostics.IsQualificationReady());

        diagnostics = MakeQualifiedPostProcessActualExecution();
        diagnostics.toneMappingTransfer =
            RVX::PostProcessTransfer::SceneLinearToDisplayLinear;
        EXPECT_FALSE(diagnostics.IsQualificationReady());

        diagnostics = MakeQualifiedPostProcessActualExecution();
        diagnostics.plannedOutputColorDomain =
            RVX::PostProcessColorDomain::DisplayLinearLDR;
        diagnostics.finalOutputFormat = RVX::RHIFormat::RGBA8_UNORM_SRGB;
        diagnostics.toneMappingTransfer =
            RVX::PostProcessTransfer::SceneLinearToDisplayLinear;
        diagnostics.presentationTransfer =
            RVX::PostProcessTransfer::DisplayLinearToEncoded;
        diagnostics.displayLinearOutputReady = true;
        EXPECT_TRUE(diagnostics.IsQualificationReady());
    }

    TEST(SampleCLIValidation,
         ToonExecutionProjectionRequiresPresentedCurrentSchemaEvidence)
    {
        RVX::RenderDiagnosticsSnapshot snapshot =
            MakeSuccessfulToonDiagnosticsSnapshot(113);
        ASSERT_TRUE(snapshot.frameFeatures.executionReceipt.IsStructurallyValid());

        const RVX::SampleToonLightingExecutionDiagnostics lighting =
            RVX::ProjectSampleToonLightingExecutionDiagnostics(snapshot);
        const RVX::SampleToonOutlineExecutionDiagnostics outline =
            RVX::ProjectSampleToonOutlineExecutionDiagnostics(snapshot);
        EXPECT_TRUE(lighting.IsExecutionReady());
        EXPECT_EQ(lighting.programFamily, "toon-lit-v2");
        EXPECT_TRUE(outline.IsExecutionReady());
        EXPECT_TRUE(outline.IsQualificationReady());
        EXPECT_EQ(outline.outlinedPixelCount, 128u);
        EXPECT_EQ(outline.nonToonAffectedPixelCount, 0u);

        snapshot.frameFeatures.executionReceipt.presented = false;
        EXPECT_FALSE(
            RVX::ProjectSampleToonLightingExecutionDiagnostics(snapshot)
                .IsExecutionReady());
        EXPECT_FALSE(
            RVX::ProjectSampleToonOutlineExecutionDiagnostics(snapshot)
                .IsQualificationReady());

        snapshot = MakeSuccessfulToonDiagnosticsSnapshot(113);
        snapshot.frameFeatures.executionReceipt.schemaVersion = 11;
        EXPECT_FALSE(
            RVX::ProjectSampleToonLightingExecutionDiagnostics(snapshot)
                .IsExecutionReady());
        EXPECT_FALSE(
            RVX::ProjectSampleToonOutlineExecutionDiagnostics(snapshot)
                .IsExecutionReady());
    }

    TEST(SampleCLIValidation,
         SchemaElevenReceiptRejectsExecutedFeatureWithoutRecordedWork)
    {
        RVX::RenderExecutionReceipt receipt =
            MakeSuccessfulToonRenderExecutionReceipt(114u);
        ASSERT_TRUE(receipt.deferredOpaque.IsStructurallyValid());
        ASSERT_TRUE(receipt.lighting.IsStructurallyValid());
        ASSERT_TRUE(receipt.deformation.IsStructurallyValid());
        ASSERT_TRUE(receipt.postProcess.IsStructurallyValid());
        ASSERT_TRUE(receipt.ambientOcclusion.IsEmpty());
        ASSERT_TRUE(receipt.toonLighting.IsStructurallyValid());
        ASSERT_TRUE(receipt.toonLighting.IsExecutionReady());
        ASSERT_TRUE(receipt.toonOutline.IsStructurallyValid());
        ASSERT_TRUE(receipt.toonOutline.IsExecutionReady());
        ASSERT_TRUE(receipt.build.IsStructurallyValid());
        ASSERT_TRUE(receipt.frameIdentity.IsValid());
        ASSERT_TRUE(receipt.viewIdentity.IsValid());
        ASSERT_TRUE(receipt.features.front().readiness.IsReadyToExecute());
        ASSERT_EQ(receipt.features.front().graphPassNames.size(),
                  receipt.features.front().graphPassCount);
        ASSERT_TRUE(receipt.IsStructurallyValid());
        ASSERT_FALSE(receipt.features.empty());

        RVX::RenderFeatureExecutionReceipt& feature = receipt.features.front();
        feature.graphPassCount = 0;
        feature.executedGraphPassCount = 0;
        feature.graphPassNames.clear();
        feature.contractCompletedWithoutGraphWork = false;
        EXPECT_FALSE(receipt.IsStructurallyValid());

        feature.contractCompletedWithoutGraphWork = true;
        EXPECT_TRUE(receipt.IsStructurallyValid());
    }

    TEST(SampleCLIValidation,
         ToonOutlineQualificationTargetEvaluationFailsTerminalEvidenceWithoutTimeout)
    {
        constexpr RVX::uint64 TargetFrame = 114u;
        RVX::RenderDiagnosticsSnapshot snapshot =
            MakeSuccessfulToonDiagnosticsSnapshot(TargetFrame);

        auto evaluation =
            RVX::EvaluateSampleToonOutlineQualificationTarget(
                snapshot, TargetFrame);
        EXPECT_TRUE(evaluation.IsReady());
        EXPECT_TRUE(evaluation.diagnostic.empty());

        RVX::RenderToonOutlineExecutionReceipt& outline =
            snapshot.frameFeatures.executionReceipt.toonOutline;
        outline.qualificationReady = false;
        outline.outlinedPixelCount = 0;
        outline.nonToonAffectedPixelCount = 0;
        outline.resolutionAware = false;
        outline.renderWidth = 0;
        outline.renderHeight = 0;
        ASSERT_TRUE(
            snapshot.frameFeatures.executionReceipt.IsStructurallyValid());
        evaluation = RVX::EvaluateSampleToonOutlineQualificationTarget(
            snapshot, TargetFrame);
        EXPECT_EQ(evaluation.state,
                  RVX::SampleToonOutlineQualificationTargetState::Pending);

        outline.diagnostic =
            "ScreenSpaceOutline qualification probe was abandoned after submission";
        ASSERT_TRUE(
            snapshot.frameFeatures.executionReceipt.IsStructurallyValid());
        evaluation = RVX::EvaluateSampleToonOutlineQualificationTarget(
            snapshot, TargetFrame);
        EXPECT_TRUE(evaluation.IsFailed());
        EXPECT_EQ(evaluation.diagnostic, outline.diagnostic);

        snapshot = MakeSuccessfulToonDiagnosticsSnapshot(TargetFrame);
        snapshot.frameFeatures.executionReceipt.toonOutline.outlinedPixelCount =
            0;
        ASSERT_TRUE(
            snapshot.frameFeatures.executionReceipt.IsStructurallyValid());
        evaluation = RVX::EvaluateSampleToonOutlineQualificationTarget(
            snapshot, TargetFrame);
        EXPECT_TRUE(evaluation.IsFailed());
        EXPECT_NE(evaluation.diagnostic.find("zero outlined"),
                  std::string::npos);

        snapshot = MakeSuccessfulToonDiagnosticsSnapshot(TargetFrame);
        snapshot.frameFeatures.executionReceipt.toonLighting = {};
        EXPECT_FALSE(
            snapshot.frameFeatures.executionReceipt.IsStructurallyValid());
        evaluation = RVX::EvaluateSampleToonOutlineQualificationTarget(
            snapshot, TargetFrame);
        EXPECT_TRUE(evaluation.IsFailed());

        evaluation = RVX::EvaluateSampleToonOutlineQualificationTarget(
            MakeSuccessfulToonDiagnosticsSnapshot(TargetFrame + 1u),
            TargetFrame);
        EXPECT_EQ(evaluation.state,
                  RVX::SampleToonOutlineQualificationTargetState::Unrelated);
    }

    TEST(SampleCLIValidation,
         TemporalAAQualificationRequiresSampledAndPresentedHistory)
    {
        RVX::SamplePostProcessExecutionDiagnostics diagnostics =
            MakeQualifiedTemporalAAActualExecution();
        EXPECT_TRUE(diagnostics.IsTemporalAAQualificationReady());
        EXPECT_FALSE(diagnostics.IsQualificationReady());

        diagnostics.historySampled = false;
        EXPECT_FALSE(diagnostics.IsTemporalAAQualificationReady());

        diagnostics = MakeQualifiedTemporalAAActualExecution();
        diagnostics.historyCommitted = false;
        EXPECT_FALSE(diagnostics.IsTemporalAAQualificationReady());

        diagnostics = MakeQualifiedTemporalAAActualExecution();
        diagnostics.historyAbandoned = true;
        EXPECT_FALSE(diagnostics.IsTemporalAAQualificationReady());

        diagnostics = MakeQualifiedTemporalAAActualExecution();
        diagnostics.taaResolveGraphPassCount = 0;
        EXPECT_FALSE(diagnostics.IsTemporalAAQualificationReady());

        diagnostics = MakeQualifiedTemporalAAActualExecution();
        diagnostics.fxaaPassCount = 1;
        EXPECT_FALSE(diagnostics.IsTemporalAAQualificationReady());

        diagnostics = MakeQualifiedTemporalAAActualExecution();
        diagnostics.previousJitterPixels = diagnostics.currentJitterPixels;
        EXPECT_FALSE(diagnostics.IsTemporalAAQualificationReady());

        diagnostics = MakeQualifiedTemporalAAActualExecution();
        diagnostics.currentJitterPixels = RVX::Vec2(0.0f);
        diagnostics.previousJitterPixels = RVX::Vec2(0.0f);
        EXPECT_FALSE(diagnostics.IsTemporalAAQualificationReady());

        diagnostics = MakeQualifiedTemporalAAActualExecution();
        diagnostics.currentJitterPixels.x =
            std::numeric_limits<RVX::float32>::quiet_NaN();
        EXPECT_FALSE(diagnostics.IsTemporalAAQualificationReady());
    }

    TEST(SampleCLIValidation,
         ExposureQualificationRequiresRendererProjectedStateAndProbe)
    {
        RVX::SamplePostProcessExecutionDiagnostics diagnostics =
            MakeQualifiedTemporalAAActualExecution();
        diagnostics.bloomPassCount = 1;
        diagnostics.bloomExposureStateHash = diagnostics.exposureStateContentHash;
        diagnostics.taaExposureStateHash = diagnostics.exposureStateContentHash;

        EXPECT_TRUE(diagnostics.IsManualEV100ExposureQualificationReady());
        EXPECT_FALSE(diagnostics.IsHistogramAutoExposureQualificationReady());

        const RVX::SamplePostProcessExecutionDiagnostics validManual =
            diagnostics;
        const auto rejectsOutOfRangeExposureScale =
            [&validManual](
                RVX::float32 RVX::SamplePostProcessExecutionDiagnostics::* field,
                RVX::float32 value)
        {
            RVX::SamplePostProcessExecutionDiagnostics invalid = validManual;
            invalid.*field = value;
            return !invalid.IsManualEV100ExposureQualificationReady();
        };
        const RVX::float32 belowMinimumExposure = std::nextafter(
            RVX::RVX_RENDER_EXPOSURE_MIN_SCALE, 0.0f);
        const RVX::float32 aboveMaximumExposure = std::nextafter(
            RVX::RVX_RENDER_EXPOSURE_MAX_SCALE,
            std::numeric_limits<RVX::float32>::infinity());
        EXPECT_TRUE(rejectsOutOfRangeExposureScale(
            &RVX::SamplePostProcessExecutionDiagnostics::exposureScale,
            belowMinimumExposure));
        EXPECT_TRUE(rejectsOutOfRangeExposureScale(
            &RVX::SamplePostProcessExecutionDiagnostics::preExposure,
            belowMinimumExposure));
        EXPECT_TRUE(rejectsOutOfRangeExposureScale(
            &RVX::SamplePostProcessExecutionDiagnostics::previousPreExposure,
            belowMinimumExposure));
        EXPECT_TRUE(rejectsOutOfRangeExposureScale(
            &RVX::SamplePostProcessExecutionDiagnostics::exposureScale,
            aboveMaximumExposure));
        EXPECT_TRUE(rejectsOutOfRangeExposureScale(
            &RVX::SamplePostProcessExecutionDiagnostics::preExposure,
            aboveMaximumExposure));
        EXPECT_TRUE(rejectsOutOfRangeExposureScale(
            &RVX::SamplePostProcessExecutionDiagnostics::previousPreExposure,
            aboveMaximumExposure));

        RVX::float32 lowPhysicalScale = 0.0f;
        ASSERT_TRUE(RVX::TryCalculateRenderExposureScale(
            RVX::RVX_RENDER_EXPOSURE_MAX_EV100,
            0.0f,
            lowPhysicalScale));
        RVX::SamplePostProcessExecutionDiagnostics lowScaleManual = validManual;
        lowScaleManual.targetEV100 = RVX::RVX_RENDER_EXPOSURE_MAX_EV100;
        lowScaleManual.adaptedEV100 = RVX::RVX_RENDER_EXPOSURE_MAX_EV100;
        lowScaleManual.exposureScale = lowPhysicalScale;
        lowScaleManual.preExposure = lowPhysicalScale;
        lowScaleManual.previousPreExposure = lowPhysicalScale;
        EXPECT_TRUE(lowScaleManual.IsManualEV100ExposureQualificationReady());

        RVX::SamplePostProcessExecutionDiagnostics wrongLowScaleManual =
            lowScaleManual;
        const RVX::float32 wrongLowPhysicalScale = lowPhysicalScale * 100.0f;
        wrongLowScaleManual.exposureScale = wrongLowPhysicalScale;
        wrongLowScaleManual.preExposure = wrongLowPhysicalScale;
        wrongLowScaleManual.previousPreExposure = wrongLowPhysicalScale;
        EXPECT_FALSE(
            wrongLowScaleManual.IsManualEV100ExposureQualificationReady());

        diagnostics.exposureProbeReady = false;
        EXPECT_FALSE(diagnostics.IsManualEV100ExposureQualificationReady());

        diagnostics = MakeQualifiedTemporalAAActualExecution();
        diagnostics.bloomPassCount = 1;
        diagnostics.bloomExposureStateHash = diagnostics.exposureStateContentHash;
        diagnostics.taaExposureStateHash = diagnostics.exposureStateContentHash;
        diagnostics.exposureMode = RVX::RenderExposureMode::HistogramAuto;
        diagnostics.exposureHistogramPassCount = 2;
        EXPECT_TRUE(diagnostics.IsHistogramAutoExposureQualificationReady());

        diagnostics.toneMapExposureStateHash = 0;
        EXPECT_FALSE(diagnostics.IsHistogramAutoExposureQualificationReady());

        diagnostics = MakeQualifiedTemporalAAActualExecution();
        diagnostics.bloomPassCount = 1;
        diagnostics.bloomExposureStateHash = diagnostics.exposureStateContentHash;
        diagnostics.taaExposureStateHash = diagnostics.exposureStateContentHash;
        diagnostics.exposureHistoryCommitted = false;
        EXPECT_FALSE(diagnostics.IsManualEV100ExposureQualificationReady());
    }

    TEST(SampleCLIValidation, SmokeDefaultsToEightFrames)
    {
        const char* argv[] = {"BasicRHI", "--smoke"};

        RVX::SampleCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleCLI(
            static_cast<int>(std::size(argv)),
            argv,
            options,
            &error))
            << error;

        EXPECT_TRUE(options.smoke);
        EXPECT_EQ(options.frames, 8u);
    }

    TEST(SampleCLIValidation, PixelProbeIsDisabledByDefault)
    {
        const char* argv[] = {"BasicRHI", "--frames", "1"};

        RVX::SampleCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;

        EXPECT_FALSE(options.pixelProbeEnabled);
        EXPECT_EQ(options.pixelProbeX, 0u);
        EXPECT_EQ(options.pixelProbeY, 0u);
    }

    TEST(SampleCLIValidation,
         GPUSceneCullingQualificationIsExplicitAndIndependentOfPixelProbe)
    {
        const char* defaultArgv[] = {"BasicRHI", "--frames", "1"};
        RVX::SampleCLIOptions defaultOptions;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleCLI(static_cast<int>(std::size(defaultArgv)),
                                        defaultArgv,
                                        defaultOptions,
                                        &error))
            << error;
        EXPECT_FALSE(defaultOptions.gpuSceneCullingQualificationEnabled);
        EXPECT_FALSE(defaultOptions.pixelProbeEnabled);

        const char* qualificationArgv[] = {
            "BasicRHI",
            "--frames",
            "1",
            "--gpu-scene-culling-qualification",
        };
        RVX::SampleCLIOptions qualificationOptions;
        ASSERT_TRUE(RVX::ParseSampleCLI(
            static_cast<int>(std::size(qualificationArgv)),
            qualificationArgv,
            qualificationOptions,
            &error))
            << error;
        EXPECT_TRUE(qualificationOptions.gpuSceneCullingQualificationEnabled);
        EXPECT_FALSE(qualificationOptions.pixelProbeEnabled);
    }

    TEST(SampleCLIValidation,
         DirectOpaqueRasterReadbackQualificationIsExplicitAndIndependentOfPixelProbe)
    {
        const char* defaultArgv[] = {"BasicRHI", "--frames", "1"};
        RVX::SampleCLIOptions defaultOptions;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleCLI(static_cast<int>(std::size(defaultArgv)),
                                        defaultArgv,
                                        defaultOptions,
                                        &error))
            << error;
        EXPECT_FALSE(defaultOptions.directOpaqueRasterReadbackQualificationEnabled);
        EXPECT_FALSE(defaultOptions.pixelProbeEnabled);

        const char* qualificationArgv[] = {
            "BasicRHI",
            "--frames",
            "1",
            "--direct-opaque-raster-readback-qualification",
        };
        RVX::SampleCLIOptions qualificationOptions;
        ASSERT_TRUE(RVX::ParseSampleCLI(
            static_cast<int>(std::size(qualificationArgv)),
            qualificationArgv,
            qualificationOptions,
            &error))
            << error;
        EXPECT_TRUE(
            qualificationOptions.directOpaqueRasterReadbackQualificationEnabled);
        EXPECT_FALSE(qualificationOptions.pixelProbeEnabled);
    }

    TEST(SampleCLIValidation,
         ExposureQualificationProbeIsExplicitAndIndependentOfPixelProbe)
    {
        const char* qualificationArgv[] = {
            "BasicRHI",
            "--frames",
            "1",
            "--exposure-qualification-probe",
        };
        RVX::SampleCLIOptions qualificationOptions;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleCLI(
            static_cast<int>(std::size(qualificationArgv)),
            qualificationArgv,
            qualificationOptions,
            &error))
            << error;
        EXPECT_TRUE(qualificationOptions.exposureQualificationProbeEnabled);
        EXPECT_FALSE(qualificationOptions.pixelProbeEnabled);
    }

    TEST(SampleCLIValidation,
         AmbientOcclusionQualificationProbeIsExplicitAndIndependentOfPixelProbe)
    {
        const char* qualificationArgv[] = {
            "BasicRHI",
            "--frames",
            "1",
            "--ambient-occlusion-qualification-probe",
        };
        RVX::SampleCLIOptions qualificationOptions;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleCLI(
            static_cast<int>(std::size(qualificationArgv)),
            qualificationArgv,
            qualificationOptions,
            &error))
            << error;
        EXPECT_TRUE(
            qualificationOptions.ambientOcclusionQualificationProbeEnabled);
        EXPECT_FALSE(qualificationOptions.pixelProbeEnabled);
    }

    TEST(SampleCLIValidation,
         HiZReflectionQualificationProbeIsExplicitAndIndependentOfPixelProbe)
    {
        const char* qualificationArgv[] = {
            "BasicRHI",
            "--frames",
            "1",
            "--hiz-reflection-qualification-probe",
        };
        RVX::SampleCLIOptions qualificationOptions;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleCLI(
            static_cast<int>(std::size(qualificationArgv)),
            qualificationArgv,
            qualificationOptions,
            &error))
            << error;
        EXPECT_TRUE(
            qualificationOptions.hiZReflectionQualificationProbeEnabled);
        EXPECT_FALSE(qualificationOptions.pixelProbeEnabled);
    }

    TEST(SampleCLIValidation,
         RunnerRejectsCombinedExposureAndAmbientOcclusionQualificationProbes)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--exposure-qualification-probe",
            "--ambient-occlusion-qualification-probe",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error));
        EXPECT_NE(error.find("mutually exclusive"), std::string::npos);
    }

    TEST(SampleCLIValidation,
         RunnerRejectsCombinedHiZReflectionAndAmbientOcclusionQualificationProbes)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--hiz-reflection-qualification-probe",
            "--ambient-occlusion-qualification-probe",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error));
        EXPECT_NE(error.find("mutually exclusive"), std::string::npos);
    }

    TEST(SampleCLIValidation,
         ValidationRunIdSerializesAtSchemaTwentyFourBoundary)
    {
        RVX::SampleReport schema24;
        schema24.schemaVersion =
            RVX::RVX_SAMPLE_REPORT_PRE_AMBIENT_OCCLUSION_EXECUTION_SCHEMA_VERSION;
        schema24.validationRunId = std::string(32, 'a');
        std::ostringstream schema24Stream;
        RVX::WriteSampleReportJson(schema24Stream, schema24);
        EXPECT_NE(schema24Stream.str().find(
                      "\"validationRunId\": \"" +
                      std::string(32, 'a') + "\""),
                  std::string::npos);

        RVX::SampleReport schema23;
        schema23.schemaVersion =
            RVX::RVX_SAMPLE_REPORT_PRE_AMBIENT_OCCLUSION_EXECUTION_SCHEMA_VERSION -
            1u;
        schema23.validationRunId = std::string(32, 'b');
        std::ostringstream schema23Stream;
        RVX::WriteSampleReportJson(schema23Stream, schema23);
        EXPECT_EQ(schema23Stream.str().find("\"validationRunId\""),
                  std::string::npos);
    }

    TEST(SampleCLIValidation, PixelProbeRejectsMalformedCoordinates)
    {
        const char* argv[] = {"BasicRHI", "--pixel-probe", "x", "19"};

        RVX::SampleCLIOptions options;
        std::string error;
        EXPECT_FALSE(RVX::ParseSampleCLI(
            static_cast<int>(std::size(argv)), argv, options, &error));
        EXPECT_NE(error.find("--pixel-probe"), std::string::npos);
    }

    TEST(SampleCLIValidation, PixelProbeIdentityRequiresItsCompletedCaptureFrame)
    {
        RVX::RenderFrameCaptureResult capture;
        capture.code = RVX::RenderFrameCaptureResultCode::Completed;
        capture.requestId = 17;
        capture.frameSequence = 19;
        capture.width = 64;
        capture.height = 64;
        capture.rowPitch = 256;
        capture.bytesPerPixel = 4;
        capture.bytes = {0, 0, 0, 0};
        capture.pixelProbe.code = RVX::RenderFramePixelProbeResultCode::Completed;
        capture.pixelProbe.requestId = 17;
        capture.pixelProbe.frameSequence = 19;
        capture.pixelProbe.requiredSceneRevision = 11;
        capture.pixelProbe.runtimeSurfaceGeneration = 7;
        capture.pixelProbe.preToneFormat = RVX::RHIFormat::RGBA16_FLOAT;

        EXPECT_TRUE(capture.HasMatchingCompletedPixelProbe());
        capture.pixelProbe.frameSequence = 20;
        EXPECT_FALSE(capture.HasMatchingCompletedPixelProbe());
        capture.pixelProbe.frameSequence = 19;
        capture.pixelProbe.requestId = 18;
        EXPECT_FALSE(capture.HasMatchingCompletedPixelProbe());
    }

    TEST(SampleCLIValidation, ScreenshotWriterKeepsTheOrderOfRowsAndColors)
    {
        RVX::RenderFrameCaptureResult capture;
        capture.code = RVX::RenderFrameCaptureResultCode::Completed;
        capture.requestId = 17;
        capture.frameSequence = 19;
        capture.width = 2;
        capture.height = 2;
        capture.rowPitch = 8;
        capture.bytesPerPixel = 4;
        capture.format = RVX::RHIFormat::RGBA8_UNORM;
        capture.bytes = {
            0, 0, 255, 255, 0, 255, 0, 255,
            255, 0, 0, 255, 255, 255, 255, 255,
        };

        const std::filesystem::path output = std::filesystem::path(::testing::TempDir()) / "rvx-screenshot-rows.ppm";
        std::error_code removeError;
        std::filesystem::remove(output, removeError);

        std::string error;
        ASSERT_TRUE(RVX::WriteSampleScreenshotPPM(capture, output, &error))
            << error;

        std::ifstream stream(output, std::ios::binary);
        ASSERT_TRUE(stream.is_open());
        const std::string actual((std::istreambuf_iterator<char>(stream)),
                                 std::istreambuf_iterator<char>());
        std::string expected = "P6\n2 2\n255\n";
        const auto appendPixel = [&expected](RVX::uint8 r,
                                             RVX::uint8 g,
                                             RVX::uint8 b)
        {
            expected.push_back(static_cast<char>(r));
            expected.push_back(static_cast<char>(g));
            expected.push_back(static_cast<char>(b));
        };
        appendPixel(0, 0, 255);
        appendPixel(0, 255, 0);
        appendPixel(255, 0, 0);
        appendPixel(255, 255, 255);
        EXPECT_EQ(actual, expected);

        stream.close();
        std::filesystem::remove(output, removeError);
    }

    TEST(SampleCLIValidation, PixelProbeReportEmitsRawBitsOnlyWhenComplete)
    {
        RVX::SampleReport report;
        report.schemaVersion = RVX::RVX_SAMPLE_REPORT_PIXEL_PROBE_SCHEMA_VERSION;
        report.pass = true;
        RVX::SamplePixelProbeReport probe;
        probe.complete = true;
        probe.resultCode = static_cast<RVX::uint32>(
            RVX::RenderFramePixelProbeResultCode::Completed);
        probe.requestId = 17;
        probe.frameSequence = 19;
        probe.requiredSceneRevision = 11;
        probe.runtimeSurfaceGeneration = 7;
        probe.x = 162;
        probe.y = 19;
        probe.preToneRGBA16FloatBits = {0x3C00u, 0x3800u, 0x0000u, 0x3C00u};
        probe.finalBGRA8Bits = {0x20u, 0x1Fu, 0x52u, 0xFFu};
        report.pixelProbe = probe;

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();
        EXPECT_NE(json.find("\"schemaVersion\": 16"), std::string::npos);
        EXPECT_NE(json.find("\"preToneRGBA16FloatBits\": [\"0x3C00\", \"0x3800\", \"0x0000\", \"0x3C00\"]"),
                  std::string::npos);
        EXPECT_NE(json.find("\"finalBGRA8Bits\": [\"0x20\", \"0x1F\", \"0x52\", \"0xFF\"]"),
                  std::string::npos);

        RVX::SampleReport ordinary;
        ordinary.schemaVersion = RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        ordinary.pass = true;
        std::ostringstream ordinaryStream;
        RVX::WriteSampleReportJson(ordinaryStream, ordinary);
        EXPECT_EQ(ordinaryStream.str().find("\"pixelProbe\""),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         HiZReflectionExecutionRequiresExactTraceResolutionEvidence)
    {
        RVX::SampleHiZReflectionExecutionDiagnostics diagnostics =
            MakeQualifiedHiZReflectionActualExecution();
        EXPECT_TRUE(diagnostics.IsExecutionReady());

        diagnostics.traceExtent.width = 640;
        EXPECT_FALSE(diagnostics.IsExecutionReady());

        diagnostics = MakeQualifiedHiZReflectionActualExecution();
        diagnostics.guidedUpscaleExecuted = false;
        EXPECT_FALSE(diagnostics.IsExecutionReady());

        diagnostics = MakeQualifiedHiZReflectionActualExecution();
        diagnostics.halfResolutionTrace = false;
        diagnostics.guidedUpscaleScheduled = false;
        diagnostics.guidedUpscaleExecuted = false;
        diagnostics.traceExtent = diagnostics.resolvedExtent;
        EXPECT_TRUE(diagnostics.IsExecutionReady());

        diagnostics.guidedUpscaleScheduled = true;
        EXPECT_FALSE(diagnostics.IsExecutionReady());
    }

    TEST(SampleCLIValidation,
         SampleReportSerializesA3HiZTraceEvidenceWithoutChangingSchema34)
    {
        RVX::SampleReport current;
        current.schemaVersion = RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        current.renderDiagnostics.hizReflectionActualExecution =
            MakeQualifiedHiZReflectionActualExecution();
        std::ostringstream currentStream;
        RVX::WriteSampleReportJson(currentStream, current);
        const std::string currentJson = currentStream.str();
        EXPECT_NE(currentJson.find("\"schemaVersion\": 36"),
                  std::string::npos);
        EXPECT_NE(currentJson.find("\"halfResolutionTrace\": true"),
                  std::string::npos);
        EXPECT_NE(currentJson.find("\"guidedUpscaleScheduled\": true"),
                  std::string::npos);
        EXPECT_NE(currentJson.find("\"guidedUpscaleExecuted\": true"),
                  std::string::npos);
        EXPECT_NE(currentJson.find("\"traceExtent\": {\"width\": 641, \"height\": 361}"),
                  std::string::npos);
        EXPECT_NE(currentJson.find("\"resolvedExtent\": {\"width\": 1281, \"height\": 721}"),
                  std::string::npos);

        RVX::SampleReport legacy = current;
        legacy.schemaVersion =
            RVX::RVX_SAMPLE_REPORT_PRE_HALF_RESOLUTION_SSR_EXECUTION_SCHEMA_VERSION;
        std::ostringstream legacyStream;
        RVX::WriteSampleReportJson(legacyStream, legacy);
        const std::string legacyJson = legacyStream.str();
        EXPECT_NE(legacyJson.find("\"schemaVersion\": 34"),
                  std::string::npos);
        EXPECT_EQ(legacyJson.find("\"halfResolutionTrace\""),
                  std::string::npos);
        EXPECT_EQ(legacyJson.find("\"guidedUpscaleScheduled\""),
                  std::string::npos);
        EXPECT_EQ(legacyJson.find("\"guidedUpscaleExecuted\""),
                  std::string::npos);
        EXPECT_EQ(legacyJson.find("\"traceExtent\""), std::string::npos);
        EXPECT_EQ(legacyJson.find("\"resolvedExtent\""),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         CurrentReportWritesExactVisualAndRenderExecutionReceipts)
    {
        RVX::SampleReport report;
        report.schemaVersion = RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        report.validationRunId = std::string(32, '1');
        report.submittedFrameSequence = 91;
        report.presentedFrameSequence = 91;
        report.pass = true;

        RVX::SampleVisualContractReceipt receipt;
        receipt.manifestSchema = "RVX.SampleManifest";
        receipt.manifestSchemaVersion = 1;
        receipt.manifestContentSha256 = std::string(64, 'a');
        receipt.visualContractVersion = 3;
        receipt.domain = RVX::SampleDomain::Rendering;
        receipt.intent = RVX::SampleIntent::Regression;
        receipt.requestedPipeline =
            RVX::SamplePipelineRecipe::DeferredQuality;
        receipt.observedPipeline =
            RVX::SamplePipelineRecipe::DeferredQuality;
        receipt.quality = RVX::SampleQualityTier::High;
        receipt.cameraBookmarkId = "hero";
        receipt.fixedTimeNumerator = 1;
        receipt.fixedTimeDenominator = 60;
        receipt.deterministicSeed =
            std::numeric_limits<RVX::uint32>::max();
        receipt.captureTick = 16;
        receipt.captureCarryingFrameSequence = 91;
        receipt.captureSceneRuntimeId = 7;
        receipt.captureCameraEntityPacked = 0x0000000200000001ULL;
        receipt.captureSceneRevision = 17;
        receipt.captureSurfaceGeneration = 3;
        receipt.captureConfigurationRevision = 5;
        receipt.deterministicQualification = true;
        receipt.renderExecutionReceipt =
            MakeSuccessfulRenderExecutionReceipt(91);
        receipt.renderExecutionReceipt->schemaVersion =
            RVX::RVX_RENDER_EXECUTION_RECEIPT_SCHEMA_VERSION;
        receipt.satisfied = true;
        report.visualContractReceipt = receipt;

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();
        EXPECT_NE(json.find("\"schemaVersion\": 36"), std::string::npos);
        EXPECT_NE(json.find("\"waterSurfaceActualExecution\": {"),
                  std::string::npos);
        EXPECT_NE(json.find("\"qualifiedWater\": false"),
                  std::string::npos);
        EXPECT_NE(json.find("\"validationRunId\": \"" +
                            std::string(32, '1') + "\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"visualContractReceipt\": {"),
                  std::string::npos);
        EXPECT_NE(json.find("\"manifestSchema\": \"RVX.SampleManifest\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"manifestSchemaVersion\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find(std::string(64, 'a')), std::string::npos);
        EXPECT_NE(json.find("\"visualContractVersion\": 3"),
                  std::string::npos);
        EXPECT_NE(json.find("\"domain\": \"rendering\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"intent\": \"regression\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"requestedPipeline\": \"deferred\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"observedPipeline\": \"deferred\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"quality\": \"high\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"cameraBookmarkId\": \"hero\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"fixedTimeNumerator\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"fixedTimeDenominator\": 60"),
                  std::string::npos);
        EXPECT_NE(json.find("\"deterministicSeed\": 4294967295"),
                  std::string::npos);
        EXPECT_NE(json.find("\"captureTick\": 16"),
                  std::string::npos);
        EXPECT_NE(json.find("\"captureCarryingFrameSequence\": 91"),
                  std::string::npos);
        EXPECT_NE(json.find("\"captureSceneRuntimeId\": 7"),
                  std::string::npos);
        EXPECT_NE(json.find("\"captureCameraEntityPacked\": 8589934593"),
                  std::string::npos);
        EXPECT_NE(json.find("\"captureSceneRevision\": 17"),
                  std::string::npos);
        EXPECT_NE(json.find("\"captureSurfaceGeneration\": 3"),
                  std::string::npos);
        EXPECT_NE(json.find("\"captureConfigurationRevision\": 5"),
                  std::string::npos);
        EXPECT_NE(json.find("\"deterministicQualification\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"renderExecutionReceipt\": {"),
                  std::string::npos);
        EXPECT_NE(json.find("\"schemaVersion\": 13"), std::string::npos);
        EXPECT_NE(json.find("\"sourceCommit\": \"" + std::string(40, 'a') +
                            "\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"preset\": \"win_x64_pr_debug\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"frameSequence\": 91"), std::string::npos);
        EXPECT_NE(json.find("\"sceneRevision\": 17"), std::string::npos);
        EXPECT_NE(json.find("\"surfaceGeneration\": 3"),
                  std::string::npos);
        EXPECT_NE(json.find("\"configurationRevision\": 5"),
                  std::string::npos);
        EXPECT_NE(json.find("\"sceneRuntimeId\": 7"), std::string::npos);
        EXPECT_NE(json.find("\"role\": \"main\""), std::string::npos);
        EXPECT_NE(json.find("\"backend\": \"dx12\""), std::string::npos);
        EXPECT_NE(json.find("\"requestedRecipe\": \"deferred\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"resolvedRecipe\": \"deferred\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"profileHash\": "), std::string::npos);
        EXPECT_NE(json.find("\"deferredOpaque\": {"),
                  std::string::npos);
        EXPECT_NE(json.find("\"status\": \"completed\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"plannedPacketCount\": 2"),
                  std::string::npos);
        EXPECT_NE(json.find("\"executedPacketCount\": 2"),
                  std::string::npos);
        EXPECT_NE(json.find("\"lighting\": {"), std::string::npos);
        EXPECT_NE(json.find("\"lightingPlanIdentity\": 43981"),
                  std::string::npos);
        EXPECT_NE(json.find("\"sceneLightStateHash\": 4660"),
                  std::string::npos);
        EXPECT_NE(json.find("\"primaryDirectionalLightId\": 27"),
                  std::string::npos);
        EXPECT_NE(json.find("\"pointLightRequestedCount\": 3"),
                  std::string::npos);
        EXPECT_NE(json.find("\"pointLightOverflowCount\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"spotLightCapacity\": 4"),
                  std::string::npos);
        EXPECT_NE(json.find("\"csmInputsReady\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"csmExecutionReady\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"iblInputsReady\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"iblExecutionReady\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"deformation\": {"), std::string::npos);
        EXPECT_NE(json.find("\"deformationContentHash\": 22136"),
                  std::string::npos);
        EXPECT_NE(json.find("\"skinnedObjectCount\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"paletteMatrixCount\": 64"),
                  std::string::npos);
        EXPECT_NE(json.find("\"previousPaletteObjectCount\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"currentPaletteBufferReady\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"previousPaletteBufferReady\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"opaqueSkinnedDrawCount\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"shadowSkinnedDrawCount\": 2"),
                  std::string::npos);
        EXPECT_NE(json.find("\"velocitySkinnedDrawCount\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"velocityPreviousPaletteDrawCount\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"postProcess\": {"), std::string::npos);
        EXPECT_NE(json.find("\"planContentHash\": 39612"),
                  std::string::npos);
        EXPECT_NE(json.find("\"toneMappingPassCount\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"bloomPassCount\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"colorGradingPassCount\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"fxaaPassCount\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"taaPassCount\": 0"),
                  std::string::npos);
        EXPECT_NE(json.find("\"antiAliasingMode\": \"fxaa\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"taaRequested\": false"),
                  std::string::npos);
        EXPECT_NE(json.find("\"inputColorDomain\": \"scene-linear-hdr\""),
                  std::string::npos);
        EXPECT_NE(json.find(
                      "\"plannedOutputColorDomain\": \"display-encoded-ldr\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"storedOutputColorDomain\": \"display-encoded-ldr\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"finalOutputFormat\": \"rgba8-unorm\""),
                  std::string::npos);
        EXPECT_NE(json.find(
                      "\"toneMappingTransfer\": \"scene-linear-to-display-encoded\""),
                  std::string::npos);
        EXPECT_NE(json.find(
                      "\"presentationTransfer\": \"scene-linear-to-display-encoded\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"displayLinearOutputReady\": false"),
                  std::string::npos);
        EXPECT_NE(json.find("\"executionSucceeded\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"presented\": true"), std::string::npos);
        EXPECT_NE(json.find("\"succeeded\": true"), std::string::npos);
        EXPECT_NE(json.find("\"features\": ["), std::string::npos);
        EXPECT_NE(json.find("\"featureId\": 1"), std::string::npos);
        EXPECT_NE(json.find("\"phase\": \"geometry\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"requirement\": \"required\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"selectedFallbackFeatureId\": 0"),
                  std::string::npos);
        EXPECT_NE(json.find("\"fallbackForFeatureId\": 0"),
                  std::string::npos);
        EXPECT_NE(json.find("\"executedGraphPassCount\": 2"),
                  std::string::npos);
        EXPECT_NE(json.find("\"satisfied\": true"), std::string::npos);

        EXPECT_NE(json.find("\"ambientOcclusion\": {"),
                  std::string::npos);
        EXPECT_NE(json.find("\"hybridRayTracing\": {"),
                  std::string::npos);
        EXPECT_NE(json.find("\"shadowRoute\": \"none\""),
                  std::string::npos);

        RVX::RenderExecutionReceipt legacyV2Receipt =
            MakeSuccessfulRenderExecutionReceipt(91);
        legacyV2Receipt.schemaVersion = 2;
        legacyV2Receipt.lighting = {};
        legacyV2Receipt.deformation = {};
        legacyV2Receipt.postProcess = {};
        report.visualContractReceipt->renderExecutionReceipt = legacyV2Receipt;
        std::ostringstream legacyV2Stream;
        RVX::WriteSampleReportJson(legacyV2Stream, report);
        EXPECT_NE(legacyV2Stream.str().find("\"schemaVersion\": 2"),
                  std::string::npos);
        EXPECT_EQ(legacyV2Stream.str().find("\"lighting\":"),
                  std::string::npos);
        EXPECT_EQ(legacyV2Stream.str().find("\"deformation\":"),
                  std::string::npos);
        EXPECT_EQ(legacyV2Stream.str().find("\"postProcess\":"),
                  std::string::npos);

        RVX::RenderExecutionReceipt legacyV4Receipt =
            MakeSuccessfulRenderExecutionReceipt(91);
        legacyV4Receipt.schemaVersion = 4;
        legacyV4Receipt.deformation = {};
        legacyV4Receipt.postProcess = {};
        report.visualContractReceipt->renderExecutionReceipt = legacyV4Receipt;
        std::ostringstream legacyV4Stream;
        RVX::WriteSampleReportJson(legacyV4Stream, report);
        EXPECT_NE(legacyV4Stream.str().find("\"schemaVersion\": 4"),
                  std::string::npos);
        EXPECT_NE(legacyV4Stream.str().find("\"lighting\":"),
                  std::string::npos);
        EXPECT_EQ(legacyV4Stream.str().find("\"deformation\":"),
                  std::string::npos);
        EXPECT_EQ(legacyV4Stream.str().find("\"postProcess\":"),
                  std::string::npos);

        RVX::RenderExecutionReceipt unreleasedV3Receipt = legacyV2Receipt;
        unreleasedV3Receipt.schemaVersion = 3;
        report.visualContractReceipt->renderExecutionReceipt = unreleasedV3Receipt;
        std::ostringstream unreleasedV3Stream;
        RVX::WriteSampleReportJson(unreleasedV3Stream, report);
        EXPECT_EQ(unreleasedV3Stream.str().find("\"deferredOpaque\":"),
                  std::string::npos);
        EXPECT_EQ(unreleasedV3Stream.str().find("\"lighting\":"),
                  std::string::npos);

        RVX::RenderExecutionReceipt legacyV1Receipt = legacyV2Receipt;
        legacyV1Receipt.schemaVersion = 1;
        legacyV1Receipt.deferredOpaque = {};
        report.visualContractReceipt->renderExecutionReceipt = legacyV1Receipt;
        std::ostringstream legacyV1Stream;
        RVX::WriteSampleReportJson(legacyV1Stream, report);
        EXPECT_NE(legacyV1Stream.str().find("\"schemaVersion\": 1"),
                  std::string::npos);
        EXPECT_EQ(legacyV1Stream.str().find("\"deferredOpaque\":"),
                  std::string::npos);
        EXPECT_EQ(legacyV1Stream.str().find("\"lighting\":"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         SchemaTenRenderReceiptSerializesAmbientOcclusionVelocityPayload)
    {
        RVX::SampleReport report;
        report.schemaVersion = RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        report.visualContractReceipt.emplace();
        report.visualContractReceipt->renderExecutionReceipt =
            MakeSuccessfulRenderExecutionReceipt(91);
        RVX::RenderExecutionReceipt& receipt =
            *report.visualContractReceipt->renderExecutionReceipt;
        receipt.schemaVersion = 10;
        receipt.ambientOcclusion.planContentHash = 0xA013ULL;
        receipt.ambientOcclusion.requested = true;
        receipt.ambientOcclusion.pipelineReady = true;
        receipt.ambientOcclusion.inputsReady = true;
        receipt.ambientOcclusion.executed = true;
        receipt.ambientOcclusion.linearDepthInputReady = true;
        receipt.ambientOcclusion.worldNormalInputReady = true;
        receipt.ambientOcclusion.velocityInputReady = true;
        receipt.ambientOcclusion.velocityProducerExecuted = true;
        receipt.ambientOcclusion.outputPublished = true;
        receipt.ambientOcclusion.outputFormat = RVX::RHIFormat::R8_UNORM;
        receipt.ambientOcclusion.horizonSearchGraphPassCount = 1;
        receipt.ambientOcclusion.bilateralDenoiseGraphPassCount = 2;
        receipt.ambientOcclusion.temporalResolveGraphPassCount = 1;
        receipt.ambientOcclusion.historyAvailableBefore = true;
        receipt.ambientOcclusion.historySampled = true;
        receipt.ambientOcclusion.motionReprojectionUsed = true;
        receipt.ambientOcclusion.viewProjectionMotionObserved = true;
        receipt.ambientOcclusion.historyCandidateProduced = true;
        receipt.ambientOcclusion.historyCommitted = true;
        receipt.ambientOcclusion.historyResetReasons =
            RVX::RenderHistoryResetReason::None;
        receipt.ambientOcclusion.aoFieldContentHash = 0xA0FULL;
        receipt.ambientOcclusion.lightingConsumerExecuted = true;
        receipt.ambientOcclusion.lightingAOFieldContentHash = 0xA0FULL;
        receipt.ambientOcclusion.velocityFieldIdentity = 0xF013ULL;
        receipt.ambientOcclusion.consumerMask = 0x7u;
        receipt.ambientOcclusion.probeRequested = true;
        receipt.ambientOcclusion.probeReady = true;
        receipt.ambientOcclusion.probeSampleCount = 16;
        receipt.ambientOcclusion.probeOccludedSampleCount = 6;
        receipt.ambientOcclusion.probeMinVisibility = 0.1f;
        receipt.ambientOcclusion.probeMeanVisibility = 0.58f;
        receipt.ambientOcclusion.probeMaxVisibility = 0.95f;

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();
        EXPECT_NE(json.find("\"schemaVersion\": 10"),
                  std::string::npos);
        EXPECT_NE(json.find("\"ambientOcclusion\": {\"planContentHash\": 40979"),
                  std::string::npos);
        EXPECT_NE(json.find("\"outputFormat\": \"r8-unorm\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"bilateralDenoiseGraphPassCount\": 2"),
                  std::string::npos);
        EXPECT_NE(json.find("\"lightingConsumerExecuted\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"velocityInputReady\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"velocityProducerExecuted\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"motionReprojectionUsed\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"viewProjectionMotionObserved\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"velocityFieldIdentity\": 61459"),
                  std::string::npos);
        EXPECT_NE(json.find("\"consumerMask\": 7"),
                  std::string::npos);
        EXPECT_NE(json.find("\"probeMeanVisibility\": 0.58"),
                  std::string::npos);
        EXPECT_NE(json.find("\"contractCompletedWithoutGraphWork\": false"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         SchemaElevenRenderReceiptSerializesToonExecutionPayloads)
    {
        RVX::SampleReport report;
        report.schemaVersion = RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        report.visualContractReceipt.emplace();
        report.visualContractReceipt->renderExecutionReceipt =
            MakeSuccessfulToonRenderExecutionReceipt(91);

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();
        EXPECT_NE(json.find("\"schemaVersion\": 11"), std::string::npos);
        EXPECT_NE(json.find("\"toonLighting\": {"), std::string::npos);
        EXPECT_NE(json.find("\"programFamilyHash\": "), std::string::npos);
        EXPECT_NE(json.find("\"toonOutline\": {"), std::string::npos);
        EXPECT_NE(json.find("\"qualificationRequested\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"qualificationReady\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"renderWidth\": 640"), std::string::npos);
        EXPECT_NE(json.find("\"renderHeight\": 360"), std::string::npos);
    }

    TEST(SampleCLIValidation,
         SchemaThirteenRenderReceiptSerializesHybridRayTracingExecutionPayload)
    {
        RVX::SampleReport report;
        report.schemaVersion = RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        report.visualContractReceipt.emplace();
        report.visualContractReceipt->renderExecutionReceipt =
            MakeSuccessfulHybridRayTracingReceipt(91);

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();
        EXPECT_NE(json.find("\"schemaVersion\": 13"), std::string::npos);
        EXPECT_NE(json.find("\"hybridRayTracing\": {"),
                  std::string::npos);
        EXPECT_NE(json.find("\"planIdentityHash\": "),
                  std::string::npos);
        EXPECT_NE(json.find("\"scenePreparationGeneration\": 7"),
                  std::string::npos);
        EXPECT_NE(json.find("\"sceneStructuralHash\": "),
                  std::string::npos);
        EXPECT_NE(json.find("\"shadowRoute\": \"ray-traced\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"reflectionRoute\": \"ray-traced\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"spatialDenoiseRecorded\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"temporalResolveRecorded\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"compositeUsedDenoisedSource\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"submissionAccepted\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"presentationQualified\": true"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         RenderExecutionReceiptIsFailClosedInV21AndV20RemainsLegacy)
    {
        RVX::SampleReport current;
        current.schemaVersion = RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        std::ostringstream currentStream;
        RVX::WriteSampleReportJson(currentStream, current);
        EXPECT_NE(currentStream.str().find(
                      "\"visualContractReceipt\": null"),
                  std::string::npos);

        RVX::SampleReport schema20;
        schema20.schemaVersion =
            RVX::RVX_SAMPLE_REPORT_PRE_RENDER_EXECUTION_RECEIPT_SCHEMA_VERSION;
        schema20.visualContractReceipt.emplace();
        schema20.visualContractReceipt->renderExecutionReceipt =
            MakeSuccessfulRenderExecutionReceipt();
        std::ostringstream schema20Stream;
        RVX::WriteSampleReportJson(schema20Stream, schema20);
        EXPECT_NE(schema20Stream.str().find("\"visualContractReceipt\": {"),
                  std::string::npos);
        EXPECT_EQ(schema20Stream.str().find("\"renderExecutionReceipt\""),
                  std::string::npos);

        RVX::SampleReport legacy;
        legacy.schemaVersion = 19;
        legacy.visualContractReceipt.emplace();
        std::ostringstream legacyStream;
        RVX::WriteSampleReportJson(legacyStream, legacy);
        EXPECT_EQ(legacyStream.str().find("\"visualContractReceipt\""),
                  std::string::npos);

        RVX::SampleReport unavailable;
        unavailable.visualContractReceipt.emplace();
        std::ostringstream unavailableStream;
        RVX::WriteSampleReportJson(unavailableStream, unavailable);
        EXPECT_NE(unavailableStream.str().find(
                      "\"observedPipeline\": \"unavailable\""),
                  std::string::npos);
        EXPECT_NE(unavailableStream.str().find(
                      "\"renderExecutionReceipt\": null"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation, WorkloadScaleMappingIsDeterministic)
    {
        struct ExpectedProfile
        {
            RVX::SampleWorkloadScale scale;
            RVX::uint32 objectCount;
            RVX::uint32 dirtyObjectCount;
            RVX::uint32 churnObjectCount;
            RVX::uint32 gpuCullingCapacity;
            const char* name;
        };
        constexpr ExpectedProfile expected[] = {
            {RVX::SampleWorkloadScale::PullRequest, 1000u, 10u, 100u, 2048u,
             "pr"},
            {RVX::SampleWorkloadScale::Nightly, 10000u, 100u, 1000u, 16384u,
             "nightly"},
            {RVX::SampleWorkloadScale::Qualification,
             100000u,
             1000u,
             10000u,
             131072u,
             "qualification"},
        };

        for (const ExpectedProfile& item : expected)
        {
            const RVX::SampleWorkloadProfile profile =
                RVX::BuildSampleWorkloadProfile(item.scale);
            EXPECT_EQ(profile.scale, item.scale);
            EXPECT_EQ(profile.objectCount, item.objectCount);
            EXPECT_EQ(profile.dirtyObjectCount, item.dirtyObjectCount);
            EXPECT_EQ(profile.churnObjectCount, item.churnObjectCount);
            EXPECT_EQ(profile.gpuCullingCapacity, item.gpuCullingCapacity);
            EXPECT_STREQ(RVX::GetSampleWorkloadScaleName(item.scale),
                         item.name);
        }
    }

    TEST(SampleCLIValidation, ParsesWorkloadScale)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--sample",
            "gpu-driven",
            "--workload-scale",
            "nightly",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;
        EXPECT_EQ(options.workloadScale, RVX::SampleWorkloadScale::Nightly);
        EXPECT_TRUE(options.workloadScaleExplicit);
    }

    TEST(SampleCLIValidation, ShowcaseProfileDefaultsAndLegacyQualityRemainIndependent)
    {
        const char* args[]{"RenderVerseSamples", "--sample", "authored-living-room",
                           "--backend", "vulkan", "--showcase-profile", "cinematic",
                           "--quality", "ultra", "--showcase-tour"};
        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(static_cast<int>(std::size(args)), args,
                                             options, &error)) << error;
        EXPECT_EQ(options.showcaseProfile, RVX::SampleShowcaseProfile::Cinematic);
        EXPECT_EQ(options.pipelineRecipe, RVX::SamplePipelineRecipe::DeferredQuality);
        EXPECT_EQ(options.qualityTier, RVX::SampleQualityTier::Ultra);
        EXPECT_TRUE(options.showcaseTour);
        EXPECT_TRUE(options.roomGI);
        EXPECT_TRUE(options.roomGISsr);
        EXPECT_EQ(options.roomExposureEV100, 1.0f);
        EXPECT_EQ(options.roomGISeed, 2603u);
    }

    TEST(SampleCLIValidation, DeformingSamplesKeepRequiredObjectBindingsWhenAutoIsTheDefault)
    {
        RVX::SampleRunnerCLIOptions options;
        RVX::SampleInfo info;
        EXPECT_EQ(options.ResolveInstancingMode(info), RVX::RenderInstancingMode::Auto);
        info.requiresPerObjectBindings = true;
        EXPECT_EQ(options.ResolveInstancingMode(info), RVX::RenderInstancingMode::Disabled);
        options.instancingMode = RVX::RenderInstancingMode::Disabled;
        info.requiresPerObjectBindings = false;
        EXPECT_EQ(options.ResolveInstancingMode(info), RVX::RenderInstancingMode::Disabled);
    }

    TEST(SampleCLIValidation, DeferredDirectInstancingIsAnExplicitShowcaseExperiment)
    {
        const auto parse = [](std::initializer_list<const char*> extra, RVX::SampleRunnerCLIOptions& result)
        {
            std::vector<const char*> args{"samples", "--backend", "dx12", "--sample", "bistro-showcase",
                "--showcase-profile", "realtime", "--view", "hero"};
            args.insert(args.end(), extra.begin(), extra.end());
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), result, nullptr);
        };
        RVX::SampleRunnerCLIOptions control;
        ASSERT_TRUE(parse({"--render-path", "direct"}, control));
        EXPECT_FALSE(control.deferredDirectInstancing);
        RVX::SampleRunnerCLIOptions optIn;
        ASSERT_TRUE(parse({"--render-path", "direct", "--deferred-instancing"}, optIn));
        EXPECT_TRUE(optIn.deferredDirectInstancing);
        const auto reject = [&](std::initializer_list<const char*> extra)
        {
            RVX::SampleRunnerCLIOptions options;
            EXPECT_FALSE(parse(extra, options));
        };
        reject({"--deferred-instancing"});
        reject({"--deferred-instancing", "--render-path", "auto"});
        reject({"--deferred-instancing", "--render-path", "gpu-driven"});
        reject({"--deferred-instancing", "--render-path", "direct", "--pipeline", "forward-plus"});
        reject({"--deferred-instancing", "--render-path", "direct", "--instancing", "disabled"});
        reject({"--deferred-instancing", "--render-path", "direct", "--deferred-instancing"});
    }

    TEST(SampleCLIValidation, RoomLightPairKeepsLegacyProbeSeparateAndRequiresAStableCapture)
    {
        using Args = std::vector<const char*>;
        const Args recipe{
            "samples", "--sample", "authored-living-room", "--backend", "vulkan",
            "--runtime-only-composition", "--cooked-shader-root", "Shaders",
            "--pipeline", "deferred", "--render-path", "direct", "--quality", "high", "--view", "hero",
            "--smoke", "--frames", "120", "--capture-tick", "120", "--fixed-delta", "0.0166666666666667",
            "--wait-ready", "--width", "2560", "--height", "1440", "--screenshot", "raw.ppm",
            "--report", "raw.json", "--diagnostics", "--validation", "--showcase-profile", "cinematic",
            "--exposure-qualification-probe", "--room-gi", "--room-gi-seed", "2603",
            "--room-gi-view", "raw", "--room-exposure-ev100", "1", "--room-gi-lights", "both"};
        const auto parse = [](const Args& args)
        {
            RVX::SampleRunnerCLIOptions options;
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, nullptr);
        };
        for (const char* mode : {"off", "red", "blue", "both", "moved", "jump", "sweep", "settle"})
        {
            auto args = recipe;
            args.back() = mode;
            EXPECT_TRUE(parse(args)) << mode;
        }
        for (const auto& extra : {Args{"--room-gi-lights", "red"}, Args{"--room-gi-point", "20"},
                                  Args{"--room-gi-view", "raw"}, Args{"--room-gi-ssr"}})
        {
            auto args = recipe;
            args.insert(args.end(), extra.begin(), extra.end());
            EXPECT_FALSE(parse(args));
        }
        for (const auto& [key, value] :
             std::vector<std::pair<std::string_view, const char*>>{{"--room-gi-lights", "invalid"},
                                                                   {"--room-gi-view", "beauty"},
                                                                   {"--pipeline", "forward-plus"},
                                                                   {"--width", "1920"},
                                                                   {"--room-exposure-ev100", "2"},
                                                                   {"--sample", "bistro-showcase"},
                                                                   {"--render-path", "gpu-driven"}})
        {
            auto args = recipe;
            const auto it = std::find(args.begin(), args.end(), key);
            ASSERT_NE(it, args.end());
            *std::next(it) = value;
            EXPECT_FALSE(parse(args)) << key;
        }

        RVX::SampleRunnerCLIOptions ordinary;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(static_cast<int>(recipe.size()), recipe.data(), ordinary, nullptr));
        EXPECT_FALSE(ordinary.roomGILayers);

        auto layered = recipe;
        layered.emplace_back("--room-gi-layers");
        const auto view = std::find(layered.begin(), layered.end(), std::string_view("--room-gi-view"));
        ASSERT_NE(view, layered.end());
        auto& viewValue = *std::next(view);
        EXPECT_FALSE(parse(layered));
        viewValue = "spatial";
        EXPECT_FALSE(parse(layered));
        viewValue = "history";
        for (const char* mode : {"off", "red", "blue", "both", "moved", "jump", "sweep", "settle"})
        {
            layered[layered.size() - 2] = mode;
            RVX::SampleRunnerCLIOptions options;
            ASSERT_TRUE(RVX::ParseSampleRunnerCLI(static_cast<int>(layered.size()), layered.data(), options, nullptr))
                << mode;
            EXPECT_TRUE(options.roomGILayers);
            ASSERT_TRUE(options.roomGILights);
            EXPECT_EQ(*options.roomGILights, mode);
        }
        viewValue = "beauty";
        EXPECT_TRUE(parse(layered));
        for (const char* mode : {"off", "red", "blue", "both", "moved", "jump", "sweep", "settle"})
        {
            for (const char* backend : {"dx12", "vulkan"})
            {
                auto capture = layered;
                capture[capture.size()-2] = mode;
                const auto selected = std::find(capture.begin(), capture.end(), std::string_view("--backend"));
                ASSERT_NE(selected, capture.end());
                *std::next(selected) = backend;
                capture.emplace_back("--room-gi-ssr");
                RVX::SampleRunnerCLIOptions options;
                ASSERT_TRUE(RVX::ParseSampleRunnerCLI(static_cast<int>(capture.size()), capture.data(), options, nullptr))
                    << mode << '/' << backend;
                EXPECT_TRUE(options.roomGILayers && options.roomGISsr);
                EXPECT_EQ(options.roomGIView, RVX::RenderDiffuseGIDiagnosticView::Beauty);
                const auto diagnostic = std::find(capture.begin(), capture.end(), std::string_view("--room-gi-view"));
                ASSERT_NE(diagnostic, capture.end());
                *std::next(diagnostic) = "history";
                EXPECT_FALSE(parse(capture));
            }
        }
        for (const auto& extra : {Args{"--room-gi-layers"}, Args{"--room-gi-point", "20"},
                                  Args{"--deterministic-orbit"}, Args{"--room-global-ibl"}})
        {
            auto args = layered;
            args.insert(args.end(), extra.begin(), extra.end());
            EXPECT_FALSE(parse(args));
        }
        const auto lights = std::find(layered.begin(), layered.end(), std::string_view("--room-gi-lights"));
        ASSERT_NE(lights, layered.end());
        layered.erase(lights, std::next(lights, 2));
        EXPECT_FALSE(parse(layered));
    }

    TEST(SampleCLIValidation, RoomLightHistoryBenchmarkExcludesCaptureAndMotion)
    {
        using Args = std::vector<const char*>;
        const Args recipe{
            "samples", "--sample", "authored-living-room", "--backend", "vulkan",
            "--runtime-only-composition", "--cooked-shader-root", "Shaders",
            "--pipeline", "deferred", "--render-path", "direct", "--quality", "high", "--view", "hero",
            "--smoke", "--frames", "180", "--fixed-delta", "0.0166666666666667", "--wait-ready",
            "--width", "2560", "--height", "1440", "--no-validation", "--report", "sample.json",
            "--assessment-profile", "benchmark", "--assessment-report", "assessment.json",
            "--benchmark-frame-series", "frames.json", "--showcase-profile", "cinematic",
            "--room-gi", "--room-gi-view", "history", "--room-exposure-ev100", "1", "--room-gi-seed", "2603",
            "--room-gi-lights", "both"};
        const auto parse = [](const Args& args)
        {
            RVX::SampleRunnerCLIOptions options;
            std::string error;
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, &error);
        };
        for (const bool layered : {false, true})
        {
            auto accepted = recipe;
            if (layered)
                accepted.push_back("--room-gi-layers");
            EXPECT_TRUE(parse(accepted));
            for (const char* value : {"1", "2", "4"})
            {
                auto budget = accepted;
                budget.insert(budget.end(), {"--room-gi-samples", value});
                EXPECT_EQ(parse(budget), layered);
                budget.insert(budget.end(), {"--room-gi-samples", value});
                EXPECT_FALSE(parse(budget));
            }
            for (const char* value : {"0", "3", "8", "1.5", "foo"})
            {
                auto rejected = accepted;
                rejected.insert(rejected.end(), {"--room-gi-samples", value});
                EXPECT_FALSE(parse(rejected));
            }
            for (const auto& flags : {Args{"--validation"}, Args{"--exposure-qualification-probe"},
                                     Args{"--screenshot", "image.ppm"}, Args{"--capture-tick", "120"}})
            {
                auto rejected = accepted;
                rejected.insert(rejected.end(), flags.begin(), flags.end());
                EXPECT_FALSE(parse(rejected));
            }
            auto moving = accepted;
            moving[recipe.size()-1] = "sweep";
            EXPECT_FALSE(parse(moving));
        }
    }

    TEST(SampleCLIValidation, InternalMixedWorldCannotBeActivatedByAGalleryProfile)
    {
        using namespace RVX;
        auto parse = [](const char* name, bool optIn, const char* width, bool tour, bool paged,
                        bool surfaces, const char* count, bool expected)
        {
            std::vector<const char*> args{
                "RenderVerseSamplesCooked", "--backend", "dx12", "--sample", name, "--quality", "high",
                "--pipeline", "deferred", "--render-path", "direct", "--showcase-profile", "realtime",
                "--view", "hero", "--scene-gi", "diffuse", "--scene-gi-samples", "1",
                "--width", width, "--height", "1440", "--report", "joint/frame.json",
                "--cooked-shader-root", "Shaders", "--catalog", "Assets/catalog.json",
                "--asset-root", "Assets", "--runtime-only-composition", "--smoke", "--frames", "120",
                "--capture-tick", "120", "--wait-ready", "--diagnostics", "--validation", "--screenshot",
                "joint/frame.ppm", "--render-budget-mib", "4096", "--capture-window", count};
            if (optIn) args.push_back("--internal-mixed-world");
            if (tour) args.push_back("--showcase-tour");
            if (paged) args.insert(args.end(), {"--virtual-geometry", "Geometry/descriptor.json"});
            if (surfaces) args.push_back("--geometry-surfaces");
            SampleRunnerCLIOptions opts;
            std::string message;
            const bool ok = ParseSampleRunnerCLI(static_cast<int>(args.size()),args.data(),opts,&message);
            EXPECT_EQ(ok,expected) << message;
            if (ok) EXPECT_EQ(opts.internalMixedWorld,optIn);
        };
        for (bool paged : {false, true})
        {
            parse("bistro-showcase", true, "2560", true, paged, true, "16", true);
            parse("bistro-showcase", false, "2560", true, paged, true, "16", true);
            parse("bistro-showcase", true, "2560", false, paged, true, "16", false);
            parse("bistro-showcase", true, "2560", true, paged, false, "16", false);
            parse("bistro-showcase", true, "2560", true, paged, true, "8", false);
            parse("bistro-showcase", true, "1920", true, paged, true, "16", false);
            parse("roadside-station", true, "2560", true, paged, true, "16", false);
        }
    }

    TEST(SampleCLIValidation, MediumStudyRequiresTheReferenceCaptureAndActualLights)
    {
        using namespace RVX;
        const auto check = [](const char* name, const char* selection, const char* display, bool expected,
                              std::vector<const char*> extra = {})
        {
            std::vector<const char*> args{
                "RenderVerseSamplesCooked", "--backend", "dx12", "--sample", name, "--quality", "high",
                "--pipeline", "deferred", "--render-path", "direct", "--showcase-profile", "realtime",
                "--view", "hero", "--scene-gi", "diffuse", "--width", "2560", "--height", "1440",
                "--report", "medium/shot.json", "--cooked-shader-root", "Shaders",
                "--catalog", "Assets/catalog.json", "--asset-root", "Assets", "--runtime-only-composition",
                "--smoke", "--frames", "120", "--capture-tick", "120", "--wait-ready", "--diagnostics",
                "--validation", "--screenshot", "medium/shot.ppm", "--medium-study", selection};
            if (display)
            {
                args.push_back("--display-study");
                args.push_back(display);
            }
            args.insert(args.end(), extra.begin(), extra.end());
            SampleRunnerCLIOptions options;
            std::string diagnostic;
            const bool ok = ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, &diagnostic);
            EXPECT_EQ(ok, expected) << name << " " << selection << " " << diagnostic;
            if (ok)
                EXPECT_EQ(options.mediumStudy, selection);
        };
        for (const auto* name : {"authored-living-room", "roadside-station", "rainfall-gorge", "bistro-showcase"})
        {
            check(name, "off", "reference", true);
            check(name, "unshadowed", "reference", true);
            check(name, "off", "reference", false, {"--medium-study", "off"});
            check(name, "off", "reference", false, {"--capture-window", "2"});
            check(name, "off", "physical", false);
            check(name, "off", nullptr, false);
            check(name, "spot", "reference", false);
        }
        for (const auto* mode : {"both", "sun", "local"})
        {
            check("authored-living-room", mode, "reference", false);
            check("bistro-showcase", mode, "reference", true);
            check("roadside-station", mode, "reference", true);
        }
        check("rainfall-gorge", "sun", "reference", true);
        check("rainfall-gorge", "local", "reference", false);
        check("rainfall-gorge", "both", "reference", false);
    }

    TEST(SampleCLIValidation, DisplayStudyRejectsUnauditedAndMixedModes)
    {
        using namespace RVX;
        const auto check = [](const char* name, const char* mode, std::vector<const char*> extra, bool expected)
        {
            std::vector<const char*> args{
                "RenderVerseSamplesCooked", "--backend", "vulkan", "--sample", name, "--quality", "high",
                "--pipeline", "deferred", "--render-path", "direct", "--showcase-profile", "realtime",
                "--view", "hero", "--scene-gi", "diffuse", "--width", "2560", "--height", "1440",
                "--report", "display/shot.json", "--cooked-shader-root", "Shaders",
                "--catalog", "Assets/catalog.json", "--asset-root", "Assets",
                "--runtime-only-composition", "--smoke", "--frames", "120", "--capture-tick", "120",
                "--wait-ready", "--diagnostics", "--validation", "--screenshot", "display/shot.ppm",
                "--display-study", mode};
            args.insert(args.end(), extra.begin(), extra.end());
            SampleRunnerCLIOptions options;
            std::string diagnostic;
            const bool ok = ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, &diagnostic);
            EXPECT_EQ(ok, expected) << diagnostic;
            if (ok)
                EXPECT_EQ(options.displayStudy, mode);
        };
        for (const auto* name : {"authored-living-room", "roadside-station", "rainfall-gorge", "bistro-showcase"})
        {
            for (const auto* mode : {"reference", "physical", "white", "local", "auto", "neutral"})
                check(name, mode, {}, true);
            check(name, "local", {"--capture-window", "2"}, false);
            check(name, "white", {"--display-study", "physical"}, false);
            check(name, "auto", {"--render-budget-mib", "4096"}, false);
            check(name, "none", {}, false);
        }
    }

    TEST(SampleCLIValidation, LocalShadowStudiesRequireDiagnosticIsolation)
    {
        using namespace RVX;
        const auto parse = [](const char* name, const char* mode, bool budget, bool repeat, bool good)
        {
            std::vector<const char*> args{
                "RenderVerseSamplesCooked", "--backend", "dx12", "--sample", name,
                "--quality", "high", "--pipeline", "deferred", "--render-path", "direct",
                "--showcase-profile", "realtime", "--view", "hero", "--scene-gi", "diffuse",
                "--width", "2560", "--height", "1440", "--report", "study/sample.json",
                "--cooked-shader-root", "Shaders", "--catalog", "Assets/catalog.json",
                "--asset-root", "Assets", "--runtime-only-composition",
                "--smoke", "--frames", "120", "--capture-tick", "120", "--wait-ready",
                "--diagnostics", "--validation", "--screenshot", "study/shot.ppm", "--capture-window", "3"};
            if (budget)
                args.insert(args.end(), {"--render-budget-mib", "4096"});
            if (mode)
                args.insert(args.end(), {"--local-shadow-study", mode});
            if (repeat)
                args.insert(args.end(), {"--local-shadow-study", "demand"});
            SampleRunnerCLIOptions options;
            std::string diagnostic;
            const bool result = ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, &diagnostic);
            EXPECT_EQ(good, result) << diagnostic;
            if (result)
                EXPECT_EQ(options.localShadowStudy != RenderLocalShadowStudy::Disabled, mode != nullptr);
        };
        for (const auto* name : {"authored-living-room", "roadside-station", "bistro-showcase", "rainfall-gorge"})
        {
            parse(name, nullptr, false, false, true);
            for (const auto* mode : {"full", "demand", "cache"})
                parse(name, mode, true, false, true);
            parse(name, "cache", true, true, false);
            parse(name, "cache", false, false, false);
            parse(name, "invalid", true, false, false);
        }
    }

    TEST(SampleCLIValidation, VirtualGeometryNeedsAnExplicitCookedDirectShowcase)
    {
        using namespace RVX;
        const auto attempt = [](const char* scene, const char* backend, const char* path,
                                bool cooked, bool budget, std::vector<const char*> extra, bool expect)
        {
            std::vector<const char*> args{
                "RenderVerseSamplesCooked", "--backend", backend,
                "--sample", scene, "--quality", "high", "--pipeline", "deferred",
                "--render-path", path, "--showcase-profile", "realtime", "--view", "hero",
                "--width", "2560", "--height", "1440", "--report", "page/report.json",
                "--cooked-shader-root", "Shader root", "--catalog", "Assets/catalog.json",
                "--asset-root", "Assets", "--virtual-geometry", "Geometry/descriptor.json"};
            if (cooked)
                args.push_back("--runtime-only-composition");
            if (budget)
                args.insert(args.end(), {"--render-budget-mib", "4096"});
            args.insert(args.end(), extra.begin(), extra.end());
            SampleRunnerCLIOptions options;
            std::string error;
            const bool valid = ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, &error);
            EXPECT_EQ(expect, valid) << error;
            if (expect && valid)
            {
                EXPECT_EQ(options.virtualGeometryDescriptor.generic_string(), "Geometry/descriptor.json");
                EXPECT_EQ(options.renderBudgetMiB, 4096u);
                EXPECT_EQ(options.renderPath, SampleRenderPath::Direct);
                EXPECT_FALSE(options.deferredDirectInstancing);
            }
            else
                EXPECT_FALSE(error.empty());
        };
        for (const auto* scene : {"rainfall-gorge", "bistro-showcase"})
        for (const auto* api : {"dx12", "vulkan"})
        {
            attempt(scene, api, "direct", true, true, {}, true);
            attempt(scene, api, "direct", true, true, {"--scene-gi", "diffuse"}, true);
            attempt(scene, api, "direct", true, false, {}, false);
            attempt(scene, api, "direct", false, true, {}, false);
            attempt(scene, api, "auto", true, true, {}, false);
            attempt(scene, api, "gpu-driven", true, true, {}, false);
            attempt(scene, api, "direct", true, true, {"--deferred-instancing"}, false);
            attempt(scene, api, "direct", true, true, {"--virtual-geometry", "other.json"}, false);
        }
        attempt("roadside-station", "dx12", "direct", true, true, {}, false);
        attempt("authored-living-room", "vulkan", "direct", true, true, {}, false);
    }

    TEST(SampleCLIValidation, VirtualGeometrySurfaceCaptureRequiresAnExplicitValidatedScreenshot)
    {
        using namespace RVX;
        for (const auto* api : {"dx12", "vulkan"})
        for (bool paged : {false, true})
        {
            std::vector<const char*> args{
                "RenderVerseSamplesCooked", "--backend", api, "--sample", "rainfall-gorge",
                "--quality", "high", "--pipeline", "deferred", "--render-path", "direct",
                "--showcase-profile", "realtime", "--view", "hero", "--scene-gi", "diffuse",
                "--width", "2560", "--height", "1440", "--report", "joint/sample.json",
                "--cooked-shader-root", "Shaders", "--catalog", "Assets/catalog.json",
                "--asset-root", "Assets", "--runtime-only-composition", "--render-budget-mib", "4096",
                "--smoke", "--frames", "120", "--capture-tick", "120", "--wait-ready",
                "--geometry-surfaces", "--diagnostics", "--validation"};
            if (paged)
                args.insert(args.end(), {"--virtual-geometry", "Geometry/descriptor.json"});
            const auto parse = [&](bool expected)
            {
                SampleRunnerCLIOptions opts;
                std::string message;
                const bool valid = ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), opts, &message);
                EXPECT_EQ(expected, valid) << message;
                if (valid)
                    EXPECT_TRUE(opts.captureGeometrySurfaces);
            };
            parse(false);
            args.insert(args.end(), {"--screenshot", "joint/shot.ppm", "--capture-window", "3"});
            parse(true);
            args.push_back("--geometry-surfaces");
            parse(false);
        }
    }

    TEST(SampleCLIValidation, VirtualGeometryReportsSourceOrderWithoutManufacturingExecutedCount)
    {
        RVX::SampleReport report;
        auto& d = report.renderDiagnostics;
        std::ostringstream absent;
        RVX::WriteSampleReportJson(absent, report);
        EXPECT_EQ(absent.str().find("recordedOpaqueSourceOrderHash"), std::string::npos);

        d.recordedOpaqueSourceOrderHash = 15000000000000000001ull;
        d.recordedCookedOrderPackets = 2113;
        d.virtualGeometryRequested = true;
        d.virtualGeometryBatchCount = 1;
        d.virtualGeometryCommandCount = 463;
        d.gpuDrivenOpaqueDirectDrawCount = 2112;
        std::ostringstream measured;
        RVX::WriteSampleReportJson(measured, report);
        const auto body = measured.str();
        EXPECT_NE(body.find("\"recordedOpaqueSourceOrderHash\": 15000000000000000001"),
                  std::string::npos);
        EXPECT_NE(body.find("\"recordedCookedOrderPackets\": 2113"), std::string::npos);
        EXPECT_NE(body.find("\"opaqueExecutedDrawCountAvailable\": false"), std::string::npos);
        EXPECT_NE(body.find("\"gpuDrivenOpaqueDirectDrawCount\": 2112"), std::string::npos);
        EXPECT_FALSE(d.opaqueExecutedDrawCountAvailable);
    }

    TEST(SampleCLIValidation, VirtualGeometryDoesNotQualifyAsPureDirectOrReplaceVisibleDraws)
    {
        using namespace RVX;
        SampleRenderDiagnostics d;
        d.renderPolicyRequestAvailable = d.renderPolicyPlanAvailable = d.renderPolicyReportAvailable = true;
        d.renderPolicyRequestFrameSequence = d.renderPolicyPlanFrameSequence = 13;
        d.renderPolicyReportFrameSequence = d.completedPresentedFrameSequence = 13;
        d.renderPolicyRequestedMode = "ForceDisabled";
        d.renderPolicyExecutionStatus = "Completed";
        d.renderPolicySelectedTier = d.renderPolicyExecutedTier = "Direct";
        d.gpuDrivenOpaqueDirectDrawCount = 7;
        d.opaqueExecutionCompleted = true;
        const auto ready = [&] { return IsSampleShowcaseSubmissionReady(SampleRenderPath::Direct, d); };
        EXPECT_FALSE(ready());
        d.virtualGeometryBatchCount = 1;
        d.virtualGeometryCommandCount = 600;
        EXPECT_FALSE(ready());
        d.virtualGeometryRequested = true;
        EXPECT_TRUE(ready());
        EXPECT_FALSE(IsSampleRenderPathExecutionQualified(SampleRenderPath::Direct, d));
        EXPECT_FALSE(d.virtualGeometry.has_value());
        d.opaqueExecutedDrawCountAvailable = true;
        d.opaqueExecutedDrawCount = 607;
        EXPECT_FALSE(ready());
        d.opaqueExecutedDrawCountAvailable = false;
        d.opaqueExecutedDrawCount = 0;
        d.virtualGeometryCommandCount = 0;
        EXPECT_FALSE(ready());
        d.virtualGeometryCommandCount = 600;
        ++d.renderPolicyReportFrameSequence;
        EXPECT_FALSE(ready());
        --d.renderPolicyReportFrameSequence;
        d.gpuDrivenOpaqueIndirectSubmitted = true;
        EXPECT_FALSE(ready());
        d.gpuDrivenOpaqueIndirectSubmitted = false;
        d.virtualGeometryBatchCount = d.virtualGeometryCommandCount = 0;
        d.opaqueExecutedDrawCountAvailable = true;
        d.opaqueExecutedDrawCount = 7;
        EXPECT_TRUE(ready());
    }

    TEST(SampleCLIValidation, SceneGIGalleryProfilesKeepLiveSessionsUnbounded)
    {
        using namespace RVX;
        for (const auto* scene : {"authored-living-room", "roadside-station",
                                  "rainfall-gorge", "bistro-showcase"})
        for (const auto* api : {"dx12", "vulkan"})
        for (bool cinematic : {false, true})
        for (bool tour : {false, true})
        {
            SCOPED_TRACE(std::string(scene) + " " + api + (cinematic ? " lit" : " diffuse") +
                         (tour ? " tour" : " hero"));
            std::vector<const char*> args{
                "RenderVerseSamplesCooked", "--backend", api,
                "--pipeline", "deferred", "--quality", "high", "--render-path", "direct",
                "--width", "2560", "--height", "1440", "--report", "gallery output/sample.json",
                "--cooked-shader-root", "gallery shaders",
                "--showcase-profile", cinematic ? "cinematic" : "realtime"};
            if (tour)
                args.push_back("--showcase-tour");
            else
                args.insert(args.end(), {"--view", "hero"});
            args.insert(args.end(), {"--scene-gi", cinematic ? "lit" : "diffuse",
                                     "--scene-gi-samples", cinematic ? "2" : "1"});

            // CookedMain consumes --sample, supplies the packaged catalog
            // and adds a default Hero view when the gallery selected a tour.
            args.insert(args.end(), {"--sample", scene});
            if (tour)
                args.insert(args.end(), {"--view", "hero"});
            args.insert(args.end(), {"--catalog", "gallery assets/catalog.json",
                                     "--asset-root", "gallery assets", "--runtime-only-composition"});
            SampleRunnerCLIOptions options;
            std::string error;
            const bool parsed = ParseSampleRunnerCLI(
                static_cast<int>(args.size()), args.data(), options, &error);
            if (tour && std::string_view(scene) == "rainfall-gorge")
            {
                EXPECT_FALSE(parsed);
                continue;
            }
            ASSERT_TRUE(parsed) << error;
            EXPECT_EQ(options.sampleId, scene);
            EXPECT_EQ(options.common.backend, std::string_view(api) == "dx12"
                ? RHIBackendType::DX12 : RHIBackendType::Vulkan);
            EXPECT_EQ(options.pipelineRecipe, SamplePipelineRecipe::DeferredQuality);
            EXPECT_EQ(options.qualityTier, SampleQualityTier::High);
            EXPECT_EQ(options.renderPath, SampleRenderPath::Direct);
            EXPECT_EQ(options.showcaseProfile, cinematic
                ? SampleShowcaseProfile::Cinematic : SampleShowcaseProfile::Realtime);
            EXPECT_EQ(options.sceneGI, cinematic ? "lit" : "diffuse");
            EXPECT_EQ(options.sceneGISamples, cinematic ? 2u : 1u);
            EXPECT_EQ(options.sceneGISampling.Flags(), 0u);
            EXPECT_EQ(options.common.frames, 0u);
            EXPECT_TRUE(options.runtimeOnlyComposition);
            EXPECT_EQ(options.viewBookmarkId, "hero");
            EXPECT_FALSE(options.roomGI || options.roomGISsr || options.common.smoke);
            EXPECT_EQ(options.showcaseTour, tour);
            EXPECT_EQ(options.RequiresReadinessWait(), tour);
            EXPECT_FALSE(SampleRunnerTestAccess::RequiresSceneGIWindowCompletion(options));
        }
    }

    TEST(SampleCLIValidation, SceneGISelectsOnlyExplicitHighDeferredRealScenes)
    {
        using Args = std::vector<const char*>;
        const auto parse = [](const Args& args, RVX::SampleRunnerCLIOptions& options)
        {
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, nullptr);
        };
        for (const auto* sample : {"authored-living-room", "bistro-showcase", "roadside-station",
                                   "rainfall-gorge", "model-viewer"})
        {
            for (const auto* backend : {"dx12", "vulkan"})
            {
                Args args{"sample", "--sample", sample, "--pipeline", "deferred", "--quality", "high",
                          "--backend", backend, "--render-path", "direct", "--scene-gi", "diffuse"};
                if (std::string_view(sample) != "model-viewer")
                    args.insert(args.end(), {"--showcase-profile", "cinematic"});
                RVX::SampleRunnerCLIOptions options;
                ASSERT_TRUE(parse(args, options)) << sample << backend;
                EXPECT_EQ(options.sceneGI, "diffuse");
                EXPECT_EQ(options.sceneGISamples, 1U);
                EXPECT_EQ(options.common.width, 2560U);
                EXPECT_EQ(options.common.height, 1440U);
                EXPECT_EQ(options.common.frames, 0U);
                EXPECT_FALSE(options.RequiresReadinessWait());
                EXPECT_FALSE(options.roomGI || options.roomGISsr || options.roomGISeed);
                args.insert(args.end(), {"--scene-gi-samples", "8", "--wait-ready", "--smoke",
                                          "--view", "hero", "--frames", "120", "--capture-tick", "120",
                                          "--screenshot", "scene.ppm", "--capture-window", "2"});
                RVX::SampleRunnerCLIOptions capture;
                ASSERT_TRUE(parse(args, capture)) << sample << backend;
                EXPECT_EQ(capture.sceneGISamples, 8U);
                EXPECT_EQ(capture.common.frames, 120U);
                EXPECT_TRUE(capture.RequiresReadinessWait());
            }
        }
        const Args common{"sample", "--sample", "authored-living-room", "--pipeline", "deferred", "--quality", "high",
                          "--backend", "dx12", "--render-path", "gpu-driven", "--scene-gi", "lit"};
        RVX::SampleRunnerCLIOptions lit;
        ASSERT_TRUE(parse(common, lit));
        EXPECT_EQ(lit.sceneGI, "lit");
        EXPECT_EQ(lit.renderPath, RVX::SampleRenderPath::GPUDriven);
        for (const auto& extra : {Args{"--frames", "0"}, Args{"--frames", "1"}, Args{"--screenshot", "scene.ppm"}})
        {
            auto args = common;
            args.insert(args.end(), extra.begin(), extra.end());
            RVX::SampleRunnerCLIOptions options;
            ASSERT_TRUE(parse(args, options)) << extra[1];
            const bool bounded = std::string_view(extra[1]) != "0";
            EXPECT_EQ(options.common.frames > 0, bounded);
            EXPECT_EQ(options.RequiresReadinessWait(), bounded);
        }
        for (const auto& extra : {Args{"--room-gi"}, Args{"--room-gi-ssr"}, Args{"--room-gi-seed","9"},
                                  Args{"--room-gi-view","beauty"}, Args{"--room-exposure-ev100","1"},
                                  Args{"--exposure-qualification-probe"}, Args{"--scene-gi","diffuse"},
                                  Args{"--scene-gi-samples","1","--scene-gi-samples","1"}})
        {
            auto invalid = common;
            invalid.insert(invalid.end(), extra.begin(), extra.end());
            RVX::SampleRunnerCLIOptions options;
            EXPECT_FALSE(parse(invalid, options)) << extra[0];
        }
        for (const auto* value : {"0", "9", "-1", "1.5", "4294967296"})
        {
            auto invalid = common;
            invalid.insert(invalid.end(), {"--scene-gi-samples", value});
            RVX::SampleRunnerCLIOptions options;
            EXPECT_FALSE(parse(invalid, options)) << value;
        }
        for (const auto& change : {std::pair{2, "stylized-materials"}, std::pair{4, "forward-plus"},
                                   std::pair{6, "low"}, std::pair{10, "auto"}, std::pair{12, "other"}})
        {
            auto invalid = common;
            invalid[change.first] = change.second;
            RVX::SampleRunnerCLIOptions options;
            EXPECT_FALSE(parse(invalid, options)) << change.second;
        }
        RVX::SampleRunnerCLIOptions orphan;
        EXPECT_FALSE(parse({"sample", "--scene-gi-samples", "1"}, orphan));
        RVX::SampleRunnerCLIOptions benchmark;
        auto timed = common;
        timed.insert(timed.end(), {"--assessment-profile", "benchmark", "--assessment-report", "assessment.json",
                                   "--benchmark-frame-series", "frames.json", "--frames", "300", "--view", "hero",
                                   "--smoke", "--no-validation", "--showcase-profile", "realtime"});
        ASSERT_TRUE(parse(timed, benchmark));
        EXPECT_EQ(benchmark.common.frames, 300U);
        EXPECT_TRUE(benchmark.RequiresReadinessWait());
    }

    TEST(SampleCLIValidation, SceneGISamplingRequiresRealtimeDiffuseAndKeepsAuditOutOfTiming)
    {
        using Args = std::vector<const char*>;
        const Args base{"sample", "--sample", "roadside-station", "--pipeline", "deferred", "--quality", "high",
                        "--backend", "dx12", "--render-path", "direct", "--showcase-profile", "realtime"};
        const auto parse = [&](const Args& extra, RVX::SampleRunnerCLIOptions& options)
        {
            auto args = base;
            args.insert(args.end(), extra.begin(), extra.end());
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, nullptr);
        };
        const auto accept = [&](Args extra, RVX::uint32 expected)
        {
            extra.insert(extra.end(), {"--scene-gi", "diffuse"});
            RVX::SampleRunnerCLIOptions options;
            ASSERT_TRUE(parse(extra, options)) << expected;
            EXPECT_EQ(options.sceneGISampling.Flags(), expected);
            EXPECT_EQ(options.sceneGISamples, 1U);
        };
        accept({}, 0);
        accept({"--scene-gi-mask", "alpha"}, 1);
        accept({"--scene-gi-probes"}, 2);
        accept({"--scene-gi-probes", "--scene-gi-mask", "alpha", "--scene-gi-samples", "1"}, 3);
        accept({"--scene-gi-mask-audit", "--screenshot", "baseline.ppm"}, 4);
        accept({"--scene-gi-mask-audit", "--scene-gi-mask", "alpha", "--screenshot", "alpha.ppm"}, 5);
        accept({"--scene-gi-mask", "compare", "--screenshot", "compare.ppm"}, 13);
        accept({"--scene-gi-mask", "compare", "--scene-gi-probes", "--smoke", "--wait-ready",
                "--frames", "120", "--capture-tick", "120", "--capture-window", "2",
                "--screenshot", "window.ppm"}, 15);
        Args timing{"--scene-gi-mask", "alpha", "--scene-gi-probes", "--assessment-profile", "benchmark",
                    "--assessment-report", "audit.json", "--benchmark-frame-series", "frames.json",
                    "--frames", "300", "--view", "hero", "--smoke", "--no-validation"};
        accept(timing, 3);
        timing.insert(timing.end(), {"--scene-gi", "diffuse", "--scene-gi-mask-audit"});
        RVX::SampleRunnerCLIOptions timedAudit;
        EXPECT_FALSE(parse(timing, timedAudit));
        for (const auto& extra : {Args{"--scene-gi-probes"}, Args{"--scene-gi-mask", "alpha"},
                                  Args{"--scene-gi-mask-audit", "--screenshot", "orphan.ppm"},
                                  Args{"--scene-gi", "lit", "--scene-gi-probes"},
                                  Args{"--scene-gi", "diffuse", "--scene-gi-samples", "2", "--scene-gi-probes"},
                                  Args{"--scene-gi", "diffuse", "--room-gi", "--scene-gi-probes"},
                                  Args{"--scene-gi", "diffuse", "--scene-gi-mask", "other"},
                                  Args{"--scene-gi", "diffuse", "--scene-gi-mask"},
                                  Args{"--scene-gi", "diffuse", "--scene-gi-mask", "compare"},
                                  Args{"--scene-gi", "diffuse", "--scene-gi-mask-audit"},
                                  Args{"--scene-gi", "diffuse", "--scene-gi-probes", "--scene-gi-probes"},
                                  Args{"--scene-gi", "diffuse", "--scene-gi-mask", "alpha", "--scene-gi-mask", "alpha"},
                                  Args{"--scene-gi", "diffuse", "--screenshot", "a.ppm",
                                       "--scene-gi-mask-audit", "--scene-gi-mask-audit"},
                                  Args{"--scene-gi", "diffuse", "--screenshot", "a.ppm",
                                       "--scene-gi-mask", "compare", "--scene-gi-mask-audit"},
                                  Args{"--scene-gi", "diffuse", "--screenshot", "a.ppm",
                                       "--scene-gi-mask-audit", "--scene-gi-mask", "compare"}})
        {
            RVX::SampleRunnerCLIOptions options;
            EXPECT_FALSE(parse(extra, options)) << extra.back();
        }
        auto cinematic = base;
        cinematic.back() = "cinematic";
        cinematic.insert(cinematic.end(), {"--scene-gi", "diffuse", "--scene-gi-mask", "alpha"});
        RVX::SampleRunnerCLIOptions invalidProfile;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(static_cast<int>(cinematic.size()), cinematic.data(), invalidProfile, nullptr));
    }

    TEST(SampleCLIValidation, SceneGIScreenTraceAllowsTimingButVerificationRequiresIsolatedScreenshots)
    {
        using Args = std::vector<const char*>;
        const Args base{"sample", "--sample", "roadside-station", "--pipeline", "deferred", "--quality", "high",
                        "--backend", "dx12", "--render-path", "direct", "--showcase-profile", "realtime",
                        "--scene-gi", "diffuse", "--scene-gi-samples", "1"};
        const auto parse = [](const Args& args, RVX::SampleRunnerCLIOptions& options, std::string& error)
        {
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, &error);
        };
        const auto accept = [&](Args extra, RVX::uint32 flags)
        {
            auto args = base;
            args.insert(args.end(), extra.begin(), extra.end());
            RVX::SampleRunnerCLIOptions options;
            std::string error;
            ASSERT_TRUE(parse(args, options, error)) << error;
            EXPECT_EQ(options.sceneGISampling.Flags(), flags);
        };
        accept({"--scene-gi-screen", "trace"}, 16);
        accept({"--scene-gi-screen", "trace", "--frames", "8", "--scene-gi-mask", "alpha"}, 17);
        accept({"--scene-gi-screen", "trace", "--scene-gi-probes", "--screenshot", "a.ppm"}, 18);
        accept({"--scene-gi-screen", "verify", "--screenshot", "a.ppm"}, 48);
        accept({"--scene-gi-screen", "verify", "--scene-gi-mask", "alpha", "--screenshot", "a.ppm"}, 49);
        accept({"--scene-gi-screen", "verify", "--scene-gi-probes", "--screenshot", "a.ppm"}, 50);
        accept({"--scene-gi-probes", "--scene-gi-mask", "alpha", "--scene-gi-screen", "verify",
                "--screenshot", "a.ppm", "--capture-window", "2", "--frames", "120",
                "--capture-tick", "120", "--smoke", "--wait-ready"}, 51);
        accept({"--scene-gi-screen", "trace", "--scene-gi-probes", "--scene-gi-mask", "alpha",
                "--assessment-profile", "benchmark", "--assessment-report", "audit.json",
                "--benchmark-frame-series", "frames.json", "--frames", "300", "--view", "hero",
                "--smoke", "--no-validation"}, 19);
        accept({"--scene-gi-screen", "trace", "--scene-gi-probes", "--view", "hero",
                "--capture-tick", "120", "--smoke", "--showcase-gpu-pass-report", "diagnostics/gpu-passes.json"}, 18);
        const auto reject = [&](const Args& args)
        {
            RVX::SampleRunnerCLIOptions options;
            std::string error;
            EXPECT_FALSE(parse(args, options, error)) << args.back();
            EXPECT_FALSE(error.empty());
        };
        for (const auto& extra : {Args{"--scene-gi-screen"}, Args{"--scene-gi-screen", "auto"},
                                  Args{"--scene-gi-screen", "verify"},
                                  Args{"--scene-gi-screen", "trace", "--scene-gi-screen", "trace"},
                                  Args{"--scene-gi-screen", "verify", "--screenshot", "a.ppm",
                                       "--scene-gi-screen", "trace"},
                                  Args{"--scene-gi-screen", "trace", "--scene-gi-mask-audit", "--screenshot", "a.ppm"},
                                  Args{"--scene-gi-mask", "compare", "--scene-gi-screen", "verify", "--screenshot", "a.ppm"},
                                  Args{"--scene-gi-screen", "trace", "--pixel-probe", "4", "5"},
                                  Args{"--scene-gi-screen", "trace", "--qualification-bundle", "bundle.json"},
                                  Args{"--scene-gi-screen", "verify", "--screenshot", "a.ppm", "--startup-report", "a.json"},
                                  Args{"--scene-gi-screen", "verify", "--screenshot", "a.ppm",
                                       "--assessment-profile", "benchmark", "--assessment-report", "audit.json"},
                                  Args{"--scene-gi-screen", "verify", "--view", "hero", "--capture-tick", "120",
                                       "--smoke", "--showcase-gpu-pass-report", "diagnostics/gpu-passes.json"}})
        {
            auto args = base;
            args.insert(args.end(), extra.begin(), extra.end());
            reject(args);
        }
        for (const auto& change : {std::pair{4, "forward-plus"}, std::pair{6, "low"}, std::pair{10, "gpu-driven"},
                                   std::pair{12, "cinematic"}, std::pair{14, "lit"}, std::pair{16, "2"}})
        {
            auto args = base;
            args[change.first] = change.second;
            args.insert(args.end(), {"--scene-gi-screen", "trace"});
            reject(args);
        }
        for (const auto index : {3, 5, 9, 11, 13}) // No implicit pipeline, quality, path, profile or GI.
        {
            auto args = base;
            args.erase(args.begin() + index, args.begin() + index + 2);
            args.insert(args.end(), {"--scene-gi-screen", "trace"});
            reject(args);
        }
        auto orphan = base;
        orphan.resize(13);
        orphan.insert(orphan.end(), {"--scene-gi-screen", "trace"});
        reject(orphan);
    }

    TEST(SampleCLIValidation, SceneGIGatherAllowsAlphaAndExcludesOtherSamplingModes)
    {
        using Args = std::vector<const char*>;
        const Args base{"sample", "--sample", "roadside-station", "--pipeline", "deferred", "--quality", "high",
                        "--backend", "dx12", "--render-path", "direct", "--showcase-profile", "realtime",
                        "--scene-gi", "diffuse", "--scene-gi-samples", "1"};
        const auto check = [](Args args, RVX::uint32 flags)
        {
            args.push_back("--scene-gi-gather");
            RVX::SampleRunnerCLIOptions options;
            std::string error;
            ASSERT_EQ(RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, &error),
                      flags != 0) << error;
            if (flags)
            {
                EXPECT_EQ(options.sceneGISampling.Flags(), flags);
                EXPECT_TRUE(options.sceneGISampling.gatherProbes);
            }
            else
                EXPECT_FALSE(error.empty());
        };
        const auto with = [&](const Args& extra)
        {
            auto args = base;
            args.insert(args.end(), extra.begin(), extra.end());
            return args;
        };
        check(base, 64);
        check(with({"--frames", "8", "--screenshot", "a.ppm"}), 64);
        check(with({"--scene-gi-mask", "alpha", "--screenshot", "a.ppm", "--capture-window", "2",
                    "--frames", "120", "--capture-tick", "120", "--smoke", "--wait-ready"}), 65);
        check(with({"--scene-gi-mask", "alpha", "--assessment-profile", "benchmark",
                    "--assessment-report", "audit.json", "--benchmark-frame-series", "frames.json",
                    "--frames", "300", "--view", "hero", "--smoke", "--no-validation"}), 65);
        for (const auto& extra : {Args{"--scene-gi-gather"}, Args{"--scene-gi-probes"},
                                  Args{"--scene-gi-screen", "trace"},
                                  Args{"--scene-gi-screen", "verify", "--screenshot", "a.ppm"},
                                  Args{"--scene-gi-mask-audit", "--screenshot", "a.ppm"},
                                  Args{"--scene-gi-mask", "compare", "--screenshot", "a.ppm"},
                                  Args{"--scene-gi-graphics-only", "--screenshot", "a.ppm"},
                                  Args{"--assessment-profile", "qualification", "--assessment-report", "a.json"},
                                  Args{"--qualification-bundle", "bundle.json"}, Args{"--pixel-probe", "4", "5"}})
            check(with(extra), 0);
        for (const auto& change : {std::pair{4, "forward-plus"}, std::pair{6, "low"}, std::pair{10, "gpu-driven"},
                                   std::pair{12, "cinematic"}, std::pair{14, "lit"}, std::pair{16, "2"}})
        {
            auto args = base;
            args[change.first] = change.second;
            check(args, 0);
        }
        for (const auto index : {3, 5, 9, 11})
        {
            auto args = base;
            args.erase(args.begin() + index, args.begin() + index + 2);
            check(args, 0);
        }
        check(Args(base.begin(), base.begin() + 13), 0);
    }

    void CheckSceneGICacheCLI(bool radiance)
    {
        using Args = std::vector<const char*>;
        using Mode = RVX::RenderSceneGICacheMode;
        const auto* option = radiance ? "--scene-gi-radiance" : "--scene-gi-surface";
        const Args base{"sample", "--sample", "roadside-station", "--pipeline", "deferred", "--quality", "high",
                        "--backend", "dx12", "--render-path", "direct", "--showcase-profile", "realtime",
                        "--scene-gi", "diffuse", "--scene-gi-samples", "1"};
        const auto check = [&](const Args& extra, Mode expected = Mode::Disabled, bool alpha = false)
        {
            auto args = base;
            args.insert(args.end(), extra.begin(), extra.end());
            RVX::SampleRunnerCLIOptions options;
            std::string error;
            ASSERT_EQ(RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, &error),
                      expected != Mode::Disabled) << error << " " << args.back();
            if (expected == Mode::Disabled)
                EXPECT_FALSE(error.empty());
            else
            {
                EXPECT_EQ(options.sceneGISampling.surfaceMode, radiance ? Mode::Disabled : expected);
                EXPECT_EQ(options.sceneGISampling.radianceMode, radiance ? expected : Mode::Disabled);
                EXPECT_EQ(options.sceneGISampling.Flags(), (radiance ? 320u : 192u) + (alpha ? 1u : 0u));
                EXPECT_EQ(RVX::RenderSceneGISamplingSettings::VersionForFlags(options.sceneGISampling.Flags()),
                          radiance ? 4u : 3u);
            }
        };
        for (const auto mode : {Mode::Source, Mode::Fill, Mode::Verify, Mode::Reuse})
        {
            const auto* name = RVX::GetRenderSceneGISurfaceModeName(mode);
            check({"--scene-gi-gather", option, name, "--screenshot", "a.ppm"}, mode);
            check({"--scene-gi-mask", "alpha", "--scene-gi-gather", option, name,
                   "--screenshot", "a.ppm", "--capture-window", "2", "--frames", "120",
                   "--capture-tick", "120", "--smoke", "--wait-ready"}, mode, true);
            check({"--scene-gi-gather", option, name, "--view", "hero", "--capture-tick", "120",
                   "--smoke", "--showcase-gpu-pass-report", "diagnostics/gpu-passes.json"}, mode);
            check({"--scene-gi-mask", "alpha", "--scene-gi-gather", option, name,
                   "--assessment-profile", "benchmark", "--assessment-report", "audit.json",
                   "--benchmark-frame-series", "frames.json", "--frames", "300", "--view", "hero",
                   "--smoke", "--no-validation"}, mode == Mode::Verify ? Mode::Disabled : mode, true);
            check({"--scene-gi-gather", option, name}, mode == Mode::Verify ? Mode::Disabled : mode);
            check({option, name, "--screenshot", "a.ppm"});
        }
        check({"--scene-gi-gather", option, "reuse", "--startup-report", "start.json"}, Mode::Reuse);
        check({"--scene-gi-gather", option, "verify", "--screenshot", "a.ppm",
               "--startup-report", "start.json"});
        check({"--scene-gi-gather", option});
        for (const auto* invalid : {"disabled", "off", "REUSE", "0", "5", ""})
            check({"--scene-gi-gather", option, invalid});
        check({"--scene-gi-gather", option, "reuse", radiance ? "--scene-gi-surface" : "--scene-gi-radiance", "reuse"});
        if (radiance)
        {
            check({"--scene-gi-gather", option, "source", "--width", "1920", "--height", "1080"});
            check({"--scene-gi-gather", option, "source", "--height", "1441"});
        }
        for (auto extra : {Args{option, "fill"}, Args{option, "reuse"},
                           Args{"--scene-gi-probes"}, Args{"--scene-gi-screen", "trace"},
                           Args{"--scene-gi-mask-audit"}, Args{"--scene-gi-mask", "compare"},
                           Args{"--pixel-probe", "1", "2"}, Args{"--qualification-bundle", "bundle.json"}})
        {
            extra.insert(extra.end(), {"--scene-gi-gather", option, "reuse", "--screenshot", "a.ppm"});
            check(extra);
        }
    }

    TEST(SampleCLIValidation, SceneGISurfaceRequiresGatherAndKeepsVerificationOutOfOrdinaryClocks)
    {
        CheckSceneGICacheCLI(false);
    }

    TEST(SampleCLIValidation, SceneGIRadianceRequiresGatherAndKeepsVerificationOutOfOrdinaryClocks)
    {
        CheckSceneGICacheCLI(true);
    }

    TEST(SampleCLIValidation, SceneGIAdaptiveRequiresNativeGatherAndIsolatesObserveFromClocks)
    {
        using Args = std::vector<const char*>;
        using Adaptive = RVX::RenderSceneGIAdaptiveMode;
        const Args base{"sample", "--sample", "rainfall-gorge", "--pipeline", "deferred", "--quality", "high",
                        "--backend", "dx12", "--render-path", "direct", "--showcase-profile", "realtime",
                        "--scene-gi", "diffuse", "--scene-gi-samples", "1"};
        const auto check = [&](const Args& extra, Adaptive mode = Adaptive::Disabled, bool alpha = false)
        {
            auto args = base;
            args.insert(args.end(), extra.begin(), extra.end());
            RVX::SampleRunnerCLIOptions options;
            std::string error;
            ASSERT_EQ(RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, &error),
                      mode != Adaptive::Disabled) << args.back() << " " << error;
            if (mode == Adaptive::Disabled)
            {
                EXPECT_FALSE(error.empty());
                return;
            }
            const auto& sampling = options.sceneGISampling;
            EXPECT_EQ(sampling.adaptiveMode, mode);
            EXPECT_TRUE(sampling.HasValidAdaptiveMode());
            EXPECT_EQ(sampling.CacheMode(), RVX::RenderSceneGICacheMode::Disabled);
            EXPECT_EQ(sampling.Flags(), alpha ? 577u : 576u);
            EXPECT_EQ(RVX::RenderSceneGISamplingSettings::VersionForFlags(sampling.Flags()), 5u);
        };
        for (const auto mode : {Adaptive::Observe, Adaptive::Reuse})
        {
            const auto* name = RVX::GetRenderSceneGIAdaptiveModeName(mode);
            check({"--scene-gi-gather", "--scene-gi-adaptive", name, "--screenshot", "hero.ppm"}, mode);
            check({"--scene-gi-mask", "alpha", "--scene-gi-gather", "--scene-gi-adaptive", name,
                   "--screenshot", "gorge.ppm", "--capture-window", "3", "--frames", "900",
                   "--capture-tick", "900", "--smoke", "--wait-ready"}, mode, true);
            check({"--scene-gi-gather", "--scene-gi-adaptive", name, "--view", "hero", "--capture-tick", "120",
                   "--smoke", "--showcase-gpu-pass-report", "diagnostics/gpu-passes.json"}, mode);
            check({"--scene-gi-mask", "alpha", "--scene-gi-gather", "--scene-gi-adaptive", name,
                   "--assessment-profile", "benchmark", "--assessment-report", "audit.json",
                   "--benchmark-frame-series", "frames.json", "--frames", "300", "--view", "hero",
                   "--smoke", "--no-validation"}, mode == Adaptive::Reuse ? mode : Adaptive::Disabled, true);
            check({"--scene-gi-adaptive", name, "--screenshot", "a.ppm"});
        }
        check({"--scene-gi-gather", "--scene-gi-adaptive", "observe"});
        check({"--scene-gi-gather", "--scene-gi-adaptive", "observe", "--screenshot", "a.ppm",
               "--startup-report", "start.json"});
        check({"--scene-gi-gather", "--scene-gi-adaptive"});
        for (const auto* name : {"disabled", "off", "source", "fill", "verify", "REUSE", "1", ""})
            check({"--scene-gi-gather", "--scene-gi-adaptive", name});
        for (auto extra : {Args{"--scene-gi-adaptive", "observe"}, Args{"--scene-gi-adaptive", "reuse"},
                           Args{"--scene-gi-probes"}, Args{"--scene-gi-screen", "trace"},
                           Args{"--scene-gi-surface", "reuse"}, Args{"--scene-gi-radiance", "reuse"},
                           Args{"--scene-gi-mask-audit"}, Args{"--scene-gi-mask", "compare"},
                           Args{"--width", "1920"}, Args{"--height", "1441"}, Args{"--pixel-probe", "1", "2"},
                           Args{"--assessment-profile", "qualification", "--assessment-report", "audit.json"}})
        {
            extra.insert(extra.end(), {"--scene-gi-gather", "--scene-gi-adaptive", "reuse", "--screenshot", "a.ppm"});
            check(extra);
        }
    }

    TEST(SampleCLIValidation, SceneGIWindowCompletionIsLimitedToVulkanImageSequences)
    {
        RVX::SampleRunnerCLIOptions options;
        options.common.backend = RVX::RHIBackendType::Vulkan;
        options.common.smoke = true;
        options.common.frames = 900;
        options.common.screenshotPath = "gorge.ppm";
        options.captureWindow = 3;
        options.sceneGI = "diffuse";
        const auto enabled = [](const RVX::SampleRunnerCLIOptions& input)
        {
            return RVX::SampleRunnerTestAccess::RequiresSceneGIWindowCompletion(input);
        };
        EXPECT_TRUE(enabled(options));
        auto changed = options;
        changed.captureWindow = 32;
        EXPECT_TRUE(enabled(changed));
        changed.sceneGI.reset();
        EXPECT_FALSE(enabled(changed));
        changed = options;
        changed.common.backend = RVX::RHIBackendType::DX12;
        EXPECT_FALSE(enabled(changed));
        changed = options;
        changed.captureWindow = 1;
        EXPECT_FALSE(enabled(changed));
        changed = options;
        changed.common.frames = 0;
        EXPECT_FALSE(enabled(changed));
        changed = options;
        changed.common.smoke = false;
        EXPECT_FALSE(enabled(changed));
        changed = options;
        changed.common.screenshotPath.clear();
        EXPECT_FALSE(enabled(changed));
        changed = options;
        changed.assessmentProfile = RVX::SampleAssessmentProfile::Benchmark;
        EXPECT_FALSE(enabled(changed));
        changed = options;
        changed.benchmarkFrameSeriesPath = "frames.json";
        EXPECT_FALSE(enabled(changed));
        changed = options;
        changed.showcaseGpuPassReportPath = "profile.json";
        EXPECT_FALSE(enabled(changed));
        changed = options;
        changed.qualificationPerformancePath = "qualification.json";
        EXPECT_FALSE(enabled(changed));
        changed = options;
        changed.assessmentReportPath = "report.json";
        EXPECT_TRUE(enabled(changed)); // A Smoke report need not be a timing session.
        changed.assessmentReportPath.clear();
        changed.captureTickExplicit = changed.waitReady = true;
        changed.common.frames = 8;
        changed.captureTick = changed.captureWindow = 8;
        EXPECT_TRUE(enabled(changed)); // History starts on the first captured tick.
    }

    TEST(SampleCLIValidation, SceneGIGraphicsOnlyRequiresAnExplicitProbeAndMaskAuditColorCapture)
    {
        using Args = std::vector<const char*>;
        const auto parse = [](const Args& extra, RVX::SampleRunnerCLIOptions& options, std::string& error)
        {
            Args args{"sample", "--sample", "rainfall-gorge", "--backend", "vulkan", "--pipeline", "deferred",
                      "--quality", "high", "--render-path", "direct", "--showcase-profile", "realtime",
                      "--scene-gi", "diffuse", "--scene-gi-samples", "1", "--smoke", "--view", "hero"};
            args.insert(args.end(), extra.begin(), extra.end());
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, &error);
        };
        const Args capture{"--scene-gi-probes", "--scene-gi-mask-audit", "--screenshot", "color.ppm"};
        RVX::SampleRunnerCLIOptions normal;
        std::string error;
        ASSERT_TRUE(parse(capture, normal, error)) << error;
        EXPECT_FALSE(normal.sceneGIGraphicsOnly);
        EXPECT_EQ(normal.sceneGISampling.Flags(), 6u);

        auto diagnostic = capture;
        diagnostic.insert(diagnostic.begin(), "--scene-gi-graphics-only");
        for (const bool alpha : {false, true})
        {
            auto args = diagnostic;
            if (alpha)
                args.insert(args.end(), {"--scene-gi-mask", "alpha"});
            RVX::SampleRunnerCLIOptions options;
            ASSERT_TRUE(parse(args, options, error)) << error;
            EXPECT_TRUE(options.sceneGIGraphicsOnly);
            EXPECT_EQ(options.sceneGISampling.Flags(), alpha ? 7u : 6u);
            EXPECT_FALSE(options.HasPerformanceSession());
            EXPECT_EQ(options.common.screenshotPath, "color.ppm");
        }
        const auto reject = [&](const Args& args)
        {
            RVX::SampleRunnerCLIOptions options;
            std::string message;
            EXPECT_FALSE(parse(args, options, message)) << args.back();
            EXPECT_FALSE(message.empty());
        };
        reject({"--scene-gi-graphics-only", "--scene-gi-probes", "--scene-gi-mask-audit"});
        reject({"--scene-gi-graphics-only", "--scene-gi-probes", "--screenshot", "color.ppm"});
        reject({"--scene-gi-graphics-only", "--scene-gi-mask-audit", "--screenshot", "color.ppm"});
        reject({"--scene-gi-probes", "--scene-gi-mask", "compare", "--scene-gi-graphics-only",
                "--screenshot", "color.ppm"});
        for (const auto& extra : {Args{"--scene-gi-graphics-only"}, Args{"--pixel-probe", "4", "7"},
                                  Args{"--startup-report", "timing.json"}, Args{"--assessment-report", "audit.json"},
                                  Args{"--benchmark-frame-series", "frames.json"},
                                  Args{"--qualification-performance", "a/performance.json"},
                                  Args{"--showcase-gpu-pass-report", "diagnostics/gpu-passes.json"}})
        {
            auto args = diagnostic;
            args.insert(args.end(), extra.begin(), extra.end());
            reject(args);
        }
    }

    TEST(SampleCLIValidation, SceneGIRequiresExactPresentationAndPhysicalTransport)
    {
        using namespace RVX;
        RenderDiagnosticsSnapshot snapshot;
        snapshot.lastPresentedFrameSequence = snapshot.lastSubmittedFrameSequence = 120;
        auto& frame = snapshot.frameFeatures;
        frame.available = frame.diffuseGIRequested = true;
        frame.frameSequence = 120;
        auto& receipt = frame.executionReceipt;
        receipt.available = receipt.graphComposed = receipt.executionSucceeded = true;
        receipt.presented = receipt.succeeded = true;
        receipt.requestedRecipe = RenderPipelineRecipe::DeferredQuality;
        receipt.resolvedRecipe = RenderPipelineRecipe::DeferredQuality;
        receipt.quality = RenderQualityTier::High;
        receipt.frameIdentity.frameSequence = 120;
        receipt.lighting.iblExecutionReady = true;
        auto& post = receipt.postProcess;
        post.taaExecuted = post.historyCommitted = true;
        post.exposureStateContentHash = post.taaExposureStateHash = post.toneMapExposureStateHash = 42;
        auto& owner = receipt.features.emplace_back();
        owner.featureId = BuiltinRenderFeatureIds::DiffuseGI;
        owner.featureSchemaVersion = 1;
        owner.phase = RenderFeaturePhase::Lighting;
        owner.requirement = RenderFeatureRequirement::Required;
        owner.readiness.hardwareSupported = owner.readiness.implementationSupported = true;
        owner.readiness.compiled = owner.readiness.pipelineReady = owner.readiness.inputsReady = true;
        owner.selected = owner.readiness.executed = true;
        owner.graphPassCount = owner.executedGraphPassCount = 3;
        owner.graphPassNames = {"RayTracedDiffuseGI", "DiffuseGITemporalResolve", "DiffuseGIReplacement"};
        std::string error;
        using Mode = RenderSceneGISurfaceMode;
        using Adaptive = RenderSceneGIAdaptiveMode;
        const auto valid = [&](bool readback = true, bool lit = false, uint32 flags = 0,
                               Mode mode = Mode::Disabled, Mode radiance = Mode::Disabled,
                               Adaptive adaptive = Adaptive::Disabled)
        {
            error.clear();
            return SampleRunnerTestAccess::ValidateSceneGIFrame(
                snapshot, 120, lit, flags, mode, radiance, adaptive, readback, error);
        };
        EXPECT_TRUE(valid(false));
        EXPECT_FALSE(valid());
        auto& gi = frame.diffuseGI;
        gi.frameSequence = 117;
        EXPECT_TRUE(valid(false)); // A pending older frame is not a failure.
        gi.failureMask = 0x100000;
        EXPECT_FALSE(valid(false)); // Polling must stop on the original failed frame.
        EXPECT_NE(error.find("frame 117"), std::string::npos);
        gi.failureMask = 0;
        gi.invalidSamples = 1;
        EXPECT_FALSE(valid(false));
        EXPECT_NE(error.find("frame 117"), std::string::npos);
        gi.invalidSamples = 0;
        gi.frameSequence = gi.historyFrameSequence = 120;
        gi.completed = gi.historyCommitted = gi.historySampled = true;
        gi.rays = 64;
        gi.hits = 36;
        EXPECT_FALSE(valid()); // A completed room-only transport cannot qualify.
        auto& scene = gi.sceneGI.emplace();
        scene.lightContentKey = 19;
        scene.receivers = 64;
        scene.materials = scene.indexBuffers = 1;
        EXPECT_TRUE(valid()) << error;
        {
            RenderDiagnosticsSnapshot history = snapshot;
            history.lifecycle = RenderLifecycleState::Running;
            auto& pending = history.frameFeatures.diffuseGI;
            const auto accept = [&](bool lit = false)
            {
                error.clear();
                return SampleRunnerTestAccess::ValidateGIWindowHistory(history, lit, error);
            };
            pending.historySampled = false;
            EXPECT_TRUE(accept()) << error; // A cut still commits the current candidate.
            pending.sceneGI->litReflections = true;
            EXPECT_TRUE(accept(true)) << error; // No reflective lobe on this ordinary frame.
            EXPECT_FALSE(SampleRunnerTestAccess::ValidateSceneGIFrame(history, 120, true, 0,
                Mode::Disabled, Mode::Disabled, Adaptive::Disabled, true, error));
            pending.sceneGI.reset();
            EXPECT_FALSE(accept()); // Nonzero work still requires its scene evidence.
            pending.rays = pending.hits = 0;
            EXPECT_TRUE(accept()) << error;
            EXPECT_FALSE(SampleRunnerTestAccess::ValidateSceneGIFrame(history, 120, false, 0,
                Mode::Disabled, Mode::Disabled, Adaptive::Disabled, true, error));
            pending.historyCommitted = false;
            EXPECT_FALSE(accept());
            pending.historyCommitted = true;
            pending.invalidSamples = 1;
            EXPECT_FALSE(accept());
            pending.invalidSamples = 0;
            pending.frameSequence = 119;
            EXPECT_TRUE(accept()); // The pump must continue until 120.
            pending.frameSequence = 121;
            EXPECT_FALSE(accept());
            pending.frameSequence = 120;
            history.lifecycle = RenderLifecycleState::StopRequested;
            EXPECT_FALSE(accept());
            history.lifecycle = RenderLifecycleState::Running;
            history.lastFailure.available = true;
            history.lastFailure.runtime.resultClass = RenderResultClass::FrameFatal;
            EXPECT_FALSE(accept());
        }
        scene.shadowRays = 3;
        scene.receivers = 61;
        EXPECT_FALSE(valid());
        receipt.lighting.primaryDirectionalLightId = 7;
        scene.directionalCount = 1;
        scene.lightEvaluations = 4;
        EXPECT_TRUE(valid()) << error;
        scene.receivers = 62;
        EXPECT_FALSE(valid()); // Receivers and shadow rays share the ray budget.
        scene.receivers = 61;
        scene.shadowVisible = 3;
        scene.lightEvaluations = 2;
        EXPECT_FALSE(valid());
        scene.lightEvaluations = 4;
        gi.hits = 62;
        EXPECT_FALSE(valid()); // Visible shadows cannot also be hits.
        gi.hits = 61;
        EXPECT_TRUE(valid()) << error;
        gi.hits = 36;
        scene.shadowVisible = 1;
        scene.lightEvaluations = 35;
        EXPECT_FALSE(valid()); // Evaluations plus shadow rays exceed hits plus visible shadows.
        scene.lightEvaluations = 34;
        EXPECT_TRUE(valid()) << error;
        gi.rays = gi.hits = std::numeric_limits<uint32>::max();
        scene.lightEvaluations = gi.hits - 2;
        EXPECT_FALSE(valid()); // Both sums would wrap to zero in uint32.
        gi.hits -= 1;
        scene.lightEvaluations = gi.hits;
        EXPECT_FALSE(valid()); // Evaluations plus shadow rays overflow uint32.
        scene.lightEvaluations = 4;
        scene.receivers = gi.rays;
        EXPECT_FALSE(valid());
        scene.receivers = 61;
        gi.rays = 64;
        gi.hits = 36;
        EXPECT_TRUE(valid()) << error;
        scene.shadowTruncated = 1;
        EXPECT_FALSE(valid());
        EXPECT_NE(error.find("truncated"), std::string::npos);
        scene.shadowTruncated = 0;
        scene.litReflections = true;
        EXPECT_FALSE(valid(true, true));
        gi.reflectedRays = 12;
        EXPECT_FALSE(valid(true, true)); // Reflections cannot count as diffuse coverage.
        gi.rays += gi.reflectedRays;
        EXPECT_TRUE(valid(true, true)) << error;
        scene.lightEvaluations = gi.hits + 1;
        EXPECT_FALSE(valid(true, true));
        scene.lightEvaluations = 4;
        EXPECT_FALSE(valid());
        gi.historyFrameSequence = 119;
        EXPECT_FALSE(valid(true, true));
        gi.historyFrameSequence = 120;
        snapshot.lastSubmittedFrameSequence = 121;
        EXPECT_FALSE(valid(false));
        snapshot.lastSubmittedFrameSequence = 120;
        owner.featureId = BuiltinRenderFeatureIds::ReflectionResolve;
        EXPECT_FALSE(valid(false));

        owner.featureId = BuiltinRenderFeatureIds::DiffuseGI;
        owner.graphPassNames = {"DiffuseGICounterClear", "DiffuseGIProbeSelection", "RayTracedDiffuseGI",
                                "DiffuseGISpatial1", "DiffuseGISpatial2", "DiffuseGITemporalResolve",
                                "DiffuseGIReplacement", "DiffuseGIDiagnosticReadback"};
        owner.graphPassCount = owner.executedGraphPassCount = 8;
        gi.reflectedRays = 0;
        gi.rays = 39;
        scene.litReflections = false;
        EXPECT_TRUE(valid(false, false, 3)) << error;
        EXPECT_FALSE(valid(false)); // Unrequested probe pass.
        EXPECT_FALSE(valid(false, true, 3));
        EXPECT_FALSE(valid(false, false, 10)); // Compare must include alpha and audit.
        EXPECT_FALSE(valid(true, false, 3)); // Execution alone cannot qualify a requested readback.
        auto& sampling = scene.sampling.emplace();
        sampling = {1, 3, 1, 64, 36, 25, 0, 0, 0};
        EXPECT_TRUE(valid(true, false, 3)) << error;
        EXPECT_FALSE(valid(true, false, 2));
        gi.rays = 38;
        EXPECT_FALSE(valid(true, false, 3));
        gi.rays = 39;
        sampling.sharedReceivers = 24;
        EXPECT_FALSE(valid(true, false, 3));
        sampling.sharedReceivers = 25;
        sampling.maskCandidates = 2;
        EXPECT_FALSE(valid(true, false, 3));
        sampling.flags = 15;
        sampling.fastMaskCandidates = 3;
        EXPECT_FALSE(valid(true, false, 15));
        sampling.fastMaskCandidates = 2;
        EXPECT_TRUE(valid(true, false, 15)) << error;
        std::swap(owner.graphPassNames[1], owner.graphPassNames[2]);
        EXPECT_FALSE(valid(false, false, 15));
        std::swap(owner.graphPassNames[1], owner.graphPassNames[2]);
        owner.graphPassNames.erase(owner.graphPassNames.begin() + 1);
        owner.graphPassCount = owner.executedGraphPassCount = 7;
        EXPECT_FALSE(valid(false, false, 15));
        EXPECT_FALSE(valid()); // Matching frame but sampling was never requested.
        sampling = {1, 13, 1, 64, 61, 0, 12, 9, 3};
        gi.rays = 64;
        EXPECT_TRUE(valid(true, false, 13)) << error;

        sampling = {1, 16, 1, 64, 61, 0, 0, 0, 0};
        EXPECT_FALSE(valid(true, false, 16)); // Missing dispatch-specific screen evidence.
        auto& screen = sampling.screen.emplace();
        screen = {61, 61, 61, 0, 0, 0, 0, 0, 0, 1, 0};
        gi.rays = 3;
        gi.hits = 2;
        EXPECT_TRUE(valid(true, false, 16)) << error; // Three physical shadows, two occluded.
        gi.hits = 1;
        EXPECT_FALSE(valid(true, false, 16)); // A reused hit cannot occlude a shadow.
        gi.hits = 2;
        gi.transmissionSegments = 3;
        EXPECT_FALSE(valid(true, false, 16)); // Transmission still needs a physical hit.
        gi.transmissionSegments = 2;
        scene.lightEvaluations = 1;
        EXPECT_TRUE(valid(true, false, 16)) << error;
        gi.transmissionSegments = 1;
        EXPECT_FALSE(valid(true, false, 16)); // Each extra shadow segment needs a transmission.
        scene.lightEvaluations = 4;
        gi.transmissionSegments = 0;
        gi.rays = gi.hits = 0;
        EXPECT_FALSE(valid(true, false, 16));
        scene.shadowRays = scene.shadowVisible = 0;
        EXPECT_TRUE(valid(true, false, 16)) << error;
        screen.proposed = screen.reused = 60;
        screen.hardwareFirst = 1;
        EXPECT_FALSE(valid(true, false, 16)); // The remaining hardware ray is missing.
        gi.rays = 1;
        EXPECT_TRUE(valid(true, false, 16)) << error;
        screen.eligibleSlots = 2;
        EXPECT_FALSE(valid(true, false, 16));
        screen.eligibleSlots = 1;
        screen.sceneBlocked = 1;
        EXPECT_FALSE(valid(true, false, 16));
        screen.eligibleSlots = 0;
        EXPECT_FALSE(valid(true, false, 16));
        screen = {61, 0, 0, 61, 0, 0, 0, 0, 0, 0, 1};
        gi.rays = 61;
        gi.hits = 36;
        EXPECT_TRUE(valid(true, false, 16)) << error;
        sampling.flags = 48;
        screen = {61, 5, 0, 61, 1, 1, 1, 1, 1, 1, 0};
        EXPECT_TRUE(valid(true, false, 48)) << error;
        gi.transmissionSegments = 32;
        EXPECT_TRUE(valid(true, false, 48)) << error;
        gi.transmissionSegments = 33;
        EXPECT_FALSE(valid(true, false, 48)); // Evaluated and transmitted hits cannot overlap.
        // Four confirmed diffuse first hits and two transmitted shadow hits.
        // Both physical budgets are exact, and the two shadow hits may overlap transmission.
        gi.rays = 64;
        gi.hits = 6;
        scene.lightEvaluations = 2;
        scene.shadowRays = 3;
        scene.shadowVisible = 1;
        gi.transmissionSegments = 2;
        EXPECT_TRUE(valid(true, false, 48)) << error;
        scene.shadowVisible = 0;
        EXPECT_FALSE(valid(true, false, 48)); // A confirmed first hit cannot be a shadow hit.
        scene.shadowVisible = 1;
        gi.transmissionSegments = 3;
        EXPECT_FALSE(valid(true, false, 48)); // Or a transmission, even when position/normal/transport differ.
        gi.rays = 61;
        gi.hits = 36;
        scene.lightEvaluations = 4;
        scene.shadowRays = scene.shadowVisible = 0;
        gi.transmissionSegments = 0;
        screen.differentTransport = 0;
        EXPECT_FALSE(valid(true, false, 48));
        screen.differentTransport = 1;
        screen.reused = 1;
        screen.hardwareFirst = 60;
        EXPECT_FALSE(valid(true, false, 48));
        screen = {61, 5, 0, 61, 5, 0, 0, 0, 0, 1, 0};
        gi.hits = 4;
        EXPECT_FALSE(valid(true, false, 48));
        gi.hits = 36;
        screen.attempted = 60;
        EXPECT_FALSE(valid(true, false, 48));
        screen.attempted = 61;
        sampling.flags = 1;
        EXPECT_FALSE(valid(true, false, 1)); // Screen data on a mask-only request.
        EXPECT_FALSE(valid(false, false, 1024)); // Unknown sampling bit.
        EXPECT_FALSE(valid(false, false, 64)); // Gather needs its own plan and resolve.
        owner.graphPassNames = {"DiffuseGICounterClear", "DiffuseGIProbePlan8", "RayTracedDiffuseGI",
                                "DiffuseGIProbeGather8", "DiffuseGISpatial1", "DiffuseGISpatial2",
                                "DiffuseGITemporalResolve", "DiffuseGIReplacement", "DiffuseGIDiagnosticReadback"};
        owner.graphPassCount = owner.executedGraphPassCount = 9;
        EXPECT_TRUE(valid(false, false, 64)) << error;
        EXPECT_FALSE(valid(false));
        EXPECT_FALSE(valid(false, false, 16));
        EXPECT_FALSE(valid(false, false, 66));
        EXPECT_FALSE(valid(true, false, 64)); // No matching gather readback.
        snapshot.surfaceWidth = 17;
        snapshot.surfaceHeight = 9;
        sampling = {2, 64, 1, 64, 3, 58, 0, 0, 0};
        auto& gather = sampling.gather.emplace();
        gather = {17, 9, 12, 2, 1, 4, 2, 2, 59, 2, 4, 2, 1, 61, 0};
        gi.rays = gi.hits = scene.lightEvaluations = 6; // Four directions plus two fallback receivers.
        EXPECT_TRUE(valid(true, false, 64)) << error;
        EXPECT_FALSE(valid(true, false, 65));
        sampling.flags = 65;
        EXPECT_TRUE(valid(true, false, 65)) << error;
        ++snapshot.surfaceWidth;
        EXPECT_FALSE(valid(true, false, 65)); // Identical dispatch, different native surface.
        --snapshot.surfaceWidth;
        scene.shadowRays = 1;
        scene.lightEvaluations = 5;
        EXPECT_FALSE(valid(true, false, 65)); // Six rays cannot cover six directions and a shadow.
        ++gi.rays;
        ++gather.probeRays;
        EXPECT_TRUE(valid(true, false, 65)) << error;
        EXPECT_FALSE(valid(false, false, 65, Mode::Reuse));
        EXPECT_FALSE(valid(false, false, 193));
        EXPECT_FALSE(valid(false, false, 193, static_cast<Mode>(5)));
        sampling.flags = 193;
        sampling.version = 3;
        EXPECT_FALSE(valid(true, false, 193, Mode::Reuse));
        auto& cache = sampling.surfaceCache.emplace();
        cache = {Mode::Reuse, 17, 112, 65536, 48, 5, 5, 4, 4, 1, 3, 1, 1, 0, 0};
        gi.transmissionSegments = 1;
        EXPECT_TRUE(valid(true, false, 193, Mode::Reuse)) << error;
        EXPECT_FALSE(valid(true, false, 193, Mode::Verify));
        for (const auto source : {111u, 120u, 121u})
        {
            cache.sourceFrame = source;
            EXPECT_FALSE(valid(true, false, 193, Mode::Reuse));
        }
        cache.sourceFrame = 119;
        cache.eligible = cache.queries = 6;
        ++cache.written;
        gi.transmissionSegments = 0;
        EXPECT_FALSE(valid(true, false, 193, Mode::Reuse)); // Five diffuse hits and one shadow.
        scene.shadowVisible = 1;
        EXPECT_TRUE(valid(true, false, 193, Mode::Reuse)) << error;
        gi.transmissionSegments = 1;
        EXPECT_FALSE(valid(true, false, 193, Mode::Reuse)); // Eligible cannot include transmission.
        gi.transmissionSegments = 0;
        scene.shadowVisible = 0;
        sampling.surfaceCache.reset();
        sampling.version = 4;
        sampling.flags = 321;
        snapshot.surfaceWidth = 2560;
        snapshot.surfaceHeight = 1440;
        gather = {2560, 1440, 1280, 180, 1, 4, 2, 2, 59, 2, 7, 2, 1, 61, 0};
        gi.rays = 9;
        EXPECT_FALSE(valid(true, false, 321, Mode::Disabled, Mode::Reuse));
        auto& radiance = sampling.radianceCache.emplace();
        radiance = {Mode::Reuse, 12, 112, 131072, 32, 5, 5, 4, 2, 0, 0, 0, 3, 1, 1, 1, 2, 1, 0, 0, 0};
        EXPECT_TRUE(valid(true, false, 321, Mode::Disabled, Mode::Reuse)) << error;
        EXPECT_FALSE(valid(true, false, 321, Mode::Reuse));
        EXPECT_FALSE(valid(true, false, 321, Mode::Disabled, Mode::Verify));
        EXPECT_FALSE(valid(true, false, 65, Mode::Disabled, Mode::Reuse));
        EXPECT_FALSE(valid(true, false, 321, Mode::Fill, Mode::Reuse));
        ++radiance.tailSegments;
        EXPECT_FALSE(valid(true, false, 321, Mode::Disabled, Mode::Reuse)); // D + shadows + tail exceeds rays.
        --radiance.tailSegments;
        ++gi.rays;
        ++gather.probeRays;
        EXPECT_FALSE(valid(true, false, 321, Mode::Disabled, Mode::Reuse)); // A reused path cannot miss.
        --gi.rays;
        --gather.probeRays;
        radiance.sourceFrame = 111;
        EXPECT_FALSE(valid(true, false, 321, Mode::Disabled, Mode::Reuse));
        sampling.radianceCache.reset();
        sampling = {5, 577, 1, 64, 5, 56, 0, 0, 0};
        post.historySampled = true;
        sampling.gather = RenderSceneGIGatherStats{2560, 1440, 1280, 180, 1, 4, 8, 8, 53, 8, 5, 4, 1, 61, 0};
        const auto adaptiveValid = [&](Adaptive mode)
        {
            return valid(true, false, 577, Mode::Disabled, Mode::Disabled, mode);
        };
        EXPECT_FALSE(adaptiveValid(Adaptive::Reuse));
        auto& quad = sampling.adaptive.emplace();
        quad = {Adaptive::Reuse, 119, 2, 0, 0, 0, 0, 2, 1, 2, 0, 0, 2, 1, 2, 4, 0};
        EXPECT_TRUE(adaptiveValid(Adaptive::Reuse)) << error;
        EXPECT_FALSE(adaptiveValid(Adaptive::Observe));
        EXPECT_FALSE(adaptiveValid(Adaptive::Disabled));
        EXPECT_FALSE(valid(false, false, 577, Mode::Fill, Mode::Disabled, Adaptive::Reuse));
        EXPECT_FALSE(valid(false, false, 577, Mode::Disabled, Mode::Reuse, Adaptive::Reuse));
        for (const auto source : {0u, 118u, 120u, 121u})
        {
            quad.sourceFrame = source;
            EXPECT_FALSE(adaptiveValid(Adaptive::Reuse));
        }
        quad.sourceFrame = 119;
        gi.historySampled = false;
        EXPECT_FALSE(adaptiveValid(Adaptive::Reuse));
        gi.historySampled = true;
        post.historySampled = false;
        EXPECT_FALSE(adaptiveValid(Adaptive::Reuse));
        post.historySampled = true;
        post.historyResetReasons = RenderHistoryResetReason::CameraCut;
        EXPECT_FALSE(adaptiveValid(Adaptive::Reuse));
        post.historyResetReasons = RenderHistoryResetReason::None;
        quad.mode = Adaptive::Observe;
        EXPECT_FALSE(adaptiveValid(Adaptive::Observe));
        quad.sharedQuads = 0;
        quad.physicalFallback = sampling.gather->fallbackRays = 8;
        sampling.tracedReceivers = 9;
        sampling.sharedReceivers = 52;
        gi.rays = 13;
        EXPECT_TRUE(adaptiveValid(Adaptive::Observe)) << error;
        sampling.adaptive.reset();
        sampling.flags = 65;
        sampling.version = 2;
        for (const auto index : {0, 1, 2, 3})
        {
            std::swap(owner.graphPassNames[index], owner.graphPassNames[index + 1]);
            EXPECT_FALSE(valid(false, false, 65));
            std::swap(owner.graphPassNames[index], owner.graphPassNames[index + 1]);
        }
        owner.graphPassNames.erase(owner.graphPassNames.begin() + 3);
        owner.graphPassNames.erase(owner.graphPassNames.begin() + 1);
        owner.graphPassCount = owner.executedGraphPassCount = 7;
        scene.lightEvaluations = 4;
        scene.shadowRays = 0;
        gi.rays = 61;
        gi.hits = 36;
        sampling = {1, 13, 1, 64, 61, 0, 12, 9, 3};
        EXPECT_TRUE(valid(true, false, 13)) << error;
        auto& sibling = receipt.features.emplace_back();
        sibling.featureId = BuiltinRenderFeatureIds::ReflectionResolve;
        sibling.graphPassNames = {"DiffuseGIProbeSelection"};
        EXPECT_FALSE(valid(false, false, 13));
    }

    TEST(SampleCLIValidation, SceneGIScreenTransmissionBudgetUsesWideSums)
    {
        using namespace RVX;
        constexpr auto maximum = std::numeric_limits<uint32>::max();
        RenderSceneGIStats scene;
        scene.receivers = scene.lightEvaluations = maximum;
        scene.materials = 1;
        auto& sampling = scene.sampling.emplace();
        sampling = {1, 16, 1, 64, maximum, 0, 0, 0, 0};
        auto& screen = sampling.screen.emplace();
        screen = {maximum, 0, 0, maximum, 0, 0, 0, 0, 0, 1, 0};
        ASSERT_TRUE(MatchesSampleSceneGISampling(scene, 16));
        EXPECT_FALSE(HasSampleSceneGISamplingBudget(scene, maximum, maximum, 1));
        screen.proposed = screen.reused = 2;
        screen.hardwareFirst -= 2;
        scene.shadowRays = 1;
        ASSERT_TRUE(MatchesSampleSceneGISampling(scene, 16));
        EXPECT_TRUE(HasSampleSceneGISamplingBudget(scene, maximum, maximum, 1));
    }

    TEST(SampleCLIValidation, SceneGIJsonDoesNotBackfillStaleOrUnrequestedEvidence)
    {
        RVX::SampleReport report;
        auto& d = report.renderDiagnostics;
        const auto json = [&]()
        {
            std::ostringstream stream;
            RVX::WriteSampleReportJson(stream, report);
            return stream.str();
        };
        report.presentedFrameSequence = report.submittedFrameSequence = 120;
        d.diffuseGIRequested = d.diffuseGICompleted = d.diffuseGIHistoryCommitted = true;
        d.diffuseGIFrameSequence = d.diffuseGIHistoryFrameSequence = 120;
        auto& scene = d.sceneGI.emplace();
        scene.lightContentKey = 230;
        scene.shadowTruncated = 6;
        scene.tablesReused = true;
        EXPECT_EQ(json().find("\"sceneGI\""), std::string::npos);
        report.sceneGIRequest = "diffuse";
        const auto observed = json();
        EXPECT_NE(observed.find("\"sceneGI\": {\"lightContentKey\":230"), std::string::npos);
        EXPECT_NE(observed.find("\"shadowTruncated\":6"), std::string::npos);
        EXPECT_NE(observed.find("\"tablesReused\":true"), std::string::npos);
        EXPECT_EQ(observed.find("\"sceneGISamplingFlags\""), std::string::npos);
        EXPECT_EQ(observed.find("\"diffuseGITransmissionSegments\""), std::string::npos);
        EXPECT_EQ(observed.find("\"sampling\""), std::string::npos);
        d.diffuseGIFrameSequence = 119;
        EXPECT_EQ(json().find("\"sceneGI\""), std::string::npos);
    }

    TEST(SampleCLIValidation, SceneGISamplingJsonRequiresTheRequestedCountersAndExactFrame)
    {
        RVX::SampleReport report;
        report.sceneGIRequest = "diffuse";
        report.sceneGISamplingFlags = 15;
        report.presentedFrameSequence = report.submittedFrameSequence = 120;
        auto& d = report.renderDiagnostics;
        d.diffuseGIRequested = d.diffuseGICompleted = d.diffuseGIHistoryCommitted = true;
        d.diffuseGIFrameSequence = d.diffuseGIHistoryFrameSequence = 120;
        d.diffuseGIRays = 48;
        auto& scene = d.sceneGI.emplace();
        scene.receivers = 64;
        scene.shadowRays = 8;
        scene.lightContentKey = 230;
        const auto json = [&]()
        {
            std::ostringstream stream;
            RVX::WriteSampleReportJson(stream, report);
            return stream.str();
        };
        EXPECT_NE(json().find("\"sceneGISamplingFlags\": 15"), std::string::npos);
        EXPECT_EQ(json().find("\"sceneGI\""), std::string::npos);
        auto& sampling = scene.sampling.emplace();
        sampling = {1, 15, 1, 64, 40, 24, 6, 5, 2};
        EXPECT_EQ(json().find("\"diffuseGITransmissionSegments\""), std::string::npos);
        EXPECT_EQ(json().find("\"gather\""), std::string::npos);
        EXPECT_NE(json().find("\"sampling\":{\"version\":1,\"flags\":15,\"samples\":1,\"segmentLimit\":64,"
                              "\"tracedReceivers\":40,\"sharedReceivers\":24,\"maskCandidates\":6,"
                              "\"fastMaskCandidates\":5,\"ignoredMaskCandidates\":2}"), std::string::npos);
        report.sceneGISamplingFlags = 0;
        EXPECT_EQ(json().find("\"sceneGI\""), std::string::npos);
        report.sceneGISamplingFlags = 3;
        EXPECT_EQ(json().find("\"sampling\""), std::string::npos);
        report.sceneGISamplingFlags = 15;
        d.diffuseGIHistoryFrameSequence = 119;
        EXPECT_EQ(json().find("\"sampling\""), std::string::npos);
        d.diffuseGIHistoryFrameSequence = 120;
        d.diffuseGIRays = 47;
        EXPECT_EQ(json().find("\"sceneGI\""), std::string::npos);
        d.diffuseGIRays = 48;
        sampling.version = 2;
        EXPECT_EQ(json().find("\"sampling\""), std::string::npos);
        sampling.version = 1;
        sampling.tracedReceivers = sampling.sharedReceivers = scene.receivers = 0;
        EXPECT_EQ(json().find("\"sceneGI\""), std::string::npos);
    }

    TEST(SampleCLIValidation, SceneGIScreenJsonBindsClassificationToRequestedModeAndPhysicalRays)
    {
        RVX::SampleReport report;
        report.sceneGIRequest = "diffuse";
        report.sceneGISamplingFlags = 48;
        report.presentedFrameSequence = report.submittedFrameSequence = 120;
        auto& d = report.renderDiagnostics;
        d.diffuseGIRequested = d.diffuseGICompleted = d.diffuseGIHistoryCommitted = true;
        d.diffuseGIFrameSequence = d.diffuseGIHistoryFrameSequence = 120;
        d.diffuseGIRays = 64;
        d.diffuseGIHits = 12;
        d.diffuseGITransmissionSegments = 2;
        auto& scene = d.sceneGI.emplace();
        scene.receivers = 64;
        scene.materials = scene.indexBuffers = 2;
        scene.lightContentKey = 230;
        auto& sampling = scene.sampling.emplace();
        sampling = {1, 48, 1, 64, 64, 0, 0, 0, 0};
        auto& screen = sampling.screen.emplace();
        screen = {64, 5, 0, 64, 1, 1, 1, 1, 1, 2, 0};
        const auto json = [&]()
        {
            std::ostringstream stream;
            RVX::WriteSampleReportJson(stream, report);
            return stream.str();
        };
        EXPECT_NE(json().find("\"diffuseGITransmissionSegments\": 2,"), std::string::npos);
        EXPECT_NE(json().find("\"screen\":{\"attempted\":64,\"proposed\":5,\"reused\":0,\"hardwareFirst\":64,"
                              "\"matched\":1,\"differentMaterial\":1,\"differentPosition\":1,\"differentNormal\":1,"
                              "\"differentTransport\":1,\"eligibleSlots\":2,\"sceneBlocked\":0}"), std::string::npos);
        scene.lightEvaluations = 11;
        EXPECT_EQ(json().find("\"sceneGI\""), std::string::npos);
        scene.lightEvaluations = 1;
        scene.shadowRays = 4;
        d.diffuseGIRays = 68;
        EXPECT_EQ(json().find("\"sceneGI\""), std::string::npos);
        scene.shadowRays = 3;
        EXPECT_NE(json().find("\"sceneGI\""), std::string::npos);
        d.diffuseGIHits = 6;
        EXPECT_EQ(json().find("\"sceneGI\""), std::string::npos); // Four confirmed plus three shadows.
        scene.shadowVisible = 1;
        EXPECT_NE(json().find("\"sceneGI\""), std::string::npos);
        d.diffuseGITransmissionSegments = 3;
        EXPECT_EQ(json().find("\"sceneGI\""), std::string::npos);
        d.diffuseGITransmissionSegments = 2;
        d.diffuseGIHits = 12;
        scene.shadowVisible = 0;
        scene.lightEvaluations = scene.shadowRays = 0;
        d.diffuseGIRays = 64;
        screen.eligibleSlots = 3;
        EXPECT_EQ(json().find("\"sceneGI\""), std::string::npos);
        screen.eligibleSlots = 2;
        report.sceneGISamplingFlags = 16;
        EXPECT_EQ(json().find("\"sceneGI\""), std::string::npos);
        sampling.flags = 16;
        screen = {64, 64, 64, 0, 0, 0, 0, 0, 0, 2, 0};
        d.diffuseGIRays = d.diffuseGIHits = 0;
        EXPECT_EQ(json().find("\"sceneGI\""), std::string::npos);
        d.diffuseGITransmissionSegments = 0;
        const auto trace = json();
        EXPECT_NE(trace.find("\"diffuseGIRays\": 0,"), std::string::npos);
        EXPECT_NE(trace.find("\"diffuseGIHits\": 0,"), std::string::npos);
        EXPECT_NE(trace.find("\"diffuseGITransmissionSegments\": 0,"), std::string::npos);
        EXPECT_NE(trace.find("\"reused\":64,\"hardwareFirst\":0"), std::string::npos);
        d.diffuseGIHistoryFrameSequence = 119;
        EXPECT_EQ(json().find("\"screen\""), std::string::npos);
        EXPECT_EQ(json().find("\"diffuseGITransmissionSegments\""), std::string::npos);
    }

    TEST(SampleCLIValidation, SceneGIGatherJsonRequiresTheExactNativePlanDispatchAndPhysicalReadback)
    {
        using namespace RVX;
        SampleReport report;
        report.width = 17;
        report.height = 9;
        report.sceneGIRequest = "diffuse";
        report.sceneGISamplingFlags = 65;
        report.presentedFrameSequence = report.submittedFrameSequence = 120;
        auto& d = report.renderDiagnostics;
        d.diffuseGIRequested = d.diffuseGICompleted = d.diffuseGIHistoryCommitted = true;
        d.diffuseGIFrameSequence = d.diffuseGIHistoryFrameSequence = 120;
        d.diffuseGIRays = 9;
        d.diffuseGIHits = 8;
        d.diffuseGITransmissionSegments = 1;
        auto& scene = d.sceneGI.emplace();
        scene.lightContentKey = 230;
        scene.materials = scene.indexBuffers = scene.directionalCount = 1;
        scene.receivers = 66;
        scene.lightEvaluations = 6;
        scene.shadowRays = 2;
        scene.shadowVisible = 1;
        auto& sampling = scene.sampling.emplace();
        sampling = {2, 65, 1, 64, 3, 63, 0, 0, 0};
        const auto json = [&]()
        {
            std::ostringstream stream;
            WriteSampleReportJson(stream, report);
            return stream.str();
        };
        const auto reject = [&]()
        {
            const auto text = json();
            EXPECT_EQ(text.find("\"sceneGI\""), std::string::npos);
            EXPECT_EQ(text.find("\"diffuseGITransmissionSegments\""), std::string::npos);
        };
        reject();
        auto& g = sampling.gather.emplace();
        g = {17, 9, 12, 2, 1, 4, 2, 2, 64, 2, 6, 3, 1, 66, 0};
        const auto observed = json();
        EXPECT_NE(observed.find("\"diffuseGITransmissionSegments\": 1,"), std::string::npos);
        EXPECT_NE(observed.find("\"sampling\":{\"version\":2,\"flags\":65"), std::string::npos);
        EXPECT_EQ(observed.find("\"sceneGISurfaceMode\""), std::string::npos);
        EXPECT_EQ(observed.find("\"surfaceCache\""), std::string::npos);
        EXPECT_EQ(observed.find("\"sceneGIRadianceMode\""), std::string::npos);
        EXPECT_EQ(observed.find("\"radianceCache\""), std::string::npos);
        EXPECT_EQ(observed.find("\"sceneGIAdaptiveMode\""), std::string::npos);
        EXPECT_EQ(observed.find("\"adaptive\""), std::string::npos);
        EXPECT_NE(observed.find("\"gather\":{\"width\":17,\"height\":9,\"dispatchWidth\":12,\"dispatchHeight\":2,"
                                "\"activeProbes\":1,\"probeDirections\":4,\"fallbackReceivers\":2,\"plannedFallback\":2,"
                                "\"gatheredReceivers\":64,\"resolvedFallback\":2,\"probeRays\":6,\"fallbackRays\":3,"
                                "\"plannedProbes\":1,\"plannedReceivers\":66,\"invalidPlans\":0}"), std::string::npos);
        EXPECT_EQ(observed.find("\"screen\""), std::string::npos);
        for (auto* value : {&g.width, &g.height, &g.dispatchWidth, &g.dispatchHeight, &g.activeProbes,
                            &g.probeDirections, &g.fallbackReceivers, &g.plannedFallback, &g.gatheredReceivers,
                            &g.resolvedFallback, &g.probeRays, &g.fallbackRays, &g.plannedProbes,
                            &g.plannedReceivers, &g.invalidPlans, &sampling.sharedReceivers,
                            &sampling.tracedReceivers, &d.diffuseGIRays, &scene.lightEvaluations})
        {
            ++*value;
            reject();
            --*value;
        }
        sampling.version = 1;
        reject();
        sampling.version = 2;
        sampling.screen.emplace();
        reject();
        sampling.screen.reset();
        d.diffuseGITransmissionSegments = 3;
        reject();
        d.diffuseGITransmissionSegments = 0;
        scene.shadowVisible = scene.shadowRays = scene.lightEvaluations = d.diffuseGIHits = 0;
        sampling.tracedReceivers = d.diffuseGIRays = 66;
        sampling.sharedReceivers = 0;
        g = {17, 9, 12, 2, 0, 0, 66, 66, 0, 66, 0, 66, 0, 66, 0};
        EXPECT_NE(json().find("\"activeProbes\":0,\"probeDirections\":0,\"fallbackReceivers\":66"), std::string::npos);
        ++g.probeRays;
        ++d.diffuseGIRays;
        reject();
    }

    TEST(SampleCLIValidation, SceneGISurfaceJsonBindsModeAndCurrentFrameToValidatedCounters)
    {
        using namespace RVX;
        using Mode = RenderSceneGISurfaceMode;
        SampleReport report;
        report.width = report.height = 8;
        report.sceneGIRequest = "diffuse";
        report.sceneGISamplingFlags = 192;
        report.presentedFrameSequence = report.submittedFrameSequence = 120;
        auto& d = report.renderDiagnostics;
        d.diffuseGIRequested = d.diffuseGICompleted = d.diffuseGIHistoryCommitted = true;
        d.diffuseGIFrameSequence = d.diffuseGIHistoryFrameSequence = 120;
        d.diffuseGIRays = 6;
        d.diffuseGIHits = 5;
        d.diffuseGITransmissionSegments = 1;
        auto& scene = d.sceneGI.emplace();
        scene.lightContentKey = 230;
        scene.materials = scene.indexBuffers = scene.directionalCount = 1;
        scene.receivers = 64;
        scene.lightEvaluations = 4;
        scene.shadowRays = 2;
        scene.shadowVisible = 1;
        auto& sampling = scene.sampling.emplace();
        sampling = {3, 192, 1, 64, 1, 63, 0, 0, 0};
        sampling.gather = RenderSceneGIGatherStats{8, 8, 4, 1, 1, 4, 0, 0, 64, 0, 6, 0, 1, 64, 0};
        const auto json = [&]()
        {
            std::ostringstream stream;
            WriteSampleReportJson(stream, report);
            return stream.str();
        };
        const auto reject = [&]()
        {
            const auto text = json();
            EXPECT_EQ(text.find("\"sceneGI\""), std::string::npos);
            EXPECT_EQ(text.find("\"surfaceCache\""), std::string::npos);
            EXPECT_EQ(text.find("\"diffuseGITransmissionSegments\""), std::string::npos);
        };
        report.sceneGISurfaceMode = Mode::Source;
        reject();
        auto& cache = sampling.surfaceCache.emplace();
        for (const auto mode : {Mode::Source, Mode::Fill, Mode::Verify, Mode::Reuse})
        {
            report.sceneGISurfaceMode = mode;
            cache = {mode, 17, 0, 65536, 48, 4, 0, 0, mode == Mode::Source ? 0u : 4u, 0, 0, 0, 0, 0, 0};
            const std::string name = GetRenderSceneGISurfaceModeName(mode);
            const auto text = json();
            EXPECT_NE(text.find("\"sceneGISurfaceMode\": \"" + name + "\""), std::string::npos);
            EXPECT_EQ(text.find("\"sceneGIRadianceMode\""), std::string::npos);
            EXPECT_EQ(text.find("\"radianceCache\""), std::string::npos);
            EXPECT_NE(text.find("\"surfaceCache\":{\"mode\":\"" + name + "\",\"generation\":17,\"sourceFrame\":0"),
                      std::string::npos);
            cache.sourceFrame = 119;
            reject(); // Source/fill cannot query, and a warm verify/reuse must query every eligible hit.
        }
        cache = {Mode::Reuse, 4294967297ULL, 112, 65536, 48, 4, 4, 3, 3, 1, 2, 1, 1, 0, 0};
        const auto warm = json();
        EXPECT_NE(warm.find("\"sampling\":{\"version\":3,\"flags\":192"), std::string::npos);
        EXPECT_NE(warm.find("\"diffuseGITransmissionSegments\": 1,"), std::string::npos);
        EXPECT_NE(warm.find("\"gather\":{\"width\":8,\"height\":8"), std::string::npos);
        EXPECT_NE(warm.find("\"surfaceCache\":{\"mode\":\"reuse\",\"generation\":4294967297,\"sourceFrame\":112,"
                            "\"capacity\":65536,\"stride\":48,\"eligible\":4,\"queries\":4,\"hits\":3,\"written\":3,"
                            "\"contended\":1,\"reused\":2,\"refreshed\":1,\"verified\":1,\"mismatches\":0,\"failures\":0}"),
                  std::string::npos);
        for (auto* value : {&cache.capacity, &cache.stride, &cache.eligible, &cache.queries, &cache.hits,
                            &cache.written, &cache.contended, &cache.reused, &cache.refreshed, &cache.verified,
                            &cache.mismatches, &cache.failures})
        {
            ++*value;
            reject();
            --*value;
        }
        cache.generation = 0;
        reject();
        cache.generation = 17;
        for (const auto source : {0u, 111u, 120u, 121u})
        {
            cache.sourceFrame = source;
            reject();
        }
        cache.sourceFrame = 119;
        report.sceneGISurfaceMode = Mode::Verify;
        reject();
        cache.mode = Mode::Verify;
        cache.reused = cache.refreshed = 0;
        cache.verified = cache.hits;
        EXPECT_NE(json().find("\"surfaceCache\":{\"mode\":\"verify\""), std::string::npos);
        report.sceneGISurfaceMode = Mode::Disabled;
        reject();
        sampling.version = 2;
        sampling.flags = report.sceneGISamplingFlags = 64;
        reject(); // No v3 evidence on the older gather path.
        sampling.surfaceCache.reset();
        report.sceneGISurfaceMode = Mode::Fill;
        reject();
    }

    TEST(SampleCLIValidation, SceneGIRadianceJsonRequiresRealTailWorkAndTheRequestedGeneration)
    {
        using namespace RVX;
        using Mode = RenderSceneGIRadianceMode;
        SampleReport report;
        report.width = 2560;
        report.height = 1440;
        report.sceneGIRequest = "diffuse";
        report.sceneGISamplingFlags = 320;
        report.presentedFrameSequence = report.submittedFrameSequence = 120;
        auto& d = report.renderDiagnostics;
        d.diffuseGIRequested = d.diffuseGICompleted = d.diffuseGIHistoryCommitted = true;
        d.diffuseGIFrameSequence = d.diffuseGIHistoryFrameSequence = 120;
        d.diffuseGIRays = 16;
        d.diffuseGIHits = 8;
        d.diffuseGITransmissionSegments = 2;
        auto& scene = d.sceneGI.emplace();
        scene.lightContentKey = 230;
        scene.materials = scene.indexBuffers = scene.directionalCount = 1;
        scene.receivers = 128;
        scene.lightEvaluations = 5;
        scene.shadowRays = 2;
        scene.shadowVisible = 1;
        auto& sampling = scene.sampling.emplace();
        sampling = {4, 320, 1, 64, 2, 126, 0, 0, 0};
        auto& gather = sampling.gather.emplace();
        gather = {2560, 1440, 1280, 180, 2, 8, 0, 0, 128, 0, 16, 0, 2, 128, 0};
        const auto json = [&]()
        {
            std::ostringstream stream;
            WriteSampleReportJson(stream, report);
            return stream.str();
        };
        const auto reject = [&]()
        {
            const auto text = json();
            EXPECT_EQ(text.find("\"sceneGI\""), std::string::npos);
            EXPECT_EQ(text.find("\"radianceCache\""), std::string::npos);
            EXPECT_EQ(text.find("\"diffuseGITransmissionSegments\""), std::string::npos);
        };
        report.sceneGIRadianceMode = Mode::Source;
        reject();
        auto& cache = sampling.radianceCache.emplace();
        for (const auto mode : {Mode::Source, Mode::Fill, Mode::Verify, Mode::Reuse})
        {
            report.sceneGIRadianceMode = mode;
            cache = {mode, 17, 0, 131072, 32, 6, 0, 0, mode == Mode::Source ? 0u : 6u,
                     0, 0, 0, 0, 0, 0, 0, 6, 0, 0, 0, 0};
            const std::string name = GetRenderSceneGIRadianceModeName(mode);
            const auto text = json();
            EXPECT_NE(text.find("\"sceneGIRadianceMode\": \"" + name + "\""), std::string::npos);
            EXPECT_NE(text.find("\"radianceCache\":{\"mode\":\"" + name + "\",\"generation\":17,\"sourceFrame\":0"),
                      std::string::npos);
            EXPECT_EQ(text.find("\"sceneGISurfaceMode\""), std::string::npos);
            EXPECT_EQ(text.find("\"surfaceCache\""), std::string::npos);
            ++cache.written;
            reject();
        }
        cache = {Mode::Reuse, 4294967297ULL, 112, 131072, 32, 6, 6, 3, 1, 1, 1, 1, 2, 1, 1, 1, 4, 1, 1, 1, 0};
        d.diffuseGIRays = gather.probeRays = 14;
        const auto warm = json();
        EXPECT_NE(warm.find("\"sceneGISamplingFlags\": 320,"), std::string::npos);
        EXPECT_EQ(warm.find("\"sceneGIAdaptiveMode\""), std::string::npos);
        EXPECT_EQ(warm.find("\"adaptive\""), std::string::npos);
        EXPECT_NE(warm.find("\"sampling\":{\"version\":4,\"flags\":320"), std::string::npos);
        EXPECT_NE(warm.find("\"diffuseGITransmissionSegments\": 2,"), std::string::npos);
        EXPECT_NE(warm.find("\"gather\":{\"width\":2560,\"height\":1440"), std::string::npos);
        EXPECT_NE(warm.find("\"radianceCache\":{\"mode\":\"reuse\",\"generation\":4294967297,\"sourceFrame\":112,"
                            "\"capacity\":131072,\"stride\":32,\"eligible\":6,\"queries\":6,\"hits\":3,\"written\":1,"
                            "\"collisions\":1,\"rejected\":1,\"overflow\":1,\"reused\":2,\"refreshed\":1,\"verified\":1,"
                            "\"highResiduals\":1,\"tailSegments\":4,\"keyMisses\":1,\"underfilled\":1,\"poisoned\":1,"
                            "\"failures\":0}"), std::string::npos);
        for (auto* value : {&cache.capacity, &cache.stride, &cache.eligible, &cache.queries, &cache.hits,
                            &cache.written, &cache.collisions, &cache.rejected, &cache.overflow, &cache.reused,
                            &cache.refreshed, &cache.verified, &cache.highResiduals, &cache.tailSegments,
                            &cache.keyMisses, &cache.underfilled, &cache.poisoned, &cache.failures})
        {
            ++*value;
            reject();
            --*value;
        }
        --cache.tailSegments;
        reject();
        ++cache.tailSegments;
        ++d.diffuseGITransmissionSegments;
        reject();
        --d.diffuseGITransmissionSegments;
        cache.generation = 0;
        reject();
        cache.generation = 17;
        for (const auto source : {0u, 111u, 120u, 121u})
        {
            cache.sourceFrame = source;
            reject();
        }
        cache.sourceFrame = 119;
        report.sceneGISamplingFlags = 64;
        reject();
        sampling.flags = report.sceneGISamplingFlags = 321;
        report.sceneGIRadianceMode = Mode::Verify;
        reject();
        cache.mode = Mode::Verify;
        cache.reused = cache.refreshed = 0;
        cache.verified = cache.hits;
        cache.written += 2;
        cache.tailSegments = 6;
        d.diffuseGIRays = gather.probeRays = 16;
        EXPECT_NE(json().find("\"radianceCache\":{\"mode\":\"verify\""), std::string::npos);
        report.sceneGISurfaceMode = Mode::Fill;
        reject();
        report.sceneGISurfaceMode = Mode::Disabled;
        report.sceneGIRadianceMode = Mode::Disabled;
        reject();
        sampling.version = 2;
        sampling.flags = report.sceneGISamplingFlags = 65;
        reject();
    }

    TEST(SampleCLIValidation, SceneGIAdaptiveJsonBindsThePreviousGuideAndPhysicalDonorDirections)
    {
        using namespace RVX;
        using Adaptive = RenderSceneGIAdaptiveMode;
        constexpr uint64 frame = 4294967297ULL;
        SampleReport report;
        report.width = 2560;
        report.height = 1440;
        report.sceneGIRequest = "diffuse";
        report.sceneGISamplingFlags = 577;
        report.sceneGIAdaptiveMode = Adaptive::Reuse;
        report.presentedFrameSequence = report.submittedFrameSequence = frame;
        auto& d = report.renderDiagnostics;
        d.postProcessActualExecution.historySampled = true;
        d.diffuseGIRequested = d.diffuseGICompleted = d.diffuseGIHistoryCommitted = d.diffuseGIHistorySampled = true;
        d.diffuseGIFrameSequence = d.diffuseGIHistoryFrameSequence = frame;
        d.diffuseGIRays = 38;
        d.diffuseGIHits = 37;
        d.diffuseGITransmissionSegments = 1;
        auto& scene = d.sceneGI.emplace();
        scene.lightContentKey = 230;
        scene.materials = scene.indexBuffers = scene.directionalCount = 1;
        scene.receivers = 160;
        scene.lightEvaluations = 36;
        scene.shadowRays = 2;
        scene.shadowVisible = 1;
        auto& sampling = scene.sampling.emplace();
        sampling = {5, 577, 1, 64, 30, 130, 0, 0, 0};
        auto& gather = sampling.gather.emplace();
        gather = {2560, 1440, 1280, 180, 2, 8, 32, 32, 128, 32, 10, 28, 2, 160, 0};
        const auto json = [&]()
        {
            std::ostringstream stream;
            WriteSampleReportJson(stream, report);
            return stream.str();
        };
        const auto reject = [&]()
        {
            const auto text = json();
            EXPECT_EQ(text.find("\"sceneGI\""), std::string::npos);
            EXPECT_EQ(text.find("\"adaptive\""), std::string::npos);
            EXPECT_EQ(text.find("\"diffuseGITransmissionSegments\""), std::string::npos);
        };
        reject();
        auto& a = sampling.adaptive.emplace();
        a = {Adaptive::Reuse, frame - 1, 8, 1, 1, 1, 1, 4, 2, 4, 1, 1, 2, 1, 2, 28, 0};
        const auto warm = json();
        EXPECT_NE(warm.find("\"sceneGISamplingFlags\": 577,"), std::string::npos);
        EXPECT_NE(warm.find("\"sceneGIAdaptiveMode\": \"reuse\""), std::string::npos);
        EXPECT_NE(warm.find("\"sampling\":{\"version\":5,\"flags\":577"), std::string::npos);
        EXPECT_NE(warm.find("\"tracedReceivers\":30,\"sharedReceivers\":130"), std::string::npos);
        EXPECT_NE(warm.find("\"fallbackReceivers\":32,\"plannedFallback\":32,\"gatheredReceivers\":128,"
                            "\"resolvedFallback\":32,\"probeRays\":10,\"fallbackRays\":28"), std::string::npos);
        EXPECT_NE(warm.find("\"adaptive\":{\"mode\":\"reuse\",\"sourceFrame\":4294967296,\"fullQuads\":8,"
                            "\"surfaceRejected\":1,\"materialRejected\":1,\"motionRejected\":1,\"historyRejected\":1,"
                            "\"plannedQuads\":4,\"plannedMasked\":2,\"testedQuads\":4,\"contactRejected\":1,"
                            "\"varianceRejected\":1,\"safeQuads\":2,\"safeMasked\":1,\"sharedQuads\":2,"
                            "\"physicalFallback\":28,\"failures\":0}"), std::string::npos);
        EXPECT_NE(warm.find("\"diffuseGITransmissionSegments\": 1,"), std::string::npos);
        EXPECT_EQ(warm.find("\"sceneGISurfaceMode\""), std::string::npos);
        EXPECT_EQ(warm.find("\"sceneGIRadianceMode\""), std::string::npos);
        d.postProcessActualExecution.historyResetReasons = RenderHistoryResetReason::SceneDiscontinuity;
        reject();
        d.postProcessActualExecution.historyResetReasons = RenderHistoryResetReason::None;
        for (auto* value : {&a.fullQuads, &a.surfaceRejected, &a.materialRejected, &a.motionRejected,
                            &a.historyRejected, &a.plannedQuads, &a.testedQuads, &a.contactRejected,
                            &a.varianceRejected, &a.safeQuads, &a.sharedQuads, &a.physicalFallback, &a.failures,
                            &sampling.tracedReceivers, &sampling.sharedReceivers, &gather.fallbackReceivers,
                            &gather.plannedFallback, &gather.resolvedFallback, &gather.fallbackRays, &d.diffuseGIRays})
        {
            ++*value;
            reject();
            --*value;
        }
        a.plannedMasked = 0;
        reject();
        a.plannedMasked = 4;
        reject();
        a.plannedMasked = 2;
        a.safeMasked = 3;
        reject();
        a.safeMasked = 1;
        a.historyRejected = std::numeric_limits<uint32>::max();
        reject();
        a.historyRejected = 1;
        for (const uint64 source : {uint64{0}, frame - 2, frame, frame + 1})
        {
            a.sourceFrame = source;
            reject();
        }
        a.sourceFrame = frame - 1;
        report.sceneGIAdaptiveMode = Adaptive::Observe;
        reject();
        report.sceneGIAdaptiveMode = Adaptive::Reuse;
        report.sceneGISamplingFlags = 65;
        reject();
        report.sceneGISamplingFlags = 577;
        // Eight probe directions and 28 fallback directions, not 32.
        gather.fallbackRays = 29;
        d.diffuseGIRays = 39;
        d.diffuseGIHits = 38;
        scene.lightEvaluations = 37;
        reject();
        scene.lightEvaluations = 36;
        gather.fallbackRays = 28u * 64u + scene.shadowRays + 1u;
        d.diffuseGIRays = gather.probeRays + gather.fallbackRays;
        d.diffuseGIHits = d.diffuseGIRays - 1;
        reject();
        sampling.flags = report.sceneGISamplingFlags = 576;
        a.mode = report.sceneGIAdaptiveMode = Adaptive::Observe;
        a.sharedQuads = 0;
        a.physicalFallback = gather.fallbackRays = 32;
        sampling.tracedReceivers = 34;
        sampling.sharedReceivers = 126;
        d.diffuseGIRays = 42;
        d.diffuseGIHits = 37;
        EXPECT_NE(json().find("\"adaptive\":{\"mode\":\"observe\",\"sourceFrame\":4294967296"), std::string::npos);
        a = {Adaptive::Observe, 0, 8, 1, 1, 1, 5, 0, 0, 0, 0, 0, 0, 0, 0, 32, 0};
        d.diffuseGIHistorySampled = false;
        d.postProcessActualExecution.historySampled = false;
        d.postProcessActualExecution.historyResetReasons = RenderHistoryResetReason::FirstFrame;
        EXPECT_NE(json().find("\"adaptive\":{\"mode\":\"observe\",\"sourceFrame\":0"), std::string::npos);
        sampling.flags = report.sceneGISamplingFlags = 64;
        sampling.version = 2;
        report.sceneGIAdaptiveMode = Adaptive::Disabled;
        reject();
        sampling.adaptive.reset();
        report.sceneGIAdaptiveMode = Adaptive::Reuse;
        reject();
    }

    TEST(SampleCLIValidation, SceneGIBenchmarkKeepsFinalExecutionSeparateFromVisualCapture)
    {
        RVX::SampleReport report;
        report.schemaVersion = RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        auto& d = report.renderDiagnostics;
        d.diffuseGIRequested = d.diffuseGICompleted = d.diffuseGIHistoryCommitted = true;
        d.diffuseGIFrameSequence = d.diffuseGIHistoryFrameSequence = 120;
        d.sceneGI.emplace();
        report.submittedFrameSequence = report.presentedFrameSequence = 120;
        const auto json = [&]()
        {
            std::ostringstream stream;
            RVX::WriteSampleReportJson(stream, report);
            return stream.str();
        };
        report.sceneGIExecutionReceipt = MakeSuccessfulRenderExecutionReceipt(120);
        EXPECT_EQ(json().find("\"sceneGIExecutionReceipt\""), std::string::npos);
        report.sceneGIRequest = "diffuse";
        const auto text = json();
        EXPECT_NE(text.find("\"sceneGIExecutionReceipt\": {"), std::string::npos);
        EXPECT_NE(text.find("\"visualContractReceipt\": null"), std::string::npos);
        report.sceneGIExecutionReceipt->frameIdentity.frameSequence = 119;
        EXPECT_EQ(json().find("\"sceneGIExecutionReceipt\""), std::string::npos);
        report.sceneGIExecutionReceipt->frameIdentity.frameSequence = 120;
        report.visualContractReceipt.emplace();
        EXPECT_EQ(json().find("\"sceneGIExecutionReceipt\""), std::string::npos);
    }

    TEST(SampleCLIValidation, RoomGIReportsIndependentEnvironmentHistoryOnlyForLayeredCapture)
    {
        RVX::SampleReport report;
        auto& diagnostics = report.renderDiagnostics;
        diagnostics.diffuseGIHistoryFrameSequence = 120;
        diagnostics.diffuseGIHistoryCommitted = true;
        std::ostringstream ordinary;
        RVX::WriteSampleReportJson(ordinary, report);
        EXPECT_EQ(ordinary.str().find("\"diffuseGIEnvironmentHistoryFrameSequence\""), std::string::npos);

        diagnostics.diffuseGIEnvironmentHistoryFrameSequence = 120;
        diagnostics.diffuseGIEnvironmentHistorySampled = true;
        diagnostics.diffuseGIEnvironmentHistoryCommitted = true;
        std::ostringstream layered;
        RVX::WriteSampleReportJson(layered, report);
        const auto json = layered.str();
        EXPECT_NE(json.find("\"diffuseGIHistoryFrameSequence\": 120"), std::string::npos);
        EXPECT_NE(json.find("\"diffuseGIHistorySampled\": false"), std::string::npos);
        EXPECT_NE(json.find("\"diffuseGIEnvironmentHistoryFrameSequence\": 120"), std::string::npos);
        EXPECT_NE(json.find("\"diffuseGIEnvironmentHistorySampled\": true"), std::string::npos);
        EXPECT_NE(json.find("\"diffuseGIEnvironmentHistoryCommitted\": true"), std::string::npos);
    }

    TEST(SampleCLIValidation, RoomGIPointBounceRequiresExplicitStaticRawExposureCapture)
    {
        using Args = std::vector<const char*>;
        const Args recipe{
            "samples", "--sample", "authored-living-room", "--backend", "dx12",
            "--runtime-only-composition", "--cooked-shader-root", "Shaders",
            "--pipeline", "deferred", "--render-path", "direct", "--quality", "high", "--view", "hero",
            "--smoke", "--frames", "120", "--capture-tick", "120", "--fixed-delta", "0.0166666666666667",
            "--wait-ready", "--width", "2560", "--height", "1440", "--screenshot", "raw.ppm",
            "--report", "raw.json", "--diagnostics", "--validation", "--showcase-profile", "cinematic",
            "--exposure-qualification-probe", "--room-gi", "--room-gi-seed", "2603",
            "--room-gi-view", "raw", "--room-exposure-ev100", "1", "--room-gi-point", "20"};
        const auto parse = [](const Args& args)
        {
            RVX::SampleRunnerCLIOptions options;
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, nullptr);
        };
        Args coneOnly(recipe.begin(), recipe.end() - 2);
        coneOnly.push_back("--room-gi-point-cone");
        EXPECT_FALSE(parse(coneOnly));
        auto coneFirst = recipe;
        coneFirst.insert(coneFirst.begin() + 1, "--room-gi-point-cone");
        RVX::SampleRunnerCLIOptions withCone;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(static_cast<int>(coneFirst.size()), coneFirst.data(), withCone, nullptr));
        ASSERT_TRUE(withCone.roomPointBounce);
        EXPECT_TRUE(withCone.roomPointBounce->sampleLightCone);
        coneFirst.push_back("--room-gi-point-cone");
        EXPECT_FALSE(parse(coneFirst));
        EXPECT_TRUE(parse(Args(recipe.begin(), recipe.end() - 2))); // Ordinary Raw capture.
        for (const char* mode : {"off", "20", "40", "moved"})
        {
            auto args = recipe;
            args.back() = mode;
            for (bool cone : {false, true})
            {
                if (cone) args.push_back("--room-gi-point-cone");
                RVX::SampleRunnerCLIOptions parsed;
                ASSERT_TRUE(RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), parsed, nullptr)) << mode;
                ASSERT_TRUE(parsed.roomPointBounce);
                EXPECT_EQ(parsed.roomPointBounce->sampleLightCone, cone);
                EXPECT_EQ(parsed.roomPointBounce->name, mode);
            }
        }
        const auto change = [&](std::string_view key, const char* value, bool accepted = false)
        {
            auto args = recipe;
            const auto it = std::find_if(args.begin(), args.end(),
                [key](const char* arg) { return arg == key; });
            ASSERT_NE(it, args.end());
            if (value)
                *(it + 1) = value;
            else
                args.erase(it, it + (std::string_view(*(it + 1)).starts_with("--") ? 1 : 2));
            EXPECT_EQ(parse(args), accepted) << key << " " << (value ? value : "(omitted)");
        };
        change("--room-gi-seed", "42131", true);
        for (const char* key : {"--room-gi", "--room-gi-seed", "--room-exposure-ev100", "--room-gi-view",
                                "--render-path", "--exposure-qualification-probe", "--validation", "--diagnostics",
                                "--showcase-profile", "--pipeline", "--quality", "--view", "--backend",
                                "--smoke", "--wait-ready", "--frames", "--capture-tick", "--screenshot", "--report"})
            change(key, nullptr);
        for (const char* mode : {"", "0", "20.0", "020", "40cd", "Moved", "red", "-1"})
            change("--room-gi-point", mode);
        for (const char* view : {"beauty", "history", "spatial", "residual", "specular", "raster-diffuse"})
            change("--room-gi-view", view);
        change("--room-gi-seed", "0");
        change("--room-exposure-ev100", "1.5");
        change("--sample", "bistro-showcase");
        change("--backend", "vulkan");
        change("--backend", "auto");
        change("--view", "play");
        change("--pipeline", "forward-plus");
        change("--showcase-profile", "realtime");
        change("--quality", "ultra");
        change("--render-path", "gpu-driven");
        change("--width", "1280");
        change("--height", "720");
        change("--frames", "360");
        change("--capture-tick", "360");
        EXPECT_FALSE(parse(Args(recipe.begin(), recipe.end() - 1)));
        const auto rejectExtra = [&](Args extra)
        {
            auto args = recipe;
            args.insert(args.end(), extra.begin(), extra.end());
            EXPECT_FALSE(parse(args)) << extra.front();
        };
        for (const char* flag : {"--showcase-tour", "--deterministic-orbit", "--room-gi-ssr",
                                 "--room-global-ibl", "--deferred-instancing", "--no-validation",
                                 "--gpu-scene-culling-qualification", "--direct-opaque-raster-readback-qualification",
                                 "--ambient-occlusion-qualification-probe", "--hiz-reflection-qualification-probe",
                                 "--toon-outline-qualification-probe", "--translucency-qualification-probe"})
            rejectExtra({flag});
        rejectExtra({"--room-gi"});
        rejectExtra({"--room-gi-point", "20"});
        rejectExtra({"--room-gi-point", "off"});
        rejectExtra({"--room-gi-view", "raw"});
        rejectExtra({"--pixel-probe", "2", "3"});
        rejectExtra({"--capture-window", "8"});
        rejectExtra({"--instancing", "disabled"});
        rejectExtra({"--benchmark-frame-series", "bench.json"});
        rejectExtra({"--qualification-bundle", "evidence"});
    }

    TEST(SampleCLIValidation, PointBounceRequiresMatchingLightHistoryAndExposureAfterDelayedReadback)
    {
        constexpr RVX::uint64 target = 149;
        RVX::SampleRenderDiagnostics d;
        d.lastPresentedFrameSequence = RVX::DiagnosticValue<RVX::uint64>::Available(target);
        d.postProcessActualExecution = MakeQualifiedPostProcessActualExecution(target);
        auto& post = d.postProcessActualExecution;
        post.targetEV100 = post.adaptedEV100 = 1.0f;
        d.diffuseGIRequested = d.diffuseGICompleted = true;
        d.diffuseGIHistorySampled = d.diffuseGIHistoryCommitted = true;
        d.diffuseGIFrameSequence = d.diffuseGIHistoryFrameSequence = target - 1;
        d.diffuseGIRays = 160;
        d.diffuseGIHits = 100;
        d.localLightingAvailable = true;
        d.renderSceneLightCount = d.renderSceneValueLightCount = 1;
        d.pointLightRequestedCount = d.pointLightAdmittedCount = 1;
        auto requested = RVX::RVX_ROOM_POINT_BOUNCE_MODES[0];
        const auto accepted = [&]
        {
            return RVX::HasSamplePointBounceCaptureEvidence(d, requested, target);
        };
        auto& p = d.pointBounce.emplace();
        p.frameSequence = target - 1;
        p.lightId = 77;
        p.lightPosition = RVX::Vec3(1.05f, 2.32f, -3.45f);
        p.lightColor = RVX::Vec3(1.0f);
        p.range = 0.34f;
        p.receiverPixels = 10;
        p.samplesPerPixel = 4;
        p.primaryRays = 40;
        p.visibilityRays = 2;
        p.globalReceiverPixels = 40;
        p.reusedRays = 40;
        p.globalReusedRays = 160;
        p.diffuseFirstHits = 2;
        p.globalDiffuseFirstHits = 5;
        p.globalVisibilityRays = 5;
        p.globalUnsupportedRays = 1; // Only receiver paths must be fully supported.
        EXPECT_FALSE(accepted());
        d.diffuseGIFrameSequence = target;
        p.frameSequence = target;
        EXPECT_FALSE(accepted());
        d.diffuseGIHistoryFrameSequence = target;
        post.exposureProbeReady = false;
        EXPECT_FALSE(accepted());
        post.exposureProbeReady = true;
        ASSERT_TRUE(accepted());
        EXPECT_FALSE(RVX::HasSamplePointBounceCaptureEvidence(d, RVX::RVX_ROOM_POINT_BOUNCE_MODES[1], target));
        p.frameSequence = target + 1;
        EXPECT_FALSE(accepted());
        p.frameSequence = target;
        post.adaptedEV100 = 2.0f;
        EXPECT_FALSE(accepted());
        post.adaptedEV100 = 1.0f;
        for (auto* count : {&p.directRays, &p.unsupportedRays, &p.litSurfacePixels,
                            &d.diffuseGIInvalidSamples, &d.litReflectionRays, &d.pointLightOverflowCount})
        {
            *count = 1;
            EXPECT_FALSE(accepted());
            *count = 0;
        }
        p.meanDirectRadiance.x = 0.01f;
        EXPECT_FALSE(accepted());
        p.meanDirectRadiance.x = 0;
        d.pointLightAdmittedCount = 0;
        EXPECT_FALSE(accepted());
        d.pointLightAdmittedCount = 1;
        ASSERT_TRUE(accepted());
        p.receiverPixels = p.primaryRays = p.visibilityRays = 0;
        EXPECT_FALSE(accepted()); // An empty warmup cannot qualify a capture.
        p.receiverPixels = 10;
        p.primaryRays = 40;
        p.visibilityRays = 2;
        d.diffuseGIHits = 4;
        EXPECT_FALSE(accepted());
        d.diffuseGIHits = 100;
        ASSERT_TRUE(accepted());
        requested.sampleLightCone = true;
        EXPECT_FALSE(accepted()); // Stale cosine readback on a cone request.
        p.sampleLightCone = true;
        EXPECT_FALSE(accepted()); // A mode bit alone cannot prove cone traces in this ROI.
        p.coneRays = 40;
        p.reusedRays = 0;
        p.globalConeRays = 100;
        p.globalReusedRays = 20;
        p.globalZeroSamples = 40;
        d.diffuseGIHits = 4; // Additional first hits can raise visibility above the base GI hit count.
        ASSERT_TRUE(accepted());
        --p.coneRays;
        ++p.zeroSamples;
        EXPECT_FALSE(accepted()); // The entire lamp is above the fixed receiver's tangent plane.
        ++p.coneRays;
        --p.zeroSamples;
        p.frameSequence = target - 1;
        EXPECT_FALSE(accepted());
        p.frameSequence = target;
        requested.sampleLightCone = false;
        EXPECT_FALSE(accepted());
        requested.sampleLightCone = true;
        p.globalZeroSamples = 39;
        EXPECT_FALSE(accepted());
        p.globalZeroSamples = 41;
        p.globalReusedRays = 19;
        EXPECT_FALSE(accepted()); // Reuse selects all four rays at one receiver.
        p.globalZeroSamples = 40;
        p.globalReusedRays = 20;
        p.diffuseFirstHits = 3; // Global and ROI bounds hold but 3 outside rays have only 2 hits.
        EXPECT_FALSE(accepted());
        p.diffuseFirstHits = 2;
        p.globalConeRays = 40;
        p.globalReusedRays = 80;
        p.globalDiffuseFirstHits = 7; // Five outside hits must come from the four base hits.
        EXPECT_FALSE(accepted());
        p.globalDiffuseFirstHits = 5;
        ASSERT_TRUE(accepted());
        p.meanIndirectRadiance.x = 0.01f;
        EXPECT_FALSE(accepted());
        p.meanIndirectRadiance.x = 0;
        p.globalReceiverPixels = 0;
        EXPECT_FALSE(accepted());
        p.globalReceiverPixels = 40;
        ASSERT_TRUE(accepted());
        d.pointBounce.reset();
        EXPECT_FALSE(accepted());
    }

    TEST(SampleCLIValidation, PointBounceReportPreservesExplicitZeroControlAndNumericPrecision)
    {
        RVX::SampleReport report;
        const auto serialize = [&]
        {
            std::ostringstream json;
            RVX::WriteSampleReportJson(json, report);
            return json.str();
        };
        auto& point = report.renderDiagnostics.pointBounce.emplace();
        point.lightId = std::numeric_limits<RVX::uint64>::max();
        point.meanTotalRadiance.x = 0.123456791f;
        point.lightRightDistance = -0.25f;
        EXPECT_EQ(serialize().find("\"pointBounce\""), std::string::npos);
        report.roomPointBounce = RVX::RVX_ROOM_POINT_BOUNCE_MODES[0];
        const auto json = serialize();
        EXPECT_NE(json.find("\"pointBounce\": {\"requested\": \"off\""), std::string::npos);
        EXPECT_NE(json.find("\"lightId\": \"18446744073709551615\""), std::string::npos);
        EXPECT_NE(json.find("\"candela\": 0,"), std::string::npos);
        EXPECT_NE(json.find("\"outsideRightRays\": 0,"), std::string::npos);
        EXPECT_NE(json.find("\"lightRightDistance\": -0.25,"), std::string::npos);
        EXPECT_NE(json.find("\"meanTotalRadiance\": [0.12345679"), std::string::npos);
        EXPECT_NE(json.find("\"sampling\": \"cosine\""), std::string::npos);
        report.roomPointBounce->sampleLightCone = true;
        EXPECT_EQ(serialize().find("\"pointBounce\""), std::string::npos);
        point.sampleLightCone = true;
        point.globalReceiverPixels = 37;
        point.coneRays = 16;
        const auto cone = serialize();
        EXPECT_NE(cone.find("\"sampling\": \"cone\""), std::string::npos);
        EXPECT_NE(cone.find("\"globalReceiverPixels\": 37,"), std::string::npos);
        EXPECT_NE(cone.find("\"coneRays\": 16,"), std::string::npos);
        EXPECT_NE(cone.find("\"globalDiffuseFirstHits\": 0,"), std::string::npos);
        report.renderDiagnostics.pointBounce.reset();
        EXPECT_EQ(serialize().find("\"pointBounce\""), std::string::npos);
    }

    TEST(SampleCLIValidation, RenderBudgetRequiresOnePositiveIntegerAndIsOptIn)
    {
        const auto parse = [](std::initializer_list<const char*> extra, RVX::SampleRunnerCLIOptions& output)
        {
            std::vector<const char*> args{"samples", "--sample", "authored-living-room", "--backend", "dx12"};
            args.insert(args.end(), extra.begin(), extra.end());
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), output, nullptr);
        };
        RVX::SampleRunnerCLIOptions stock;
        ASSERT_TRUE(parse({}, stock));
        EXPECT_FALSE(stock.renderBudgetMiB);
        RVX::SampleRunnerCLIOptions charged;
        ASSERT_TRUE(parse({"--render-budget-mib", "4096"}, charged));
        EXPECT_EQ(charged.renderBudgetMiB.value_or(0), 4096u);
        for (const char* invalid : {"", "-1", "0", "1.5", "1MB", "4294967296"})
        {
            RVX::SampleRunnerCLIOptions options;
            EXPECT_FALSE(parse({"--render-budget-mib", invalid}, options)) << invalid;
        }
        RVX::SampleRunnerCLIOptions duplicate;
        EXPECT_FALSE(parse({"--render-budget-mib", "128", "--render-budget-mib", "129"}, duplicate));
    }

    TEST(SampleCLIValidation, RenderBudgetSeparatesFrameAccountingFromTeardown)
    {
        RVX::SampleReport report;
        std::ostringstream stock;
        RVX::WriteSampleReportJson(stock, report);
        EXPECT_EQ(stock.str().find("\"workBudget\""), std::string::npos);
        EXPECT_EQ(stock.str().find("\"shutdownWorkBudget\""), std::string::npos);
        EXPECT_EQ(stock.str().find("\"gpuSceneBudget\""), std::string::npos);
        auto& work = report.renderDiagnostics.workBudget;
        work.enabled = true;
        work.queriedDeviceUploads = 4;
        work.accounting.peakDevice = 300u;
        work.accounting.used.resident = 300u;
        work.accounting.byClass[static_cast<size_t>(RVX::RenderWorkClass::Shadow)].resident = 236u;
        report.renderDiagnostics.gpuSceneBudget.residentBytes = 64u;
        work.accounting.byClass[static_cast<size_t>(RVX::RenderWorkClass::Geometry)].resident = 64u;
        auto& teardown = report.renderDiagnostics.shutdownWorkBudget;
        teardown.enabled = true;
        teardown.accounting.peakDevice = 300u;
        std::ostringstream charged;
        RVX::WriteSampleReportJson(charged, report);
        const auto json = charged.str();
        const auto frame = json.find("\"workBudget\"");
        const auto end = json.find("\"shutdownWorkBudget\"");
        ASSERT_NE(frame, std::string::npos);
        ASSERT_NE(end, std::string::npos);
        EXPECT_LT(frame, end);
        EXPECT_LT(json.find("\"resident\":300", frame), end);
        EXPECT_LT(json.find("\"queriedDeviceUploads\":4", frame), end);
        EXPECT_EQ(json.find("\"resident\":300", end), std::string::npos);
        EXPECT_NE(json.find("\"peakDevice\":300", end), std::string::npos);
        EXPECT_NE(json.find("\"gpuSceneBudget\": {\"residentBytes\":64"), std::string::npos);
    }

    TEST(SampleCLIValidation, RoomGIHistoryWindowRequiresFixedNativeBackendRecipe)
    {
        const std::vector<const char*> recipe{
            "samples", "--sample", "authored-living-room", "--backend", "dx12",
            "--showcase-profile", "cinematic", "--view", "hero", "--pipeline", "deferred",
            "--quality", "high", "--render-path", "direct", "--width", "2560", "--height", "1440",
            "--smoke", "--wait-ready", "--frames", "120", "--capture-tick", "120",
            "--screenshot", "history.ppm", "--room-gi", "--room-gi-view", "history"};
        const auto parse = [](const std::vector<const char*>& args, RVX::SampleRunnerCLIOptions& options)
        {
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, nullptr);
        };
        RVX::SampleRunnerCLIOptions single;
        EXPECT_TRUE(parse(recipe, single));
        EXPECT_EQ(1u, single.captureWindow);
        for (const char* count : {"2", "8", "32"})
        {
            auto args = recipe;
            args.insert(args.end(), {"--capture-window", count});
            if (std::string_view(count) == "8")
                args.insert(args.end(), {"--room-gi-seed", "2603", "--room-exposure-ev100", "1"});
            RVX::SampleRunnerCLIOptions options;
            EXPECT_TRUE(parse(args, options)) << count;
            EXPECT_EQ(std::to_string(options.captureWindow), count);
            EXPECT_TRUE(options.roomGI);
            EXPECT_FALSE(options.roomGISsr);
            EXPECT_EQ(RVX::RenderDiffuseGIDiagnosticView::TemporalDiffuse, options.roomGIView);
            EXPECT_EQ(2603u, options.roomGISeed.value_or(0));
            EXPECT_FLOAT_EQ(1.0f, options.roomExposureEV100.value_or(0.0f));
            const auto backend = std::find_if(args.begin(), args.end(),
                [](const char* arg) { return std::string_view(arg) == "--backend"; });
            ASSERT_NE(backend, args.end());
            *(backend + 1) = "vulkan";
            RVX::SampleRunnerCLIOptions vulkan;
            ASSERT_TRUE(parse(args, vulkan)) << count;
            EXPECT_EQ(RVX::RHIBackendType::Vulkan, vulkan.common.backend);
            EXPECT_EQ(options.captureWindow, vulkan.captureWindow);
            EXPECT_EQ(options.roomGISeed, vulkan.roomGISeed);
            EXPECT_EQ(options.roomExposureEV100, vulkan.roomExposureEV100);
            EXPECT_EQ(RVX::RenderDiffuseGIDiagnosticView::TemporalDiffuse, vulkan.roomGIView);
            EXPECT_TRUE(vulkan.roomGI);
            EXPECT_FALSE(vulkan.roomGISsr);
            args.push_back("--room-gi-ssr");
            RVX::SampleRunnerCLIOptions conflicting;
            EXPECT_FALSE(parse(args, conflicting));
        }
        const auto reject = [&](const char* key, const char* value = nullptr)
        {
            auto args = recipe;
            args.insert(args.end(), {"--capture-window", "8"});
            const auto option = std::find_if(args.begin(), args.end(),
                [key](const char* arg) { return std::string_view(arg) == key; });
            if (option != args.end())
                *(option + 1) = value;
            else
            {
                args.push_back(key);
                if (value)
                    args.push_back(value);
            }
            RVX::SampleRunnerCLIOptions options;
            EXPECT_FALSE(parse(args, options)) << key << " " << (value ? value : "");
        };
        for (const char* view : {"beauty", "raw", "spatial", "raster-diffuse", "specular", "residual"})
            reject("--room-gi-view", view);
        reject("--sample", "bistro-showcase");
        reject("--backend", "metal");
        reject("--backend", "auto");
        reject("--showcase-profile", "realtime");
        reject("--view", "play");
        reject("--pipeline", "forward-plus");
        reject("--quality", "ultra");
        reject("--render-path", "gpu-driven");
        reject("--render-path", "auto");
        reject("--width", "1280");
        reject("--height", "720");
        reject("--room-gi-ssr");
        reject("--room-gi-seed", "0");
        reject("--room-exposure-ev100", "nan");
        auto secondSeed = recipe;
        secondSeed.insert(secondSeed.end(), {"--capture-window", "8",
            "--room-gi-seed", "2604", "--room-exposure-ev100", "1.5"});
        RVX::SampleRunnerCLIOptions seeded;
        ASSERT_TRUE(parse(secondSeed, seeded));
        EXPECT_EQ(2604u, seeded.roomGISeed.value_or(0));
        EXPECT_FLOAT_EQ(1.5f, seeded.roomExposureEV100.value_or(0.0f));
        reject("--showcase-tour");
        reject("--deterministic-orbit");
        reject("--deferred-instancing");
        reject("--instancing", "disabled");
        reject("--instancing", "auto");
        reject("--qualification-bundle", "evidence");
        reject("--benchmark-frame-series", "perf.json");
        reject("--exposure-qualification-probe");
    }

    TEST(SampleCLIValidation, CaptureWindowRequiresExplicitConsecutiveShowcaseFrames)
    {
        const auto parse = [](std::initializer_list<const char*> extra, RVX::SampleRunnerCLIOptions& result)
        {
            std::vector<const char*> args{"samples", "--backend", "dx12", "--sample", "bistro-showcase", "--showcase-profile",
                "realtime", "--view", "street", "--smoke", "--wait-ready", "--frames", "120",
                "--capture-tick", "120", "--screenshot", "street.ppm"};
            args.insert(args.end(), extra.begin(), extra.end());
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), result, nullptr);
        };
        RVX::SampleRunnerCLIOptions single;
        ASSERT_TRUE(parse({}, single));
        EXPECT_EQ(1u, single.captureWindow);
        RVX::SampleRunnerCLIOptions pair;
        ASSERT_TRUE(parse({"--capture-window", "2"}, pair));
        EXPECT_EQ(2u, pair.captureWindow);
        EXPECT_EQ(120u, pair.captureTick);
        EXPECT_EQ("street.ppm", pair.common.screenshotPath);
        RVX::SampleRunnerCLIOptions moving;
        ASSERT_TRUE(parse({"--capture-window", "32", "--showcase-tour"}, moving));
        EXPECT_EQ(32u, moving.captureWindow);
        EXPECT_TRUE(moving.showcaseTour);
        for (const char* invalid : {"0", "1", "33", "-2", "2.5", "4x", "4294967296"})
        {
            RVX::SampleRunnerCLIOptions result;
            EXPECT_FALSE(parse({"--capture-window", invalid}, result)) << invalid;
        }
        const auto reject = [&](std::initializer_list<const char*> extra)
        {
            RVX::SampleRunnerCLIOptions result;
            EXPECT_FALSE(parse(extra, result));
        };
        reject({"--capture-window", "4", "--capture-window", "4"});
        reject({"--capture-window", "4", "--width", "1280"});
        reject({"--capture-window", "4", "--height", "720"});
        reject({"--capture-window", "4", "--pixel-probe", "2", "3"});
        reject({"--capture-window", "4", "--exposure-qualification-probe"});
        reject({"--capture-window", "4", "--qualification-bundle", "evidence"});
        reject({"--capture-window", "4", "--benchmark-frame-series", "perf.json"});
        reject({"--capture-window", "4", "--lifetime-report", "lifetime.json"});
        reject({"--capture-window", "4", "--room-gi-view", "beauty"});
    }

    TEST(SampleCLIValidation, CaptureWindowRejectsMissingOptionsWrongScopeAndUnlistedEndTick)
    {
        const auto parse = [](std::initializer_list<const char*> args)
        {
            RVX::SampleRunnerCLIOptions options;
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.begin(), options, nullptr);
        };
        EXPECT_FALSE(parse({"samples", "--backend", "dx12", "--sample", "bistro-showcase", "--smoke", "--wait-ready",
            "--frames", "120", "--capture-tick", "120", "--screenshot", "a.ppm", "--capture-window", "3"}));
        EXPECT_FALSE(parse({"samples", "--backend", "dx12", "--sample", "authored-living-room", "--showcase-profile", "cinematic",
            "--smoke", "--wait-ready", "--frames", "120", "--capture-tick", "120", "--screenshot", "a.ppm",
            "--capture-window", "3"}));
        EXPECT_FALSE(parse({"samples", "--backend", "dx12", "--sample", "bistro-showcase", "--showcase-profile", "realtime",
            "--smoke", "--wait-ready", "--frames", "4", "--capture-tick", "4", "--screenshot", "a.ppm",
            "--capture-window", "5"}));
        EXPECT_FALSE(parse({"samples", "--backend", "dx12", "--sample", "bistro-showcase", "--showcase-profile", "realtime",
            "--smoke", "--frames", "120", "--capture-tick", "120", "--screenshot", "a.ppm",
            "--capture-window", "3"}));
        EXPECT_FALSE(parse({"samples", "--backend", "dx12", "--sample", "bistro-showcase", "--showcase-profile", "realtime",
            "--smoke", "--wait-ready", "--frames", "120", "--screenshot", "a.ppm", "--capture-window", "3"}));
        EXPECT_FALSE(parse({"samples", "--backend", "dx12", "--sample", "bistro-showcase", "--showcase-profile", "realtime",
            "--smoke", "--wait-ready", "--frames", "121", "--capture-tick", "120", "--screenshot", "a.ppm",
            "--capture-window", "3"}));
        EXPECT_FALSE(parse({"samples", "--backend", "dx12", "--sample", "bistro-showcase", "--showcase-profile", "realtime",
            "--smoke", "--wait-ready", "--capture-tick", "8", "--screenshot", "a.ppm", "--capture-window", "3"}));
        EXPECT_FALSE(parse({"samples", "--backend", "dx12", "--sample", "bistro-showcase", "--showcase-profile", "realtime",
            "--wait-ready", "--frames", "120", "--capture-tick", "120", "--screenshot", "a.ppm", "--capture-window", "3"}));
        EXPECT_FALSE(parse({"samples", "--backend", "dx12", "--sample", "bistro-showcase", "--showcase-profile", "realtime",
            "--smoke", "--wait-ready", "--frames", "120", "--capture-tick", "120", "--capture-window", "3"}));

        RVX::SampleScenarioManifest manifest;
        manifest.id = "bistro-showcase";
        manifest.defaultRecipe = RVX::SamplePipelineRecipe::DeferredQuality;
        manifest.defaultQualityProfile = RVX::SampleQualityTier::High;
        manifest.fixedTime = {1u, 60u, 17u};
        RVX::SampleCameraBookmark bookmark;
        bookmark.id = "street";
        bookmark.position = {0.0f, 1.0f, 4.0f};
        bookmark.target = {0.0f, 1.0f, 0.0f};
        manifest.cameraBookmarks.push_back(bookmark);
        manifest.captureTicks = {120};
        manifest.visualContractVersion = 1;
        for (const char* tick : {"119", "120"})
        {
            const char* args[] = {"samples", "--backend", "dx12", "--sample", "bistro-showcase", "--showcase-profile", "realtime",
                "--view", "street", "--smoke", "--wait-ready", "--frames", tick, "--capture-tick", tick,
                "--screenshot", "a.ppm", "--capture-window", "8"};
            RVX::SampleRunnerCLIOptions options;
            std::string error;
            ASSERT_TRUE(RVX::ParseSampleRunnerCLI(static_cast<int>(std::size(args)), args, options, &error))
                << error;
            EXPECT_EQ(std::string_view(tick) == "120",
                      RVX::SampleRunnerTestAccess::ResolveManifestContract(manifest, options, error)) << error;
        }
    }

    TEST(SampleCLIValidation, RoomGlobalIBLRequiresTheFixedRealtimeRoomWithoutGIExperiments)
    {
        const auto parse = [](std::initializer_list<const char*> extra,
                              RVX::SampleRunnerCLIOptions& options)
        {
            std::vector<const char*> args{"samples", "--sample", "authored-living-room",
                "--showcase-profile", "realtime", "--room-global-ibl"};
            args.insert(args.end(), extra.begin(), extra.end());
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, nullptr);
        };
        RVX::SampleRunnerCLIOptions comparison;
        ASSERT_TRUE(parse({"--pipeline", "deferred", "--view", "hero",
                           "--quality", "ultra", "--room-exposure-ev100", "1.5"}, comparison));
        EXPECT_TRUE(comparison.roomGlobalIBL);
        EXPECT_FALSE(comparison.roomGI);
        EXPECT_FALSE(comparison.roomGISsr);
        EXPECT_EQ(comparison.qualityTier, RVX::SampleQualityTier::Ultra);
        EXPECT_EQ(comparison.roomExposureEV100, 1.5f);
        EXPECT_EQ(comparison.viewBookmarkId, "hero");
        RVX::SampleRunnerCLIOptions defaults;
        ASSERT_TRUE(parse({}, defaults));
        EXPECT_TRUE(defaults.roomGlobalIBL);
        EXPECT_EQ(defaults.pipelineRecipe, RVX::SamplePipelineRecipe::DeferredQuality);

        const auto reject = [&](std::initializer_list<const char*> extra)
        {
            RVX::SampleRunnerCLIOptions invalid;
            EXPECT_FALSE(parse(extra, invalid));
        };
        reject({"--showcase-tour"});
        reject({"--deterministic-orbit"});
        reject({"--ambient-occlusion-qualification-probe"});
        reject({"--view", "walkthrough"});
        reject({"--pipeline", "forward-plus"});
        reject({"--room-gi"});
        reject({"--room-gi-ssr"});
        reject({"--room-gi-seed", "42"});
        reject({"--room-gi-view", "beauty"});
        reject({"--room-gi-view", "raw"});
        reject({"--room-global-ibl"});

        const auto parseOther = [](std::initializer_list<const char*> args)
        {
            RVX::SampleRunnerCLIOptions options;
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.begin(), options, nullptr);
        };
        EXPECT_FALSE(parseOther({"samples", "--sample", "authored-living-room", "--room-global-ibl"}));
        EXPECT_FALSE(parseOther({"samples", "--sample", "authored-living-room",
                                 "--showcase-profile", "cinematic", "--room-global-ibl"}));
        EXPECT_FALSE(parseOther({"samples", "--sample", "bistro-showcase",
                                 "--showcase-profile", "realtime", "--room-global-ibl"}));
        const char* args[]{"samples", "--sample", "authored-living-room",
                           "--showcase-profile", "realtime", "--view", "hero"};
        RVX::SampleRunnerCLIOptions ordinary;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(static_cast<int>(std::size(args)), args, ordinary, nullptr));
        EXPECT_FALSE(ordinary.roomGlobalIBL);
        EXPECT_FALSE(ordinary.roomGI);
    }

    TEST(SampleCLIValidation, RoomGlobalIBLReportsExplicitIntentAndRejectsStaleLocalEvidence)
    {
        RVX::SampleReport report;
        report.showcaseProfile = RVX::SampleShowcaseProfile::Realtime;
        report.presentedFrameSequence = 47;
        auto& diagnostics = report.renderDiagnostics;
        diagnostics.textureIBLEnabled = true;
        diagnostics.lastPresentedFrameSequence = RVX::DiagnosticValue<RVX::uint64>::Available(47);
        std::ostringstream ordinary;
        RVX::WriteSampleReportJson(ordinary, report);
        EXPECT_EQ(ordinary.str().find("\"roomGlobalIBL\""), std::string::npos);
        EXPECT_EQ(ordinary.str().find("\"localIrradiance\""), std::string::npos);

        report.roomGlobalIBL = true;
        std::ostringstream control;
        RVX::WriteSampleReportJson(control, report);
        EXPECT_NE(control.str().find("\"roomGlobalIBL\": true"), std::string::npos);
        EXPECT_NE(control.str().find("\"localIrradiance\": {\"requested\": false, \"inputsReady\": false, "
                                     "\"executedFrame\": 0, \"presentedFrame\": 0}"), std::string::npos);
        EXPECT_TRUE(RVX::HasSamplePresentedRoomGlobalIBL(diagnostics, 47));
        EXPECT_FALSE(RVX::HasSamplePresentedRoomGlobalIBL(diagnostics, 46));
        EXPECT_FALSE(RVX::HasSamplePresentedRoomGlobalIBL(diagnostics, 0));
        diagnostics.textureIBLEnabled = false;
        EXPECT_FALSE(RVX::HasSamplePresentedRoomGlobalIBL(diagnostics, 47));
        diagnostics.textureIBLEnabled = true;
        diagnostics.diffuseGIRequested = true;
        EXPECT_FALSE(RVX::HasSamplePresentedRoomGlobalIBL(diagnostics, 47));
        diagnostics.diffuseGIRequested = false;
        diagnostics.localIrradianceExecutedFrame = 46;
        EXPECT_FALSE(RVX::HasSamplePresentedRoomGlobalIBL(diagnostics, 47));
        diagnostics.localIrradianceExecutedFrame = 0;
        diagnostics.localIrradiancePresentedFrame = 47;
        EXPECT_FALSE(RVX::HasSamplePresentedRoomGlobalIBL(diagnostics, 47));
        diagnostics.localIrradiancePresentedFrame = 0;
        diagnostics.localIrradianceReady = true;
        EXPECT_FALSE(RVX::HasSamplePresentedRoomGlobalIBL(diagnostics, 47));
        diagnostics.localIrradianceReady = false;
        diagnostics.localIrradianceRequested = true;
        EXPECT_FALSE(RVX::HasSamplePresentedRoomGlobalIBL(diagnostics, 47));
    }

    TEST(SampleCLIValidation, ShowcaseCinematicRoomKeepsIncidentLitReflectionsAtStaticBookmark)
    {
        const char* args[]{"samples", "--sample", "authored-living-room", "--view", "hero",
                           "--showcase-profile", "cinematic"};
        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(static_cast<int>(std::size(args)), args, options, &error))
            << error;
        EXPECT_TRUE(options.roomGI);
        EXPECT_FALSE(options.roomGISsr);
    }

    TEST(SampleCLIValidation, ShowcaseProfilesRejectInvalidScopeAndOwnedCameraTours)
    {
        const auto parse = [](std::initializer_list<const char*> argv)
        {
            std::vector<const char*> args(argv);
            RVX::SampleRunnerCLIOptions options;
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, nullptr);
        };
        EXPECT_FALSE(parse({"samples", "--sample", "model-rendering", "--showcase-profile", "realtime"}));
        EXPECT_FALSE(parse({"samples", "--sample", "bistro-showcase", "--showcase-profile", "legacy"}));
        EXPECT_FALSE(parse({"samples", "--sample", "authored-living-room", "--showcase-profile", "realtime",
                            "--room-gi"}));
        EXPECT_FALSE(parse({"samples", "--sample", "authored-living-room", "--showcase-profile", "cinematic",
                            "--pipeline", "forward-plus"}));
        EXPECT_FALSE(parse({"samples", "--sample", "authored-living-room", "--showcase-profile", "cinematic",
                            "--showcase-tour", "--room-gi-view", "raw"}));
        EXPECT_TRUE(parse({"samples", "--sample", "authored-living-room", "--showcase-profile", "cinematic",
                           "--showcase-tour", "--room-gi-view", "beauty", "--room-gi-ssr"}));
        EXPECT_FALSE(parse({"samples", "--sample", "roadside-station", "--showcase-profile", "realtime",
                            "--view", "walkthrough", "--showcase-tour"}));
        EXPECT_TRUE(parse({"samples", "--sample", "rainfall-gorge", "--showcase-profile", "realtime",
                           "--view", "forest"}));
        EXPECT_TRUE(parse({"samples", "--sample", "roadside-station", "--showcase-profile", "realtime",
                           "--view", "walkthrough"}));
    }

    TEST(SampleCLIValidation, ShowcaseDefinitionsAreBundledWithStableLegacyLighting)
    {
        using RVX::SampleShowcaseProfile;
        std::string error;
        const auto* bistro = RVX::FindSampleShowcaseDefinition("bistro-showcase", error);
        ASSERT_NE(bistro, nullptr) << error;
        EXPECT_EQ(bistro->lights.size(), 18u);
        EXPECT_TRUE(RVX::GetSampleShowcaseStyle(*bistro, SampleShowcaseProfile::Legacy).bloom);
        EXPECT_EQ(RVX::GetSampleShowcaseStyle(*bistro, SampleShowcaseProfile::Legacy).shadowAtlasResolution,
                  2048u);
        EXPECT_TRUE(RVX::GetSampleShowcaseStyle(*bistro, SampleShowcaseProfile::Cinematic).softContactHardening);
        const auto* station = RVX::FindSampleShowcaseDefinition("roadside-station", error);
        ASSERT_NE(station, nullptr) << error;
        EXPECT_EQ(station->lights.size(), 6u);
        EXPECT_EQ(station->inspectionLights.size(), 5u);
        EXPECT_FLOAT_EQ(station->inspectionLights[0].intensity, 300.0f);
        const auto* room = RVX::FindSampleShowcaseDefinition("authored-living-room", error);
        ASSERT_NE(room, nullptr) << error;
        EXPECT_TRUE(room->lights.empty());
        EXPECT_EQ(RVX::GetSampleShowcaseStyle(*room, SampleShowcaseProfile::Cinematic).exposureEV100, 1.0f);
        const auto start = RVX::EvaluateSampleShowcaseTour(bistro->tour, 0);
        const auto midpoint = RVX::EvaluateSampleShowcaseTour(bistro->tour, 90);
        const auto after = RVX::EvaluateSampleShowcaseTour(bistro->tour, 4000);
        EXPECT_FLOAT_EQ(start.cameraOffset.x, 0.0f);
        EXPECT_FLOAT_EQ(midpoint.cameraOffset.x, bistro->tour[1].cameraOffset.x * 0.5f);
        EXPECT_EQ(after.tick, bistro->tour.back().tick);
    }

    TEST(SampleCLIValidation, BoundedAndCaptureWindowsLeaveTheDesktopToTheUser)
    {
        RVX::SampleRunnerCLIOptions options;
        EXPECT_TRUE(options.ShouldFocusWindowOnShow());
        options.showcaseTour = true;
        EXPECT_TRUE(options.ShouldFocusWindowOnShow());
        options.common.frames = 120;
        EXPECT_FALSE(options.ShouldFocusWindowOnShow());
        options.common.frames = 0;
        options.common.smoke = true;
        EXPECT_FALSE(options.ShouldFocusWindowOnShow());
        options.common.smoke = false;
        options.captureTickResolved = true;
        EXPECT_FALSE(options.ShouldFocusWindowOnShow());
        options.captureTickResolved = false;
        options.common.screenshotPath = "capture.ppm";
        EXPECT_FALSE(options.ShouldFocusWindowOnShow());
        options.common.screenshotPath.clear();
        options.benchmarkFrameSeriesPath = "series.json";
        EXPECT_FALSE(options.ShouldFocusWindowOnShow());
    }

    TEST(SampleCLIValidation, LivingRoomTourMovesIntoTheRoomFromTheAuthoredHero)
    {
        std::string error;
        const auto* room = RVX::FindSampleShowcaseDefinition("authored-living-room", error);
        ASSERT_NE(room, nullptr) << error;
        ASSERT_GE(room->tour.size(), 2u);
        EXPECT_EQ(room->tour.front().tick, 0u);
        EXPECT_EQ(room->tour.front().cameraOffset, RVX::Vec3(0.0f));
        EXPECT_EQ(room->tour.front().targetOffset, RVX::Vec3(0.0f));
        // Hero is only 16.8 mm inside 33_Walls on the +X side. Offsets are
        // in world space and the interpolation stays between adjacent keys.
        for (const auto& key : room->tour)
            EXPECT_LE(key.cameraOffset.x, 0.0f);
        for (const auto tick : {120u, 360u})
            EXPECT_LT(RVX::EvaluateSampleShowcaseTour(room->tour, tick).cameraOffset.x, 0.0f);
    }

    TEST(SampleCLIValidation, ShowcaseReportFieldsAreOptIn)
    {
        RVX::SampleReport report;
        std::ostringstream legacy;
        RVX::WriteSampleReportJson(legacy, report);
        EXPECT_EQ(legacy.str().find("\"showcaseProfile\""), std::string::npos);
        EXPECT_EQ(legacy.str().find("\"showcaseTour\""), std::string::npos);
        report.showcaseProfile = RVX::SampleShowcaseProfile::Cinematic;
        report.showcaseTour = true;
        std::ostringstream showcase;
        RVX::WriteSampleReportJson(showcase, report);
        EXPECT_NE(showcase.str().find("\"showcaseProfile\": \"cinematic\""), std::string::npos);
        EXPECT_NE(showcase.str().find("\"showcaseTour\": true"), std::string::npos);
    }

    TEST(SampleCLIValidation, LocalIrradianceRequiresCurrentExecutionAndPresentation)
    {
        RVX::SampleRenderDiagnostics diagnostics;
        diagnostics.lastPresentedFrameSequence = RVX::DiagnosticValue<RVX::uint64>::Available(47);
        diagnostics.textureIBLEnabled = true;
        diagnostics.localIrradianceRequested = true;
        diagnostics.localIrradianceReady = true;
        EXPECT_FALSE(RVX::HasSamplePresentedLocalIrradiance(diagnostics));
        diagnostics.localIrradianceExecutedFrame = 47;
        EXPECT_FALSE(RVX::HasSamplePresentedLocalIrradiance(diagnostics));
        diagnostics.localIrradiancePresentedFrame = 47;
        EXPECT_TRUE(RVX::HasSamplePresentedLocalIrradiance(diagnostics));
        diagnostics.localIrradianceExecutedFrame = 46;
        EXPECT_FALSE(RVX::HasSamplePresentedLocalIrradiance(diagnostics));
        diagnostics.localIrradianceExecutedFrame = 47;
        diagnostics.textureIBLEnabled = false;
        EXPECT_FALSE(RVX::HasSamplePresentedLocalIrradiance(diagnostics));
    }

    TEST(SampleCLIValidation, ShowcaseRiverEvidenceRequiresTheSamePresentedFrame)
    {
        constexpr RVX::uint64 Frame = 47;
        auto receipt = MakeSuccessfulRenderExecutionReceipt(Frame);
        ASSERT_FALSE(receipt.features.empty());
        EXPECT_FALSE(RVX::HasSamplePresentedRiver(receipt, Frame));
        auto& feature = receipt.features.front();
        feature.graphPassNames = {"RiverSurface", "DepthPrepass"};
        EXPECT_TRUE(RVX::HasSamplePresentedRiver(receipt, Frame));
        EXPECT_FALSE(RVX::HasSamplePresentedRiver(receipt, Frame + 1));
        feature.executedGraphPassCount = 1;
        EXPECT_FALSE(RVX::HasSamplePresentedRiver(receipt, Frame));
        feature.executedGraphPassCount = 2;
        receipt.presented = false;
        EXPECT_FALSE(RVX::HasSamplePresentedRiver(receipt, Frame));
    }

    TEST(SampleCLIValidation, RoomGIExposureIsExplicitFiniteAndSceneScoped)
    {
        for (const char* value : {"0", "-2", "3", "16", "nan", "inf", "17", "1junk"})
        {
            SCOPED_TRACE(value);
            const char* argv[]{"RenderVerseSamples", "--sample", "authored-living-room",
                "--pipeline", "deferred", "--room-gi", "--room-exposure-ev100", value};
            RVX::SampleRunnerCLIOptions options;
            std::string error;
            const bool valid = std::string_view(value)=="0" || std::string_view(value)=="-2" ||
                std::string_view(value)=="3" || std::string_view(value)=="16";
            EXPECT_EQ(RVX::ParseSampleRunnerCLI(static_cast<int>(std::size(argv)),argv,options,&error),valid) << error;
            if(valid) {EXPECT_TRUE(options.roomGI);EXPECT_TRUE(options.roomExposureEV100.has_value());}
        }
        const char* wrongScene[]{"RenderVerseSamples","--sample","model-viewer","--room-exposure-ev100","0"};
        RVX::SampleRunnerCLIOptions options;
        std::string error;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(static_cast<int>(std::size(wrongScene)),wrongScene,options,&error));
        const char* wrongRecipe[]{"RenderVerseSamples","--sample","authored-living-room","--room-gi"};
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(static_cast<int>(std::size(wrongRecipe)),wrongRecipe,options,&error));
    }

    TEST(SampleCLIValidation, RoomGISeedRequiresExplicitGIAndNonzeroUInt32)
    {
        for (const auto* value : {"1", "4294967295", "0", "-1", "4294967296", "17junk"})
        {
            SCOPED_TRACE(value);
            const char* argv[]{"RenderVerseSamples", "--sample", "authored-living-room",
                "--pipeline", "deferred", "--room-gi", "--room-gi-seed", value};
            RVX::SampleRunnerCLIOptions options;
            std::string error;
            const std::string_view text = value;
            const bool expected = text == "1" || text == "4294967295";
            EXPECT_EQ(RVX::ParseSampleRunnerCLI(static_cast<int>(std::size(argv)), argv, options, &error),
                      expected) << error;
            if (expected)
                EXPECT_EQ(options.roomGISeed, text == "1" ? 1u : 4294967295u);
        }
        const char* argv[]{"RenderVerseSamples", "--sample", "authored-living-room",
            "--pipeline", "deferred", "--room-gi-seed", "17"};
        RVX::SampleRunnerCLIOptions options;
        std::string error;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(static_cast<int>(std::size(argv)), argv, options, &error));
    }

    TEST(SampleCLIValidation, RoomGISsrRequiresDeferredRoomGIBeauty)
    {
        const auto parse = [](const char* scene, const char* pipeline, const char* view,
                              bool gi, bool ssr, RVX::SampleRunnerCLIOptions& options)
        {
            std::vector<const char*> args = {"RenderVerseSamples", "--sample", scene,
                "--pipeline", pipeline, "--room-gi-view", view};
            if (gi) args.push_back("--room-gi");
            if (ssr) args.push_back("--room-gi-ssr");
            std::string error;
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, &error);
        };
        RVX::SampleRunnerCLIOptions ordinary, requested, noGI, wrongView, wrongPipeline, wrongScene;
        EXPECT_TRUE(parse("authored-living-room", "deferred", "beauty", true, false, ordinary));
        EXPECT_FALSE(ordinary.roomGISsr);
        EXPECT_TRUE(parse("authored-living-room", "deferred", "beauty", true, true, requested));
        EXPECT_TRUE(requested.roomGISsr);
        EXPECT_FALSE(parse("authored-living-room", "deferred", "beauty", false, true, noGI));
        EXPECT_FALSE(parse("authored-living-room", "deferred", "raw", true, true, wrongView));
        EXPECT_FALSE(parse("authored-living-room", "forward-plus", "beauty", true, true, wrongPipeline));
        EXPECT_FALSE(parse("model-viewer", "deferred", "beauty", true, true, wrongScene));
    }

    TEST(SampleCLIValidation, RoomGISsrReportFieldsRequireExplicitIntentAndCurrentSchema)
    {
        RVX::SampleReport report;
        const auto serialize = [&]
        {
            std::ostringstream json;
            RVX::WriteSampleReportJson(json, report);
            return json.str();
        };
        const auto legacySchema = RVX::RVX_SAMPLE_REPORT_ROOM_GI_SSR_SCHEMA_VERSION - 1;
        const auto key = "\"presentedSSRTrace\"";
        EXPECT_EQ(serialize().find(key), std::string::npos);
        report.includeRoomGISsrDiagnostics = true;
        EXPECT_NE(serialize().find(key), std::string::npos);
        report.schemaVersion = legacySchema;
        EXPECT_EQ(serialize().find(key), std::string::npos);
    }

    TEST(SampleCLIValidation, RoomGISsrRequiresTheCompleteTraceOnTheGIFrame)
    {
        RVX::SampleRenderDiagnostics diagnostics;
        diagnostics.diffuseGIFrameSequence = 32;
        auto& trace = diagnostics.presentedSSRTrace;
        trace = {.frameSequence = 32, .presented = true, .graphExecutionFinalized = true,
                 .executed = true, .hiZBuilt = true, .traceScheduled = true,
                 .hiZMipCount = 5, .hiZPassCount = 5, .tracePassCount = 1, .resolvePassCount = 1};
        const auto observed = [&] { return trace.ExecutedFor(diagnostics.diffuseGIFrameSequence); };
        EXPECT_TRUE(observed());
        for (auto field : {&RVX::SamplePresentedSSRTrace::presented,
                           &RVX::SamplePresentedSSRTrace::graphExecutionFinalized,
                           &RVX::SamplePresentedSSRTrace::executed, &RVX::SamplePresentedSSRTrace::hiZBuilt,
                           &RVX::SamplePresentedSSRTrace::traceScheduled})
        {
            trace.*field = false;
            EXPECT_FALSE(observed());
            trace.*field = true;
        }
        --trace.hiZPassCount;
        EXPECT_FALSE(observed());
        ++trace.hiZPassCount;
        trace.tracePassCount = 0;
        EXPECT_FALSE(observed());
        trace.tracePassCount = 1;
        trace.resolvePassCount = 0;
        EXPECT_FALSE(observed());
        trace.resolvePassCount = 1;
        ++diagnostics.diffuseGIFrameSequence;
        EXPECT_FALSE(observed());
    }

    TEST(SampleCLIValidation, RoomGISsrWarmupAcceptsDelayedGIAndCaptureRequiresItsExactFrame)
    {
        RVX::SampleRenderDiagnostics diagnostics;
        diagnostics.lastPresentedFrameSequence = RVX::DiagnosticValue<RVX::uint64>::Available(637);
        diagnostics.presentedSSRTrace = {.frameSequence = 637, .presented = true,
            .graphExecutionFinalized = true, .executed = true, .hiZBuilt = true,
            .traceScheduled = true, .hiZMipCount = 12, .hiZPassCount = 12,
            .tracePassCount = 1, .resolvePassCount = 1};
        diagnostics.diffuseGIRequested = true;
        diagnostics.diffuseGICompleted = true;
        diagnostics.diffuseGIFrameSequence = 636;
        diagnostics.diffuseGIRays = 512;
        diagnostics.diffuseGIHistorySampled = true;
        diagnostics.diffuseGIHistoryCommitted = true;
        diagnostics.diffuseGIHistoryFrameSequence = 636;
        EXPECT_TRUE(RVX::HasSampleRoomGISsrWarmupEvidence(diagnostics));
        EXPECT_FALSE(RVX::HasSampleRoomGISsrCaptureEvidence(diagnostics, 637));
        EXPECT_FALSE(RVX::HasSampleRoomGISsrCaptureEvidence(diagnostics, 636));

        diagnostics.presentedSSRTrace.frameSequence = 636;
        EXPECT_FALSE(RVX::HasSampleRoomGISsrWarmupEvidence(diagnostics));
        diagnostics.presentedSSRTrace.frameSequence = 637;
        diagnostics.diffuseGIFrameSequence = 637;
        EXPECT_FALSE(RVX::HasSampleRoomGISsrCaptureEvidence(diagnostics, 637));
        diagnostics.diffuseGIHistoryFrameSequence = 637;
        EXPECT_TRUE(RVX::HasSampleRoomGISsrWarmupEvidence(diagnostics));
        EXPECT_FALSE(RVX::HasSampleRoomGISsrCaptureEvidence(diagnostics, 637));
        diagnostics.diffuseGIHits = diagnostics.diffuseGIRays + 1;
        EXPECT_FALSE(RVX::HasSampleRoomGISsrCaptureEvidence(diagnostics, 637));
        diagnostics.diffuseGIHits = diagnostics.diffuseGIRays;
        EXPECT_TRUE(RVX::HasSampleRoomGISsrCaptureEvidence(diagnostics, 637));
        diagnostics.diffuseGIHits = 1;
        EXPECT_TRUE(RVX::HasSampleRoomGISsrCaptureEvidence(diagnostics, 637));

        diagnostics.diffuseGIFrameSequence = 638;
        EXPECT_FALSE(RVX::HasSampleRoomGISsrWarmupEvidence(diagnostics));
        diagnostics.diffuseGIFrameSequence = 636;
        diagnostics.litReflectionRays = 1;
        EXPECT_FALSE(RVX::HasSampleRoomGISsrWarmupEvidence(diagnostics));
        diagnostics.litReflectionRays = 0;
        diagnostics.diffuseGICompleted = false;
        EXPECT_FALSE(RVX::HasSampleRoomGISsrWarmupEvidence(diagnostics));
    }

    TEST(SampleCLIValidation, LayeredRoomSSRRequiresTwoCommittedHistoriesAndExplicitJumpIntent)
    {
        RVX::SampleRenderDiagnostics d;
        d.lastPresentedFrameSequence = RVX::DiagnosticValue<RVX::uint64>::Available(637);
        d.presentedSSRTrace = {.frameSequence = 637, .presented = true,
            .graphExecutionFinalized = true, .executed = true, .hiZBuilt = true,
            .traceScheduled = true, .hiZMipCount = 12, .hiZPassCount = 12,
            .tracePassCount = 1, .resolvePassCount = 1};
        d.diffuseGIRequested = d.diffuseGICompleted = true;
        d.diffuseGIFrameSequence = d.diffuseGIHistoryFrameSequence = d.diffuseGIEnvironmentHistoryFrameSequence = 637;
        d.diffuseGIHistoryCommitted = d.diffuseGIHistorySampled = true;
        d.diffuseGIEnvironmentHistoryCommitted = d.diffuseGIEnvironmentHistorySampled = true;
        d.diffuseGIRays = 120;
        d.diffuseGIHits = 80;
        d.pointLightsEnabled = true;
        d.pointLightCount = 2;
        d.pointLightVisible = 20;
        d.pointLightRays = 40;
        const auto captured = [&](bool reset = false, RVX::uint32 lights = 2) {
            return RVX::HasSampleRoomLayeredSsrCaptureEvidence(d, 637, lights, reset);
        };
        ASSERT_TRUE(captured());
        d.diffuseGIHits = 0;
        EXPECT_FALSE(captured());
        d.diffuseGIHits = d.diffuseGIRays + 1;
        EXPECT_FALSE(captured());
        d.diffuseGIHits = 80;
        EXPECT_FALSE(captured(true));
        EXPECT_FALSE(captured(false, 1));
        for (auto* sequence : {&d.presentedSSRTrace.frameSequence, &d.diffuseGIFrameSequence,
                              &d.diffuseGIHistoryFrameSequence, &d.diffuseGIEnvironmentHistoryFrameSequence})
        {
            --*sequence;
            EXPECT_FALSE(captured());
            ++*sequence;
        }
        for (auto* flag : {&d.presentedSSRTrace.executed, &d.diffuseGIHistoryCommitted,
                           &d.diffuseGIEnvironmentHistoryCommitted, &d.diffuseGIEnvironmentHistorySampled,
                           &d.pointLightsEnabled})
        {
            *flag = false;
            EXPECT_FALSE(captured());
            *flag = true;
        }
        d.litReflectionRays = 1;
        EXPECT_FALSE(captured());
        d.litReflectionRays = 0;
        d.diffuseGIHistorySampled = false;
        EXPECT_FALSE(captured());
        EXPECT_TRUE(captured(true));
        EXPECT_FALSE(RVX::HasSampleRoomGISsrCaptureEvidence(d,637));
        d.diffuseGIEnvironmentHistorySampled = false;
        EXPECT_FALSE(captured(true));
        d.diffuseGIEnvironmentHistorySampled = d.diffuseGIHistorySampled = true;
        d.pointLightCount = 1;
        EXPECT_TRUE(captured(false, 1));
        d.pointLightCount = d.pointLightVisible = d.pointLightRays = 0;
        EXPECT_TRUE(captured(false, 0));
        d.diffuseGIHistorySampled = false;
        EXPECT_FALSE(captured(true, 0));
    }

    TEST(SampleCLIValidation, RoomGIComponentViewsRequireAnExplicitGIRequest)
    {
        for (const char* mode : {"raw","spatial","history","raster-diffuse","specular","residual","unknown"})
        {
            const char* argv[]{"RenderVerseSamples","--sample","authored-living-room",
                "--pipeline","deferred","--room-gi","--room-gi-view",mode};
            RVX::SampleRunnerCLIOptions options;
            std::string error;
            EXPECT_EQ(RVX::ParseSampleRunnerCLI(static_cast<int>(std::size(argv)),argv,options,&error),
                std::string_view(mode)!="unknown") << mode << ": " << error;
        }
        const char* argv[]{"RenderVerseSamples","--sample","authored-living-room","--room-gi-view","raw"};
        RVX::SampleRunnerCLIOptions options;
        std::string error;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(static_cast<int>(std::size(argv)),argv,options,&error));
    }

    TEST(SampleCLIValidation,
         RunnerQualificationCaptureUsesBoundedReadinessWait)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--gpu-scene-culling-qualification",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;
        EXPECT_TRUE(options.common.gpuSceneCullingQualificationEnabled);
        EXPECT_TRUE(options.waitReady);
        EXPECT_EQ(options.common.frames, 1u);
        EXPECT_GE(options.readyMaxFrames, options.common.frames);
    }

    TEST(SampleCLIValidation,
         RenderQualityBundleUsesManifestBoundedReadinessWait)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--sample",
            "render-quality-lab",
            "--qualification-bundle",
            "artifacts/render-quality/bundle.json",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;
        EXPECT_EQ(options.sampleId, "render-quality-lab");
        EXPECT_EQ(options.qualificationBundlePath,
                  std::filesystem::path(
                      "artifacts/render-quality/bundle.json"));
        EXPECT_TRUE(options.RequiresReadinessWait());
    }

    TEST(SampleCLIValidation,
         RenderQualityBundleRejectsAnUnqualifiedScenario)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--sample",
            "model-viewer",
            "--qualification-bundle",
            "artifacts/render-quality/bundle.json",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error));
        EXPECT_NE(error.find("render-quality-lab"), std::string::npos);
    }

    TEST(SampleCLIValidation,
         RenderQualityBundleUsesAnUnambiguousManifestName)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--sample",
            "render-quality-lab",
            "--qualification-bundle",
            "artifacts/render-quality/latest.json",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error));
        EXPECT_NE(error.find("bundle.json"), std::string::npos);
    }

    TEST(SampleCLIValidation, ShowcaseGpuPassTimingIsSeparateFromCaptureAndFormalQualification)
    {
        const auto parse = [](const char* sample, const char* path,
                              std::initializer_list<const char*> extra,
                              RVX::SampleRunnerCLIOptions& options, std::string& error)
        {
            std::vector<const char*> args{
                "samples", "--sample", sample, "--showcase-profile", "realtime",
                "--pipeline", "forward-plus", "--backend", "dx12", "--quality", "high",
                "--smoke", "--width", "2560", "--height", "1440", "--view", "hero",
                "--capture-tick", "24", "--render-path", path,
                "--showcase-gpu-pass-report", "diagnostics/gpu-passes.json"};
            args.insert(args.end(), extra);
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, &error);
        };
        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(parse("bistro-showcase", "gpu-driven", {}, options, error)) << error;
        EXPECT_TRUE(options.HasPerformanceSession());
        EXPECT_FALSE(options.sceneGIGraphicsOnly);
        EXPECT_TRUE(options.RequiresReadinessWait());
        EXPECT_GE(options.readyMaxFrames, 512u);
        EXPECT_EQ(options.GetPerformanceReportPath(), "diagnostics/gpu-passes.json");
        EXPECT_TRUE(options.qualificationPerformancePath.empty());
        EXPECT_TRUE(options.qualificationPerformanceBaselineIdentity.empty());
        RVX::SampleScenarioManifest manifest;
        manifest.id = "bistro-showcase";
        manifest.defaultRecipe = RVX::SamplePipelineRecipe::DeferredQuality;
        manifest.defaultQualityProfile = RVX::SampleQualityTier::High;
        manifest.fixedTime = {1u, 60u, 43u};
        RVX::SampleCameraBookmark bookmark;
        bookmark.id = "hero";
        manifest.cameraBookmarks.push_back(bookmark);
        manifest.captureTicks = {24};
        manifest.visualContractVersion = 1;
        ASSERT_TRUE(RVX::SampleRunnerTestAccess::ResolveManifestContract(manifest, options, error)) << error;
        EXPECT_EQ(options.pipelineRecipe, RVX::SamplePipelineRecipe::ForwardStandard);
        EXPECT_EQ(options.deterministicSeed, 43u);
        EXPECT_EQ(options.common.frames, 24u);
        const auto reject = [&](const char* sample, const char* lane,
                                std::initializer_list<const char*> extra)
        {
            RVX::SampleRunnerCLIOptions invalid;
            std::string diagnostic;
            EXPECT_FALSE(parse(sample, lane, extra, invalid, diagnostic));
            EXPECT_FALSE(diagnostic.empty());
        };
        reject("render-quality-lab", "direct", {});
        reject("bistro-showcase", "auto", {});
        reject("rainfall-gorge", "gpu-driven", {});
        reject("rainfall-gorge", "direct", {"--view", "walkthrough"});
        reject("roadside-station", "direct", {"--view", "play"});
        reject("bistro-showcase", "direct", {"--showcase-tour"});
        reject("bistro-showcase", "direct", {"--report", "diagnostics/./gpu-passes.json"});
#if defined(_WIN32)
        reject("bistro-showcase", "direct", {"--report", "diagnostics/GPU-PASSES.JSON"});
#endif
        for (const char* overrideName : {"--room-gi-ssr", "--room-gi-view", "--room-exposure-ev100"})
        {
            const char* args[] = {"samples", "--backend", "dx12", "--sample", "authored-living-room",
                "--showcase-profile", "cinematic", "--view", "hero", "--smoke", "--render-path", "direct",
                "--width", "2560", "--height", "1440", "--capture-tick", "120",
                "--showcase-gpu-pass-report", "gpu-passes.json", overrideName,
                std::string_view(overrideName) == "--room-gi-view" ? "raw" : "2"};
            RVX::SampleRunnerCLIOptions invalid;
            const auto count = std::size(args) - (std::string_view(overrideName) == "--room-gi-ssr" ? 1 : 0);
            EXPECT_FALSE(RVX::ParseSampleRunnerCLI(static_cast<int>(count), args, invalid, nullptr));
        }
        reject("bistro-showcase", "direct", {"--ready-max-frames", "100"});
        reject("bistro-showcase", "direct", {"--benchmark-frame-series", "benchmark.json"});
        reject("bistro-showcase", "direct", {"--showcase-gpu-pass-report", "other/gpu-passes.json"});
        reject("bistro-showcase", "direct", {"--screenshot", "a.ppm"});
        reject("bistro-showcase", "direct", {"--qualification-performance", "a/performance.json",
                                              "--qualification-performance-baseline", "approved"});
    }

    TEST(SampleCLIValidation, SceneGIPassTimingUsesAnIsolatedFixedViewPerformanceSession)
    {
        using Args = std::vector<const char*>;
        const Args base{"samples", "--sample", "authored-living-room", "--showcase-profile", "realtime",
                        "--pipeline", "deferred", "--backend", "dx12", "--quality", "high",
                        "--smoke", "--width", "2560", "--height", "1440", "--view", "hero",
                        "--capture-tick", "120", "--render-path", "direct", "--scene-gi", "diffuse",
                        "--scene-gi-samples", "1", "--showcase-gpu-pass-report", "diagnostics/gpu-passes.json",
                        "--report", "diagnostics/sample.json"};
        const auto parse = [](const Args& args, RVX::SampleRunnerCLIOptions& options, std::string& error)
        {
            return RVX::ParseSampleRunnerCLI(static_cast<int>(args.size()), args.data(), options, &error);
        };
        for (const auto* backend : {"dx12", "vulkan"})
        {
            for (const RVX::uint32 flags : {0u, 1u, 2u, 3u, 16u, 17u, 18u, 19u, 64u, 65u})
            {
                auto args = base;
                args[8] = backend;
                if (flags & 16u)
                    args.insert(args.end(), {"--scene-gi-screen", "trace"});
                if (flags & 1u)
                    args.insert(args.end(), {"--scene-gi-mask", "alpha"});
                if (flags & 2u)
                    args.push_back("--scene-gi-probes");
                if (flags & 64u)
                    args.push_back("--scene-gi-gather");
                RVX::SampleRunnerCLIOptions options;
                std::string error;
                ASSERT_TRUE(parse(args, options, error)) << error;
                EXPECT_TRUE(options.HasPerformanceSession());
                EXPECT_TRUE(options.RequiresReadinessWait());
                EXPECT_TRUE(options.qualificationPerformancePath.empty());
                EXPECT_TRUE(options.common.screenshotPath.empty());
                EXPECT_TRUE(options.benchmarkFrameSeriesPath.empty());
                EXPECT_FALSE(options.roomGI);
                EXPECT_EQ(options.sceneGI, "diffuse");
                EXPECT_EQ(options.sceneGISamples, 1u);
                EXPECT_EQ(options.sceneGISampling.Flags(), flags);
                RVX::SampleScenarioManifest manifest;
                manifest.id = "authored-living-room";
                manifest.defaultRecipe = RVX::SamplePipelineRecipe::DeferredQuality;
                manifest.defaultQualityProfile = RVX::SampleQualityTier::High;
                manifest.fixedTime = {1u, 60u, 43u};
                RVX::SampleCameraBookmark bookmark;
                bookmark.id = "hero";
                manifest.cameraBookmarks.push_back(bookmark);
                manifest.captureTicks = {120};
                manifest.visualContractVersion = 1;
                ASSERT_TRUE(RVX::SampleRunnerTestAccess::ResolveManifestContract(manifest, options, error)) << error;
                EXPECT_EQ(options.common.frames, 120u);
                EXPECT_TRUE(options.captureTickResolved);
                EXPECT_TRUE(options.deterministicContractActive);
                EXPECT_TRUE(RVX::SampleRunnerTestAccess::ShouldArmRenderQualityPerformanceSession(
                    true, true, 120, options.captureTick));
                EXPECT_TRUE(RVX::SampleRunnerTestAccess::ShouldDeferGenericFiniteCompletion(
                    options.HasPerformanceSession()));
            }
        }
        const auto reject = [&](const Args& args)
        {
            RVX::SampleRunnerCLIOptions invalid;
            std::string error;
            EXPECT_FALSE(parse(args, invalid, error)) << args.back();
            EXPECT_FALSE(error.empty());
        };
        for (const auto& change : {std::pair{4, "cinematic"}, std::pair{6, "forward-plus"},
                                   std::pair{10, "low"}, std::pair{17, "walkthrough"}, std::pair{17, "play"},
                                   std::pair{21, "gpu-driven"}, std::pair{23, "lit"}, std::pair{25, "2"}})
        {
            auto args = base;
            args[change.first] = change.second;
            reject(args);
        }
        auto implicitView = base;
        implicitView.erase(implicitView.begin() + 16, implicitView.begin() + 18);
        reject(implicitView);
        for (const auto& extra : {Args{"--scene-gi-mask", "compare"}, Args{"--scene-gi-mask-audit"},
                                  Args{"--showcase-tour"}, Args{"--deterministic-orbit"}, Args{"--room-gi"},
                                  Args{"--frames", "121"}, Args{"--screenshot", "image.ppm"},
                                  Args{"--qualification-performance", "a/performance.json"},
                                  Args{"--qualification-bundle", "bundle"}, Args{"--exposure-qualification-probe"},
                                  Args{"--assessment-profile", "benchmark", "--assessment-report", "other.json",
                                       "--benchmark-frame-series", "frames.json"}})
        {
            auto args = base;
            args.insert(args.end(), extra.begin(), extra.end());
            reject(args);
        }
    }

    TEST(SampleCLIValidation,
         RenderQualityPerformanceUsesExplicitCompletionOwnedInputs)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--sample",
            "render-quality-lab",
            "--qualification-performance",
            "artifacts/render-quality/performance.json",
            "--qualification-performance-baseline",
            "dx12-ci-candidate-v1",
            "--capture-tick",
            "120",
            "--width",
            "2560",
            "--height",
            "1440",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;
        EXPECT_EQ(options.sampleId, "render-quality-lab");
        EXPECT_EQ(options.qualificationPerformancePath,
                  std::filesystem::path(
                      "artifacts/render-quality/performance.json"));
        EXPECT_EQ(options.qualificationPerformanceBaselineIdentity,
                  "dx12-ci-candidate-v1");
        EXPECT_FALSE(options.qualificationPerformanceOsBuild.empty());
        EXPECT_TRUE(options.captureTickExplicit);
        EXPECT_EQ(options.captureTick, 120u);
        EXPECT_TRUE(options.RequiresReadinessWait());
        EXPECT_GE(options.readyMaxFrames, 512u);
    }

    TEST(SampleCLIValidation,
         RenderQualityPerformanceRejectsVisualProducerAndOrphanBaseline)
    {
        const char* visualArgv[] = {
            "RenderVerseSamples",
            "--sample",
            "render-quality-lab",
            "--qualification-performance",
            "artifacts/render-quality/performance.json",
            "--qualification-performance-baseline",
            "dx12-ci-candidate-v1",
            "--width",
            "2560",
            "--height",
            "1440",
            "--screenshot",
            "artifacts/render-quality/beauty.ppm",
        };
        RVX::SampleRunnerCLIOptions visualOptions;
        std::string error;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(visualArgv)), visualArgv,
            visualOptions, &error));
        EXPECT_NE(error.find("mutually exclusive"), std::string::npos);

        const char* orphanBaselineArgv[] = {
            "RenderVerseSamples",
            "--qualification-performance-baseline",
            "dx12-ci-candidate-v1",
        };
        RVX::SampleRunnerCLIOptions orphanBaselineOptions;
        error.clear();
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(orphanBaselineArgv)),
            orphanBaselineArgv, orphanBaselineOptions, &error));
        EXPECT_NE(error.find("baseline"), std::string::npos);
    }

    TEST(SampleCLIValidation,
         RunnerExposureProbeUsesBoundedReadinessWait)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--exposure-qualification-probe",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;
        EXPECT_TRUE(options.common.exposureQualificationProbeEnabled);
        EXPECT_TRUE(options.waitReady);
        EXPECT_EQ(options.common.frames, 1u);
        EXPECT_GE(options.readyMaxFrames, options.common.frames);
    }

    TEST(SampleCLIValidation,
         RunnerAmbientOcclusionProbeUsesBoundedReadinessWait)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--ambient-occlusion-qualification-probe",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;
        EXPECT_TRUE(
            options.common.ambientOcclusionQualificationProbeEnabled);
        EXPECT_TRUE(options.waitReady);
        EXPECT_EQ(options.common.frames, 1u);
        EXPECT_GE(options.readyMaxFrames, options.common.frames);
    }

    TEST(SampleCLIValidation,
         RequiredGPUCullingQualificationLanesFailClosedWithoutOrMasking)
    {
        const auto makeCompletedLane = []()
        {
            RVX::SampleGPUSceneCullingQualification lane;
            lane.requested = true;
            lane.required = true;
            lane.submissionAccepted = true;
            lane.completionObserved = true;
            lane.compared = true;
            lane.matched = true;
            lane.inputCoverageCompared = true;
            lane.inputCoverageMatched = true;
            lane.directVisibilityCoverageCompared = true;
            lane.directVisibilityCoverageMatched = true;
            lane.cullOutputsCompared = true;
            lane.cullOutputsMatched = true;
            lane.indirectArgumentsCompared = true;
            lane.indirectArgumentsMatched = true;
            return lane;
        };

        RVX::SampleRenderDiagnostics diagnostics;
        diagnostics.gpuSceneDepthQualification = makeCompletedLane();
        diagnostics.gpuSceneOpaqueQualification = makeCompletedLane();
        EXPECT_TRUE(RVX::HasRequiredGPUCullingQualificationComparison(
            diagnostics));
        EXPECT_TRUE(RVX::HasRequiredGPUCullingQualificationMatch(diagnostics));

        // A successful Depth lane must not OR-mask an Opaque value mismatch.
        diagnostics.gpuSceneOpaqueQualification.matched = false;
        diagnostics.gpuSceneOpaqueQualification.cullOutputsMatched = false;
        EXPECT_TRUE(RVX::HasRequiredGPUCullingQualificationComparison(
            diagnostics));
        EXPECT_FALSE(RVX::HasRequiredGPUCullingQualificationMatch(diagnostics));

        for (auto* lane : {&diagnostics.gpuSceneDepthQualification,
                           &diagnostics.gpuSceneOpaqueQualification})
        {
            diagnostics.gpuSceneDepthQualification = makeCompletedLane();
            diagnostics.gpuSceneOpaqueQualification = makeCompletedLane();
            lane->capturedTier = "IndirectGrouped";
            lane->rasterPayloadCompared = lane->rasterPayloadMatched = true;
            EXPECT_FALSE(RVX::HasRequiredGPUCullingQualificationComparison(diagnostics));
            EXPECT_FALSE(RVX::HasRequiredGPUCullingQualificationMatch(diagnostics));
            lane->tierOneRasterTranscriptCompared = true;
            EXPECT_TRUE(RVX::HasRequiredGPUCullingQualificationComparison(diagnostics));
            EXPECT_FALSE(RVX::HasRequiredGPUCullingQualificationMatch(diagnostics));
            lane->tierOneRasterTranscriptMatched = true;
            EXPECT_TRUE(RVX::HasRequiredGPUCullingQualificationMatch(diagnostics));
        }

        // A completed Depth lane must also not mask a required Opaque lane
        // that has neither completed nor compared its post-fence evidence.
        diagnostics.gpuSceneOpaqueQualification = makeCompletedLane();
        diagnostics.gpuSceneOpaqueQualification.completionObserved = false;
        diagnostics.gpuSceneOpaqueQualification.compared = false;
        diagnostics.gpuSceneOpaqueQualification.inputCoverageCompared = false;
        diagnostics.gpuSceneOpaqueQualification.directVisibilityCoverageCompared = false;
        diagnostics.gpuSceneOpaqueQualification.cullOutputsCompared = false;
        diagnostics.gpuSceneOpaqueQualification.indirectArgumentsCompared = false;
        EXPECT_FALSE(RVX::HasRequiredGPUCullingQualificationComparison(
            diagnostics));
        EXPECT_FALSE(RVX::HasRequiredGPUCullingQualificationMatch(diagnostics));

        diagnostics = {};
        EXPECT_FALSE(RVX::HasRequiredGPUCullingQualificationComparison(
            diagnostics));
    }

    TEST(SampleCLIValidation, RejectsInvalidWorkloadScale)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--workload-scale",
            "weekly",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error));
        EXPECT_NE(error.find("--workload-scale"), std::string::npos);
    }

    TEST(SampleCLIValidation, WorkloadScaleDefaultsToPullRequest)
    {
        const char* argv[] = {"RenderVerseSamples"};

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;
        EXPECT_EQ(options.workloadScale,
                  RVX::SampleWorkloadScale::PullRequest);
        EXPECT_FALSE(options.workloadScaleExplicit);

        const RVX::SampleWorkloadProfile profile{};
        EXPECT_EQ(profile.scale, RVX::SampleWorkloadScale::PullRequest);
        EXPECT_EQ(profile.objectCount, 1000u);
        EXPECT_EQ(profile.dirtyObjectCount, 10u);
        EXPECT_EQ(profile.churnObjectCount, 100u);
        EXPECT_EQ(profile.gpuCullingCapacity, 2048u);
    }

    TEST(SampleCLIValidation, ResolvesWorkloadReadinessBudgetDefaults)
    {
        struct ExpectedBudget
        {
            RVX::SampleWorkloadScale scale;
            RVX::uint32 timeoutMs;
            RVX::uint32 maximumFrames;
        };
        constexpr ExpectedBudget expected[] = {
            {RVX::SampleWorkloadScale::PullRequest, 120000u, 600u},
            {RVX::SampleWorkloadScale::Nightly, 900000u, 2000u},
            {RVX::SampleWorkloadScale::Qualification, 3600000u, 10000u},
        };
        const char* argv[] = {
            "RenderVerseSamples",
            "--wait-ready",
            "--frames",
            "1",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;
        EXPECT_FALSE(options.readyTimeoutExplicit);
        EXPECT_FALSE(options.readyMaxFramesExplicit);

        for (const ExpectedBudget& item : expected)
        {
            const RVX::SampleWorkloadProfile workload =
                RVX::BuildSampleWorkloadProfile(item.scale);
            const RVX::SampleReadinessWaitBudget budget =
                RVX::ResolveSampleReadinessWaitBudget(options, &workload);
            EXPECT_EQ(budget.timeoutMs, item.timeoutMs);
            EXPECT_EQ(budget.maximumFrames, item.maximumFrames);
        }
    }

    TEST(SampleCLIValidation, ExplicitReadinessLimitsOverrideWorkloadDefaults)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--wait-ready",
            "--frames",
            "1",
            "--ready-timeout-ms",
            "17",
            "--ready-max-frames",
            "42",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;
        EXPECT_TRUE(options.readyTimeoutExplicit);
        EXPECT_TRUE(options.readyMaxFramesExplicit);

        const RVX::SampleWorkloadProfile workload =
            RVX::BuildSampleWorkloadProfile(
                RVX::SampleWorkloadScale::Qualification);
        const RVX::SampleReadinessWaitBudget budget =
            RVX::ResolveSampleReadinessWaitBudget(options, &workload);
        EXPECT_EQ(budget.timeoutMs, 17u);
        EXPECT_EQ(budget.maximumFrames, 42u);
    }

    TEST(SampleCLIValidation, ParsesMaximumReadyTimeout)
    {
        const char* accepted[] = {
            "RenderVerseSamples",
            "--ready-timeout-ms",
            "3600000",
        };
        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(accepted)), accepted, options, &error))
            << error;
        EXPECT_EQ(options.readyTimeoutMs, 3600000u);
        EXPECT_TRUE(options.readyTimeoutExplicit);

        const char* rejected[] = {
            "RenderVerseSamples",
            "--ready-timeout-ms",
            "3600001",
        };
        options = {};
        error.clear();
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(rejected)), rejected, options, &error));
        EXPECT_NE(error.find("--ready-timeout-ms"), std::string::npos);
    }

    TEST(SampleCLIValidation, ReadinessBudgetPreservesNonWorkloadCompatibility)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--wait-ready",
            "--frames",
            "8",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;
        const RVX::SampleReadinessWaitBudget budget =
            RVX::ResolveSampleReadinessWaitBudget(options, nullptr);
        EXPECT_EQ(budget.timeoutMs, 120000u);
        EXPECT_EQ(budget.maximumFrames, 120u);
    }

    TEST(SampleCLIValidation,
         ReadinessBudgetDoesNotApplyWorkloadDefaultsWithoutReadinessWait)
    {
        const char* argv[] = {"RenderVerseSamples"};

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;

        const RVX::SampleWorkloadProfile workload =
            RVX::BuildSampleWorkloadProfile(
                RVX::SampleWorkloadScale::Qualification);
        const RVX::SampleReadinessWaitBudget budget =
            RVX::ResolveSampleReadinessWaitBudget(options, &workload);
        EXPECT_EQ(budget.timeoutMs, options.readyTimeoutMs);
        EXPECT_EQ(budget.maximumFrames, options.readyMaxFrames);
    }

    TEST(SampleCLIValidation, ParsesModelViewerLifetimeQualification)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--sample", "model-viewer",
            "--backend", "dx12",
            "--render-path", "gpu-driven",
            "--deterministic-orbit",
            "--lifetime-report", "artifacts/lifetime.json",
            "--lifetime-warmup-frames", "120",
            "--lifetime-observation-frames", "480",
            "--lifetime-min-duration-ms", "300000",
            "--lifetime-resize-interval", "2400",
            "--lifetime-resize-settle-frames", "60",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;
        EXPECT_TRUE(options.HasLifetimeQualification());
        EXPECT_TRUE(options.waitReady);
        EXPECT_TRUE(options.deterministicCameraOrbit);
        EXPECT_EQ(options.common.frames, 1u);
        EXPECT_EQ(options.renderPath, RVX::SampleRenderPath::GPUDriven);
        EXPECT_EQ(options.lifetimeConfig.warmupFrames, 120u);
        EXPECT_EQ(options.lifetimeConfig.observationFrames, 480u);
        EXPECT_EQ(options.lifetimeConfig.minimumDurationMs, 300000u);
        EXPECT_EQ(options.lifetimeConfig.resizeIntervalFrames, 2400u);
        EXPECT_EQ(options.lifetimeConfig.resizeSettleFrames, 60u);
    }

    TEST(SampleCLIValidation, LifetimeQualificationRequiresFormalOrbitPath)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--sample", "model-viewer",
            "--backend", "dx12",
            "--lifetime-report", "artifacts/lifetime.json",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error));
        EXPECT_NE(error.find("--deterministic-orbit"), std::string::npos);
    }

    TEST(SampleCLIValidation, ParsesFrameworkAssessmentProfileAndBaseline)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--sample", "scene-lifecycle",
            "--backend", "vulkan",
            "--assessment-report", "artifacts/assessment.json",
            "--assessment-profile", "qualification",
            "--assessment-baseline", "baselines/vulkan.json",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;
        EXPECT_TRUE(options.HasFrameworkAssessment());
        EXPECT_TRUE(options.waitReady);
        EXPECT_EQ(options.common.frames, 600u);
        EXPECT_EQ(options.assessmentProfile,
                  RVX::SampleAssessmentProfile::Qualification);
        EXPECT_EQ(options.assessmentBaselinePath,
                  "baselines/vulkan.json");
        EXPECT_STREQ(RVX::GetSampleAssessmentProfileName(
                         options.assessmentProfile),
                     "qualification");
    }

    TEST(SampleCLIValidation, AssessmentBaselineRequiresAssessmentReport)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--assessment-baseline", "baseline.json",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error));
        EXPECT_NE(error.find("--assessment-report"), std::string::npos);
    }

    TEST(SampleCLIValidation, ParsesStrictRuntimeOnlyCookedShaderRoot)
    {
        const char* argv[] = {
            "RenderVerseSamples",
            "--sample", "water-surface",
            "--backend", "dx12",
            "--runtime-only-composition",
            "--cooked-shader-root", "Artifacts/Shaders/DX12",
        };

        RVX::SampleRunnerCLIOptions options;
        std::string error;
        ASSERT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(argv)), argv, options, &error))
            << error;
        EXPECT_TRUE(options.runtimeOnlyComposition);
        EXPECT_EQ(options.cookedShaderRoot,
                  std::filesystem::path("Artifacts/Shaders/DX12"));
    }

    TEST(SampleCLIValidation, StrictRuntimeOnlyCookedShaderRootIsFailClosed)
    {
        const char* missingRoot[] = {
            "RenderVerseSamples", "--runtime-only-composition",
        };
        RVX::SampleRunnerCLIOptions missingRootOptions;
        std::string missingRootError;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(missingRoot)), missingRoot,
            missingRootOptions, &missingRootError));
        EXPECT_NE(missingRootError.find("--cooked-shader-root"),
                  std::string::npos);

        const char* missingMode[] = {
            "RenderVerseSamples", "--cooked-shader-root", "Artifacts/Shaders/DX12",
        };
        RVX::SampleRunnerCLIOptions missingModeOptions;
        std::string missingModeError;
        EXPECT_FALSE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(missingMode)), missingMode,
            missingModeOptions, &missingModeError));
        EXPECT_NE(missingModeError.find("--runtime-only-composition"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation, CurrentReportWritesRuntimeOnlyCompositionEvidence)
    {
        RVX::SampleReport report;
        report.schemaVersion = RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        report.runtimeComposition.runtimeOnlyComposition = true;
        report.runtimeComposition.cookedShaderProvider = true;
        report.runtimeComposition.sourceShaderFallbackEnabled = false;
        report.runtimeComposition.cookedResourcePolicy = true;
        report.runtimeComposition.cookedShaderRoot = "Artifacts/Shaders/DX12";
        report.runtimeComposition.cookedResourceRoot = "Assets/Samples/cooked/water";
        report.runtimeComposition.shaderProgramProvider = "CookedShaderArtifactV2";

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();
        EXPECT_NE(json.find("\"runtimeComposition\": {"), std::string::npos);
        EXPECT_NE(json.find("\"runtimeOnlyComposition\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"cookedShaderProvider\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"sourceShaderFallbackEnabled\": false"),
                  std::string::npos);
        EXPECT_NE(json.find("\"qualifiedCookedShaderProvider\": true"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation, NonSmokeAssessmentProfilesRequireAssessmentReport)
    {
        for (const char* profile : {"qualification", "benchmark"})
        {
            const char* argv[] = {
                "RenderVerseSamples",
                "--sample", "rendering-stress",
                "--assessment-profile", profile,
            };

            RVX::SampleRunnerCLIOptions options;
            std::string error;
            EXPECT_FALSE(RVX::ParseSampleRunnerCLI(
                static_cast<int>(std::size(argv)), argv, options, &error));
            EXPECT_NE(error.find("--assessment-report"), std::string::npos);
        }

        const char* accepted[] = {
            "RenderVerseSamples",
            "--sample", "rendering-stress",
            "--assessment-profile", "benchmark",
            "--assessment-report", "artifacts/benchmark-assessment.json",
        };
        RVX::SampleRunnerCLIOptions options;
        std::string error;
        EXPECT_TRUE(RVX::ParseSampleRunnerCLI(
            static_cast<int>(std::size(accepted)), accepted, options, &error))
            << error;
        EXPECT_TRUE(options.HasFrameworkAssessment());
        EXPECT_EQ(options.assessmentProfile,
                  RVX::SampleAssessmentProfile::Benchmark);
    }

    TEST(SampleCLIValidation, RetirementSurfaceAllowsTransientLossAndReportsPersistentLossOnce)
    {
        RVX::HAL::NativeSurfaceDesc surface{};
        surface.platform = RVX::HAL::NativeSurfacePlatform::Win32;
        surface.nativeWindow = 1;
        surface.width = 2560;
        surface.height = 1440;
        surface.generation = 1;
        RVX::SampleRunnerTestAccess::RetirementSurface guard;
        RVX::SampleReport report;
        report.pass = true;
        std::string error;
        const auto canRetry = [&]() {
            return guard.CanRetry(surface, RVX::RHIBackendType::DX12, report, error);
        };
        ASSERT_TRUE(canRetry());
        surface.width = 0;
        EXPECT_TRUE(canRetry());
        surface.width = 2560;
        EXPECT_TRUE(canRetry());
        surface.height = 0;
        surface.generation = 2;
        EXPECT_TRUE(canRetry());
        EXPECT_TRUE(report.pass);
        EXPECT_TRUE(error.empty());
        EXPECT_FALSE(canRetry());
        EXPECT_FALSE(report.pass);
        EXPECT_NE(error.find("2560x0, generation=2"), std::string::npos);
        surface.height = 1440;
        EXPECT_FALSE(canRetry());
        EXPECT_EQ(error, guard.failure);
        ASSERT_EQ(report.resourceDiagnostics.size(), 1u);
        EXPECT_EQ(report.resourceDiagnostics[0], "failure=" + error);
    }

    TEST(SampleCLIValidation, RetirementSurfaceChecksActualBackendAndPreservesFirstFailure)
    {
        for (const auto backend : {RVX::RHIBackendType::DX12, RVX::RHIBackendType::Vulkan})
        {
            RVX::HAL::NativeSurfaceDesc surface{};
            surface.platform = RVX::HAL::NativeSurfacePlatform::Win32;
            surface.nativeWindow = backend == RVX::RHIBackendType::Vulkan ? 1u : 0u;
            surface.backendWindow = backend == RVX::RHIBackendType::DX12 ? 1u : 0u;
            surface.width = 2560;
            surface.height = 1440;
            surface.generation = 1;
            RVX::SampleRunnerTestAccess::RetirementSurface guard;
            RVX::SampleReport report;
            report.pass = true;
            std::string error = "Earlier capture failure";
            ASSERT_TRUE(guard.CanRetry(surface, backend, report, error));
            ASSERT_FALSE(guard.CanRetry(surface, backend, report, error));
            EXPECT_FALSE(report.pass);
            EXPECT_EQ(error, "Earlier capture failure");
            EXPECT_FALSE(guard.failure.empty());
            EXPECT_EQ(report.resourceDiagnostics.size(), 1u);
        }
    }

    TEST(SampleCLIValidation, LifetimeSurfaceRejectsUnrequestedResizeAndGenerationChange)
    {
        RVX::SampleSurfaceQualification surface;
        surface.Begin(320, 180, 7);
        EXPECT_EQ(surface.Observe(320, 180, 7), RVX::SampleSurfaceObservation::Stable);
        EXPECT_EQ(surface.Observe(3747, 2126, 8), RVX::SampleSurfaceObservation::UnexpectedChange);
        EXPECT_EQ(surface.Observe(320, 180, 8), RVX::SampleSurfaceObservation::UnexpectedChange);
        EXPECT_EQ(surface.Observe(320, 180, 7), RVX::SampleSurfaceObservation::Stable);
    }

    TEST(SampleCLIValidation, LifetimeSurfaceOnlyAcceptsExactAuthorizedTransition)
    {
        RVX::SampleSurfaceQualification surface;
        surface.Begin(320, 180, 7);
        EXPECT_FALSE(surface.Request(0, 180));
        EXPECT_FALSE(surface.Request(320, 180));
        ASSERT_TRUE(surface.Request(352, 198));
        EXPECT_FALSE(surface.Request(640, 360));
        EXPECT_EQ(surface.Observe(320, 180, 7), RVX::SampleSurfaceObservation::AwaitingResize);
        EXPECT_EQ(surface.Observe(352, 198, 7), RVX::SampleSurfaceObservation::UnexpectedChange);
        EXPECT_EQ(surface.Observe(640, 360, 8), RVX::SampleSurfaceObservation::UnexpectedChange);
        EXPECT_EQ(surface.Observe(352, 198, 8), RVX::SampleSurfaceObservation::ResizeAccepted);
        EXPECT_EQ(surface.Observe(352, 198, 8), RVX::SampleSurfaceObservation::Stable);
        ASSERT_TRUE(surface.Request(320, 180));
        EXPECT_EQ(surface.Observe(320, 180, 9), RVX::SampleSurfaceObservation::ResizeAccepted);
    }

    TEST(SampleCLIValidation, LifetimeQualificationAcceptsStablePlateau)
    {
        RVX::SampleLifetimeQualificationConfig config;
        config.warmupFrames = 2;
        config.observationFrames = 3;
        RVX::SampleLifetimeQualificationMetadata metadata;
        metadata.sampleName = "model-viewer";
        metadata.assetId = "porsche";
        metadata.backend = RVX::RHIBackendType::DX12;
        metadata.renderPath = "direct";
        metadata.deterministicOrbit = true;
        RVX::SampleLifetimeQualification qualification(config, metadata);
        const RVX::SampleProcessMemorySnapshot memory{
            true,
            512ULL * 1024ULL * 1024ULL,
        };

        for (RVX::uint64 frame = 1; frame <= 5; ++frame)
        {
            qualification.Observe(MakeLifetimeSnapshot(frame),
                                  memory,
                                  frame * 16ULL);
        }

        ASSERT_TRUE(qualification.IsComplete());
        EXPECT_FALSE(qualification.HasFailed());
        const auto& report = qualification.GetReport();
        EXPECT_TRUE(report.pass);
        EXPECT_EQ(report.warmupFramesObserved, 2u);
        EXPECT_EQ(report.observationFramesObserved, 3u);
        EXPECT_EQ(report.plateauCount, 1u);
        EXPECT_TRUE(report.failures.empty());
    }

    TEST(SampleCLIValidation, LifetimeQualificationFailsOnPoolGrowth)
    {
        RVX::SampleLifetimeQualificationConfig config;
        config.warmupFrames = 1;
        config.observationFrames = 2;
        RVX::SampleLifetimeQualification qualification(config, {});
        const RVX::SampleProcessMemorySnapshot memory{};

        qualification.Observe(MakeLifetimeSnapshot(1, 4), memory, 1);
        qualification.Observe(MakeLifetimeSnapshot(2, 5), memory, 2);

        ASSERT_TRUE(qualification.HasFailed());
        ASSERT_FALSE(qualification.GetReport().failures.empty());
        EXPECT_NE(qualification.GetReport().failures.front().find(
                      "Physical texture allocation count"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation, LifetimeQualificationFailsOnNativeValidationError)
    {
        RVX::SampleLifetimeQualificationConfig config;
        config.warmupFrames = 1;
        config.observationFrames = 1;
        RVX::SampleLifetimeQualification qualification(config, {});
        RVX::RenderDiagnosticsSnapshot diagnostics = MakeLifetimeSnapshot(1);
        diagnostics.nativeValidation.errorCount = 1;

        qualification.Observe(diagnostics, {}, 1);

        ASSERT_TRUE(qualification.HasFailed());
        ASSERT_FALSE(qualification.GetReport().failures.empty());
        EXPECT_NE(qualification.GetReport().failures.front().find(
                      "Native graphics validation"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         LifetimeQualificationRejectsUnexpectedSurfaceFrameDrops)
    {
        RVX::SampleLifetimeQualificationConfig config;
        config.warmupFrames = 1;
        config.observationFrames = 2;
        RVX::SampleLifetimeQualification qualification(config, {});

        qualification.Observe(MakeLifetimeSnapshot(1), {}, 1);
        RVX::RenderDiagnosticsSnapshot dropped = MakeLifetimeSnapshot(2);
        dropped.frameTransport.surfaceIncompatibleDrops = 1;
        qualification.Observe(dropped, {}, 2);

        ASSERT_TRUE(qualification.HasFailed());
        ASSERT_FALSE(qualification.GetReport().failures.empty());
        EXPECT_NE(qualification.GetReport().failures.front().find(
                      "Surface-incompatible frame drop count"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation, RejectsInvalidDimensions)
    {
        const char* argv[] = {"BasicRHI", "--width", "0"};

        RVX::SampleCLIOptions options;
        std::string error;
        EXPECT_FALSE(RVX::ParseSampleCLI(
            static_cast<int>(std::size(argv)),
            argv,
            options,
            &error));
        EXPECT_NE(error.find("--width"), std::string::npos);
    }

    TEST(SampleCLIValidation, WritesReportJsonContract)
    {
        RVX::SampleReport report;
        report.sampleName = "BasicRHI";
        report.requestedBackend = RVX::RHIBackendType::DX12;
        report.backend = RVX::RHIBackendType::DX12;
        report.frameCount = 1;
        report.width = 320;
        report.height = 180;
        report.quality = "default";
        report.renderPath = "gpu-driven";
        report.requestedRenderPath = "gpu-driven";
        report.actualRenderPath = "gpu-driven";
        report.requestedPhysicsBackend = "auto";
        report.actualPhysicsBackend = "built-in";
        report.physicsBackendFallbackActive = false;
        report.physicsDiagnosticsAvailable = true;
        report.ecsDiagnostics.available = true;
        report.ecsDiagnostics.sceneRuntimeId = 71;
        report.ecsDiagnostics.sceneSnapshotRevision = 19;
        report.ecsDiagnostics.entityCount = 4;
        report.ecsDiagnostics.physicsBodySideTableEntryCount = 2;
        report.ecsDiagnostics.legacyFallbackCount = 0;
        report.enabledFeatures = {"RHI", "RenderGraph"};
        report.unsupportedFeatures = {"ScreenshotCapture"};
        report.fallbackReasons = {"BasicRHI does not capture screenshots yet"};
        report.resourceDiagnostics = {"fixture loaded"};
        report.assetId = "fixture";
        report.assetPath = "fixture.gltf";
        report.assetKind = "model";
        report.catalogPath = "catalog.json";
        report.assetRoot = "Assets/Samples";
        report.assetLicenseSpdx = "CC0-1.0";
        report.assetLicenseFile = "LICENSE.txt";
        report.assetSourceName = "Generated fixture";
        report.assetSourceUri = "https://example.invalid/fixture";
        report.assetAuthor = "RenderVerseX contributors";
        report.assetAttribution = "Generated for automated validation.";
        report.assetRedistributable = true;
        report.assetLoaded = true;
        RVX::SampleReportAsset environment;
        environment.role = "environment";
        environment.id = "studio";
        environment.path = "studio.hdr";
        environment.kind = "environment";
        environment.licenseSpdx = "CC0-1.0";
        environment.redistributable = true;
        environment.loaded = true;
        report.assets.push_back(environment);
        report.readiness.waitRequested = true;
        report.readiness.ready = true;
        report.readiness.minimumFrames = 8;
        report.readiness.maximumFrames = 120;
        report.readiness.timeoutMs = 30000;
        report.renderDiagnostics.available = true;
        report.renderDiagnostics.renderAttempted = true;
        report.renderDiagnostics.rendered = true;
        report.renderDiagnostics.graphBuilt = true;
        report.renderDiagnostics.graphCompiled = true;
        report.renderDiagnostics.renderGraphTotalPasses = 3;
        report.renderDiagnostics.postProcessActualExecution =
            MakeQualifiedPostProcessActualExecution(67);
        const RVX::RenderDiagnosticsSnapshot toonSnapshot =
            MakeSuccessfulToonDiagnosticsSnapshot(67);
        report.renderDiagnostics.toonLightingActualExecution =
            RVX::ProjectSampleToonLightingExecutionDiagnostics(toonSnapshot);
        report.renderDiagnostics.toonOutlineActualExecution =
            RVX::ProjectSampleToonOutlineExecutionDiagnostics(toonSnapshot);
        report.renderDiagnostics.transparentAlphaBlendDrawCount = 1;
        report.renderDiagnostics.transparentPremultipliedDrawCount = 2;
        report.renderDiagnostics.transparentAdditiveDrawCount = 3;
        report.renderDiagnostics.transparentThinTransmissionDrawCount = 4;
        report.renderDiagnostics.transparentOpaqueSceneColorPyramidReady = true;
        report.renderDiagnostics.transparentOpaqueSceneColorPyramidBuilt = true;
        report.renderDiagnostics.transparentReactiveMaskAttachmentBound = true;
        report.renderDiagnostics.transparentReactiveMaskWriteDrawCount = 4;
        report.renderDiagnostics.transparentPriorityBucketCount = 4;
        report.renderDiagnostics.transparentFallbackCount = 0;
        report.renderDiagnostics.nativeValidationAvailable = true;
        report.renderDiagnostics.nativeValidationEnabled = true;
        report.renderDiagnostics.nativeValidationReadComplete = true;
        report.renderDiagnostics.nativeValidationWarningCount = 2;
        report.renderDiagnostics.nativeValidationErrorCount = 3;
        report.renderDiagnostics.nativeValidationCorruptionCount = 4;
        report.renderDiagnostics.directionalShadowSamplingEnabled = true;
        report.renderDiagnostics.directionalShadowReason = "Enabled";
        report.renderDiagnostics.gpuDrivenPolicyDecisionAvailable = true;
        report.renderDiagnostics.gpuDrivenRequestedMode = "ForceEnabled";
        report.renderDiagnostics.gpuDrivenPolicyReason = "None";
        report.renderDiagnostics.gpuDrivenQualification = "Qualified";
        report.renderDiagnostics.gpuDrivenEnabled = true;
        report.renderDiagnostics.gpuDrivenGraphPassRecorded = true;
        report.renderDiagnostics.gpuDrivenExecutionRecorded = true;
        report.renderDiagnostics.gpuDrivenOpaqueIndirectSubmitted = true;
        report.renderDiagnostics.gpuDrivenOpaqueIndirectBatchCount = 2;
        report.renderDiagnostics.gpuDrivenOpaqueSubmittedSourcePacketCount = 12;
        report.renderDiagnostics.opaqueExecutionCompleted = true;
        report.renderDiagnostics.opaqueExecutedDrawCountAvailable = true;
        report.renderDiagnostics.opaqueExecutedDrawCount = 12;
        report.renderDiagnostics.opaqueMaterialBindingsAvailable = true;
        report.renderDiagnostics.opaqueMaterialBindingCount = 12;
        report.renderDiagnostics.opaqueMaterialFallbackBindingCount = 0;
        report.renderDiagnostics.opaqueMaterialTextureFlags = 4;
        report.renderDiagnostics.opaqueMaterialFallbackTextureFlags = 0;
        report.renderDiagnostics.renderPolicySelectedTier = "IndirectGrouped";
        report.renderDiagnostics.renderPolicyExecutedTier = "IndirectGrouped";
        report.renderDiagnostics.renderPolicyRequestAvailable = true;
        report.renderDiagnostics.renderPolicyPlanAvailable = true;
        report.renderDiagnostics.renderPolicyReportAvailable = true;
        report.renderDiagnostics.renderPolicyRequestFrameSequence = 1;
        report.renderDiagnostics.renderPolicyPlanFrameSequence = 1;
        report.renderDiagnostics.renderPolicyReportFrameSequence = 1;
        report.renderDiagnostics.completedPresentedFrameSequence = 1;
        report.renderDiagnostics.renderPolicyRequestedMode = "ForceEnabled";
        report.renderDiagnostics.renderPolicyExecutionStatus = "Completed";
        report.renderDiagnostics.gpuSceneOpaqueQualification.requested = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.required = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.submissionAccepted = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.completionObserved = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.compared = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.matched = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.inputCoverageCompared = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.inputCoverageMatched = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.directVisibilityCoverageCompared = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.directVisibilityCoverageMatched = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.cullOutputsCompared = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.cullOutputsMatched = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.indirectArgumentsCompared = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.indirectArgumentsMatched = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.rasterPayloadCompared = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.rasterPayloadMatched = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification.expectedInputPacketCount = 7;
        report.renderDiagnostics.gpuSceneOpaqueQualification.expectedGPUInputPacketCount = 4;
        report.renderDiagnostics.gpuSceneOpaqueQualification.observedGPUInputPacketCount = 4;
        report.renderDiagnostics.gpuSceneOpaqueQualification.expectedDirectVisiblePacketCount = 3;
        report.renderDiagnostics.gpuSceneOpaqueQualification.observedGPUVisiblePacketCount = 4;
        report.renderDiagnostics.gpuSceneOpaqueQualification.missingDirectVisiblePacketCount = 0;
        report.renderDiagnostics.gpuSceneOpaqueQualification.gpuOnlyVisiblePacketCount = 1;
        report.renderDiagnostics.gpuSceneOpaqueQualification.directInputPacketCount = 2;
        report.renderDiagnostics.gpuSceneOpaqueQualification.skippedInputPacketCount = 1;
        report.renderDiagnostics.gpuSceneOpaqueQualification.expectedGPUInputIdentityHash = 17;
        report.renderDiagnostics.gpuSceneOpaqueQualification.observedGPUInputIdentityHash = 17;
        report.renderDiagnostics.gpuSceneOpaqueQualification.planPacketIdentityHash = 19;
        report.renderDiagnostics.gpuSceneOpaqueQualification.expectedDirectVisibleIdentityHash = 23;
        report.renderDiagnostics.gpuSceneOpaqueQualification.observedGPUVisibleIdentityHash = 29;
        report.renderDiagnostics.gpuSceneOpaqueQualification.expectedRasterPayloadHash = 31;
        report.renderDiagnostics.gpuSceneOpaqueQualification.observedRasterPayloadHash = 37;
        report.renderDiagnostics.gpuSceneOpaqueQualification.expectedIndirectArgumentsHash = 41;
        report.renderDiagnostics.gpuSceneOpaqueQualification.observedIndirectArgumentsHash = 43;
        report.renderDiagnostics.directOpaqueRasterTranscript = {
            true, 3u, 47u, 53u, 59u, 61u, 67u, 71u};
        report.renderDiagnostics.gpuSceneOpaqueQualification
            .tierOneRasterTranscript = {true, 3u, 47u, 53u, 59u, 61u, 67u, 71u};
        report.renderDiagnostics.gpuSceneOpaqueQualification
            .tierOneRasterTranscriptReference = {
                true, 3u, 47u, 53u, 59u, 61u, 67u, 71u};
        report.renderDiagnostics.gpuSceneOpaqueQualification
            .tierOneRasterTranscriptCompared = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification
            .tierOneRasterTranscriptMatched = true;
        report.renderDiagnostics.gpuSceneOpaqueQualification
            .firstRasterTranscriptMismatchEntry = RVX::RVX_INVALID_INDEX;
        report.renderDiagnostics.gpuSceneOpaqueQualification.cpuPayloadBytes = 256;
        report.renderDiagnostics.gpuSceneOpaqueQualification.capturedTier = "IndirectGrouped";
        report.renderDiagnostics.gpuSceneQualificationTargetFrameSequence = 67;
        report.renderDiagnostics.gpuSceneQualificationTargetPublishedSequence = 67;
        report.renderDiagnostics.gpuSceneQualificationTargetSubmittedSequence = 67;
        report.renderDiagnostics.gpuSceneQualificationTargetPresentedSequence = 67;
        report.renderDiagnostics.directOpaqueRasterReadbackQualification = {
            true, true, true, true, true, true, true, true, true, true,
            "None", 67u, 9u, 1u, RVX::RVX_INVALID_INDEX,
            RVX::RVX_INVALID_INDEX, 256u, 71u,
            {true, 3u, 47u, 53u, 59u, 61u, 67u, 71u},
            {true, 3u, 47u, 53u, 59u, 61u, 67u, 71u}};
        report.renderDiagnostics
            .directOpaqueRasterReadbackQualificationTargetFrameSequence = 67;
        report.renderDiagnostics
            .directOpaqueRasterReadbackQualificationTargetPublishedSequence = 67;
        report.renderDiagnostics
            .directOpaqueRasterReadbackQualificationTargetSubmittedSequence = 67;
        report.renderDiagnostics
            .directOpaqueRasterReadbackQualificationTargetPresentedSequence = 67;
        report.pass = true;

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();

        EXPECT_NE(json.find("\"schemaId\": \"RVX.SampleReport\""), std::string::npos);
        EXPECT_NE(json.find("\"schemaVersion\": 36"), std::string::npos);
        EXPECT_NE(json.find("\"sampleName\": \"BasicRHI\""), std::string::npos);
        EXPECT_NE(json.find("\"category\": \"sample\""), std::string::npos);
        EXPECT_NE(json.find("\"requestedBackend\": \"dx12\""), std::string::npos);
        EXPECT_NE(json.find("\"backend\": \"dx12\""), std::string::npos);
        EXPECT_NE(json.find("\"frameCount\": 1"), std::string::npos);
        EXPECT_NE(json.find("\"renderPath\": \"gpu-driven\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"requestedRenderPath\": \"gpu-driven\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"actualRenderPath\": \"gpu-driven\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"required\": true"), std::string::npos);
        EXPECT_NE(json.find("\"inputCoverageMatched\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"directVisibilityCoverageMatched\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"cullOutputsMatched\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"indirectArgumentsMatched\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"rasterPayloadMatched\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"gpuOnlyVisiblePacketCount\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find(
                      "\"gpuDrivenOpaqueSubmittedSourcePacketCount\": 12"),
                  std::string::npos);
        EXPECT_NE(json.find("\"expectedIndirectArgumentsHash\": 41"),
                  std::string::npos);
        EXPECT_NE(json.find("\"directOpaqueRasterTranscript\": {"),
                  std::string::npos);
        EXPECT_NE(json.find("\"directOpaqueRasterReadbackQualification\": {"),
                  std::string::npos);
        EXPECT_NE(json.find("\"allDirectDrawsInstanced\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"directOpaqueRasterReadbackQualificationTargetFrameSequence\": 67"),
                  std::string::npos);
        EXPECT_NE(json.find("\"tierOneRasterTranscript\": {"),
                  std::string::npos);
        EXPECT_NE(json.find("\"orderedIdentityHash\": 47"),
                  std::string::npos);
        EXPECT_NE(json.find("\"consumedPayloadHash\": 53"),
                  std::string::npos);
        EXPECT_NE(json.find("\"unorderedIdentityHash\": 59"),
                  std::string::npos);
        EXPECT_NE(json.find("\"unorderedConsumedPayloadHash\": 67"),
                  std::string::npos);
        EXPECT_NE(json.find("\"gpuSceneQualificationTargetFrameSequence\": 67"),
                  std::string::npos);
        EXPECT_NE(json.find("\"gpuSceneQualificationTargetPublishedSequence\": 67"),
                  std::string::npos);
        EXPECT_NE(json.find("\"capturedTier\": \"IndirectGrouped\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"requestedPhysicsBackend\": \"auto\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"actualPhysicsBackend\": \"built-in\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"physicsBackendFallbackActive\": false"),
                  std::string::npos);
        EXPECT_NE(json.find("\"physicsDiagnosticsAvailable\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"ecsDiagnostics\": {"), std::string::npos);
        EXPECT_NE(json.find("\"sceneRuntimeId\": 71"), std::string::npos);
        EXPECT_NE(json.find("\"sceneSnapshotRevision\": 19"),
                  std::string::npos);
        EXPECT_NE(json.find("\"entityCount\": 4"), std::string::npos);
        EXPECT_NE(json.find("\"physicsBodySideTableEntryCount\": 2"),
                  std::string::npos);
        EXPECT_NE(json.find("\"legacyFallbackCount\": 0"),
                  std::string::npos);
        EXPECT_NE(json.find("\"enabledFeatures\": [\"RHI\", \"RenderGraph\"]"),
                  std::string::npos);
        EXPECT_NE(json.find("\"unsupportedFeatures\": [\"ScreenshotCapture\"]"),
                  std::string::npos);
        EXPECT_NE(json.find("\"fallbackReasons\": [\"BasicRHI does not capture screenshots yet\"]"),
                  std::string::npos);
        EXPECT_NE(json.find("\"resourceDiagnostics\": [\"fixture loaded\"]"),
                  std::string::npos);
        EXPECT_NE(json.find("\"assetId\": \"fixture\""), std::string::npos);
        EXPECT_NE(json.find("\"assetKind\": \"model\""), std::string::npos);
        EXPECT_NE(json.find("\"catalogPath\": \"catalog.json\""), std::string::npos);
        EXPECT_NE(json.find("\"assetRoot\": \"Assets/Samples\""), std::string::npos);
        EXPECT_NE(json.find("\"assetLicenseSpdx\": \"CC0-1.0\""), std::string::npos);
        EXPECT_NE(json.find("\"assetLicenseFile\": \"LICENSE.txt\""), std::string::npos);
        EXPECT_NE(json.find("\"assetSourceName\": \"Generated fixture\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"assetSourceUri\": \"https://example.invalid/fixture\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"assetAuthor\": \"RenderVerseX contributors\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"assetAttribution\": \"Generated for automated validation.\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"assetRedistributable\": true"), std::string::npos);
        EXPECT_NE(json.find("\"assetLoaded\": true"), std::string::npos);
        EXPECT_NE(json.find("\"assets\": ["), std::string::npos);
        EXPECT_NE(json.find("\"role\": \"environment\", \"id\": \"studio\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"readiness\": {"), std::string::npos);
        EXPECT_NE(json.find("\"waitRequested\": true"), std::string::npos);
        EXPECT_NE(json.find("\"ready\": true"), std::string::npos);
        EXPECT_NE(json.find("\"minimumFrames\": 8"), std::string::npos);
        EXPECT_NE(json.find("\"maximumFrames\": 120"), std::string::npos);
        EXPECT_NE(json.find("\"timeoutMs\": 30000"), std::string::npos);
        EXPECT_NE(json.find("\"scenario\": {"), std::string::npos);
        EXPECT_NE(json.find("\"contractRevision\": 0"), std::string::npos);
        EXPECT_NE(json.find("\"phase\": \"not-applicable\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"renderDiagnostics\": {"), std::string::npos);
        EXPECT_NE(json.find("\"renderGraphTotalPasses\": 3"), std::string::npos);
        EXPECT_NE(json.find("\"postProcessActualExecution\": {"),
                  std::string::npos);
        EXPECT_NE(json.find("\"executionReceiptSchemaVersion\": 13"),
                  std::string::npos);
        EXPECT_NE(json.find("\"presentedFrameAligned\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"postProcessFeatureExecuted\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"postProcessReceiptStructurallyValid\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"inputColorDomain\": \"scene-linear-hdr\""),
                  std::string::npos);
        EXPECT_NE(json.find(
                      "\"plannedOutputColorDomain\": \"display-encoded-ldr\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"storedOutputColorDomain\": \"display-encoded-ldr\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"finalOutputFormat\": \"rgba8-unorm\""),
                  std::string::npos);
        EXPECT_NE(json.find(
                      "\"toneMappingTransfer\": \"scene-linear-to-display-encoded\""),
                  std::string::npos);
        EXPECT_NE(json.find(
                      "\"presentationTransfer\": \"scene-linear-to-display-encoded\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"qualified\": true"), std::string::npos);
        EXPECT_NE(json.find("\"toonLightingActualExecution\": {"),
                  std::string::npos);
        EXPECT_NE(json.find("\"programFamily\": \"toon-lit-v2\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"toonOutlineActualExecution\": {"),
                  std::string::npos);
        EXPECT_NE(json.find("\"outlinedPixelCount\": 128"),
                  std::string::npos);
        EXPECT_NE(json.find("\"transparentAlphaBlendDrawCount\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"transparentPremultipliedDrawCount\": 2"),
                  std::string::npos);
        EXPECT_NE(json.find("\"transparentAdditiveDrawCount\": 3"),
                  std::string::npos);
        EXPECT_NE(json.find("\"transparentThinTransmissionDrawCount\": 4"),
                  std::string::npos);
        EXPECT_NE(json.find("\"transparentOpaqueSceneColorPyramidBuilt\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"transparentReactiveMaskWriteDrawCount\": 4"),
                  std::string::npos);
        EXPECT_EQ(json.find("\"renderWidth\""), std::string::npos);
        EXPECT_NE(json.find("\"temporalAAQualified\": false"),
                  std::string::npos);
        EXPECT_NE(json.find("\"nativeValidationAvailable\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"nativeValidationEnabled\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"nativeValidationReadComplete\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"nativeValidationWarningCount\": 2"),
                  std::string::npos);
        EXPECT_NE(json.find("\"nativeValidationErrorCount\": 3"),
                  std::string::npos);
        EXPECT_NE(json.find("\"nativeValidationCorruptionCount\": 4"),
                  std::string::npos);
        EXPECT_NE(json.find("\"directionalShadowSamplingEnabled\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"gpuDrivenRequestedMode\": \"ForceEnabled\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"gpuDrivenGraphPassRecorded\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"gpuDrivenOpaqueIndirectSubmitted\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"renderPolicyExecutedTier\": \"IndirectGrouped\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"renderPolicyRequestAvailable\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"renderPolicyRequestFrameSequence\": 1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"renderPolicyExecutionStatus\": \"Completed\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"opaqueExecutionCompleted\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"opaqueExecutedDrawCount\": 12"),
                  std::string::npos);
        EXPECT_NE(json.find("\"opaqueMaterialBindingsAvailable\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"opaqueMaterialBindingCount\": 12"),
                  std::string::npos);
        EXPECT_NE(json.find("\"opaqueMaterialFallbackBindingCount\": 0"),
                  std::string::npos);
        EXPECT_NE(json.find("\"opaqueMaterialTextureFlags\": 4"),
                  std::string::npos);
        EXPECT_NE(json.find("\"opaqueMaterialFallbackTextureFlags\": 0"),
                  std::string::npos);
        EXPECT_NE(json.find("\"pass\": true"), std::string::npos);
    }

    TEST(SampleCLIValidation,
         AssetResidencyEvidenceRemainsIndependentFromScenarioReadiness)
    {
        RVX::SampleReport report;
        report.assetLoaded = true;
        report.readiness.waitRequested = true;
        report.readiness.ready = false;
        report.readiness.reason = "Waiting for final Render retirement";
        RVX::SampleReportAsset model;
        model.role = "model";
        model.id = "verified-model";
        model.loaded = true;
        model.verified = true;
        report.assets.push_back(model);

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();

        EXPECT_NE(json.find("\"assetLoaded\": true"), std::string::npos);
        EXPECT_NE(json.find("\"ready\": false"), std::string::npos);
        EXPECT_NE(json.find("\"loaded\": true"), std::string::npos);
        EXPECT_NE(json.find("Waiting for final Render retirement"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation, BuildReportOnlySampleAddsCategoryAndFallbacks)
    {
        RVX::SampleAppDesc desc;
        desc.sampleName = "BackendInfoSample";
        desc.category = "basic";
        desc.enabledFeatures = {"BackendSelection"};

        RVX::SampleRunContext context;
        context.resolvedBackend = RVX::RHIBackendType::Vulkan;
        context.frameCount = 2;
        context.options.width = 320;
        context.options.height = 180;
        context.options.quality = "low";
        context.options.screenshotPath = "actual.ppm";

        const RVX::SampleReport report = RVX::BuildSampleReport(desc, context);
        EXPECT_EQ(report.sampleName, "BackendInfoSample");
        EXPECT_EQ(report.category, "basic");
        EXPECT_EQ(report.backend, RVX::RHIBackendType::Vulkan);
        EXPECT_EQ(report.frameCount, 2u);
        EXPECT_EQ(report.width, 320u);
        EXPECT_EQ(report.height, 180u);
        EXPECT_EQ(report.schemaVersion, RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION);
        EXPECT_EQ(report.renderPath, "auto");
        EXPECT_EQ(report.requestedRenderPath, "auto");
        EXPECT_EQ(report.actualRenderPath, "unavailable");
        EXPECT_EQ(report.requestedPhysicsBackend, "unavailable");
        EXPECT_EQ(report.actualPhysicsBackend, "unavailable");
        EXPECT_FALSE(report.physicsDiagnosticsAvailable);
        EXPECT_FALSE(report.physicsBackendFallbackActive);
        EXPECT_EQ(report.scenario.contractRevision, 0u);
        EXPECT_EQ(report.scenario.phase, "not-applicable");
        EXPECT_TRUE(report.pass);
        ASSERT_EQ(report.enabledFeatures.size(), 1u);
        EXPECT_EQ(report.enabledFeatures[0], "BackendSelection");
        EXPECT_NE(std::find(report.unsupportedFeatures.begin(),
                            report.unsupportedFeatures.end(),
                            "ScreenshotCapture"),
                  report.unsupportedFeatures.end());
        EXPECT_NE(std::find(report.unsupportedFeatures.begin(),
                            report.unsupportedFeatures.end(),
                            "QualityProfile"),
                  report.unsupportedFeatures.end());
        ASSERT_GE(report.fallbackReasons.size(), 2u);
    }

    TEST(SampleCLIValidation,
         ScenarioReportReceiptsAreSortedAndDuplicateNamesFailClosed)
    {
        RVX::SampleReport report;
        report.pass = true;
        RVX::SampleFeatureReporter reporter(report);
        reporter.SetScenarioContractRevision(7);
        reporter.SetScenarioPhase("complete");
        ASSERT_TRUE(reporter.AppendScenarioAction(
            {"zebra", 9, 12, 9, true}));
        ASSERT_TRUE(reporter.AppendScenarioAction(
            {"alpha", 4, 8, 4, true}));
        ASSERT_TRUE(reporter.AppendScenarioInvariant(
            {"zebra-invariant", true, "zebra evidence"}));
        ASSERT_TRUE(reporter.AppendScenarioInvariant(
            {"alpha-invariant", true, "alpha evidence"}));
        ASSERT_TRUE(reporter.AppendScenarioMetric({"zebra-metric", 2}));
        ASSERT_TRUE(reporter.AppendScenarioMetric({"alpha-metric", 1}));

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();

        EXPECT_NE(json.find("\"schemaVersion\": 36"), std::string::npos);
        EXPECT_NE(json.find("\"contractRevision\": 7"), std::string::npos);
        EXPECT_NE(json.find("\"phase\": \"complete\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"completedPresentationSequence\": 8"),
                  std::string::npos);
        EXPECT_NE(json.find("\"evidence\": \"alpha evidence\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"value\": 1"), std::string::npos);
        EXPECT_LT(json.find("\"name\": \"alpha\""),
                  json.find("\"name\": \"zebra\""));
        EXPECT_LT(json.find("\"name\": \"alpha-invariant\""),
                  json.find("\"name\": \"zebra-invariant\""));
        EXPECT_LT(json.find("\"name\": \"alpha-metric\""),
                  json.find("\"name\": \"zebra-metric\""));

        EXPECT_FALSE(reporter.AppendScenarioAction(
            {"alpha", 10, 13, 10, true}));
        EXPECT_FALSE(report.pass);
        EXPECT_EQ(report.scenario.actions.size(), 2u);
    }

    TEST(SampleCLIValidation,
         VersionFourReportDistinguishesObservedZeroFromUnavailableSequences)
    {
        RVX::SampleReport report;
        report.schemaVersion = 4;
        report.renderDiagnostics.lastSubmittedFrameSequence =
            RVX::DiagnosticValue<RVX::uint64>::Available(0U);
        report.renderDiagnostics.lastPresentedFrameSequence =
            RVX::DiagnosticValue<RVX::uint64>::Unavailable(
                "Render runtime has not been configured.");
        report.renderDiagnostics.engineUpdateTickCount =
            RVX::DiagnosticValue<RVX::uint64>::Available(2U);

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();

        EXPECT_NE(json.find(
                      "\"lastSubmittedFrameSequence\": {\"available\":true,\"reason\":\"\",\"value\":0}"),
                  std::string::npos);
        EXPECT_NE(json.find(
                      "\"lastPresentedFrameSequence\": {\"available\":false,\"reason\":\"Render runtime has not been configured.\"}"),
                  std::string::npos);
        EXPECT_NE(json.find(
                      "\"engineUpdateTickCount\": {\"available\":true,\"reason\":\"\",\"value\":2}"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         VersionFiveReportPreservesInteriorRenderEvidence)
    {
        RVX::SampleReport report;
        report.schemaVersion = 5;
        auto& diagnostics = report.renderDiagnostics;
        diagnostics.directionalShadowAvailable = true;
        diagnostics.directionalShadowRequested = true;
        diagnostics.directionalShadowSupported = true;
        diagnostics.directionalShadowOutputReady = true;
        diagnostics.directionalShadowRequestedCascadeCount = 3;
        diagnostics.directionalShadowProducedCascadeCount = 3;
        diagnostics.directionalShadowResolvedCascadeCount = 3;
        diagnostics.directionalShadowMapSize = 2048;
        diagnostics.directionalShadowCasterCount = 51;
        diagnostics.directionalShadowDrawCount = 51;
        diagnostics.localLightingAvailable = true;
        diagnostics.pointLightRequestedCount = 8;
        diagnostics.pointLightAdmittedCount = 8;
        diagnostics.pointLightCapacity = 256;
        diagnostics.spotLightRequestedCount = 4;
        diagnostics.spotLightAdmittedCount = 4;
        diagnostics.spotLightCapacity = 128;
        diagnostics.pointShadowRequestedCount = 8;
        diagnostics.pointShadowReason =
            "Point-light shadow atlas is not implemented.";
        diagnostics.spotShadowRequestedCount = 4;
        diagnostics.spotShadowReason =
            "Spot-light shadow atlas is not implemented.";
        diagnostics.hzbRequested = true;
        diagnostics.hzbReason =
            "HZB production and validation are not implemented.";
        diagnostics.transparentAvailable = true;
        diagnostics.transparentOrderValid = true;
        diagnostics.transparentOrderHash = 12345;
        diagnostics.transparentCandidateDrawItemCount = 2;
        diagnostics.transparentPreparedDrawItemCount = 2;
        diagnostics.transparentExecutedPacketCount = 2;
        diagnostics.transparentExecutedDrawCount = 2;
        diagnostics.transparentMaterialBindingCount = 2;

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();

        EXPECT_NE(json.find("\"schemaVersion\": 5"), std::string::npos);
        EXPECT_NE(json.find("\"directionalShadowOutputReady\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"directionalShadowResolvedCascadeCount\": 3"),
                  std::string::npos);
        EXPECT_NE(json.find("\"pointLightAdmittedCount\": 8"),
                  std::string::npos);
        EXPECT_NE(json.find("\"pointLightOverflowCount\": 0"),
                  std::string::npos);
        EXPECT_NE(json.find("\"pointShadowSupported\": false"),
                  std::string::npos);
        EXPECT_NE(json.find("\"hzbRequested\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"transparentOrderHash\": 12345"),
                  std::string::npos);
        EXPECT_NE(json.find("\"transparentExecutedDrawCount\": 2"),
                  std::string::npos);
        EXPECT_NE(json.find("\"transparentExecutionFailed\": false"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         VersionSixReportPreservesIncrementalSceneAndGpuWorkEvidence)
    {
        RVX::SampleReport report;
        report.schemaVersion = 6;
        auto& diagnostics = report.renderDiagnostics;
        diagnostics.gpuDrivenInstanceUploadBytes = 448000;
        diagnostics.gpuDrivenCandidateUploadBytes = 48000;
        diagnostics.directRasterInstanceUploadBytes = 224000;
        diagnostics.directRasterInstanceIndexUploadBytes = 4000;
        diagnostics.extractionAvailable = true;
        diagnostics.extractionActorRebuildCount = 10;
        diagnostics.extractionProxyVisitCount = 10;
        diagnostics.sceneWorkAvailable = true;
        diagnostics.sceneIncrementalUpdateCount = 4;
        diagnostics.sceneStaticReuseCount = 7;
        diagnostics.sceneLastRebuiltObjectCount = 10;
        diagnostics.drawPacketBuildCount = 10;
        diagnostics.drawPacketInvalidationCount = 10;
        diagnostics.gpuSceneAvailable = true;
        diagnostics.gpuScenePublicationAttempted = true;
        diagnostics.gpuScenePublicationPublished = true;
        diagnostics.gpuSceneUpdateCount = 10;
        diagnostics.gpuSceneNoOpCount = 990;
        diagnostics.gpuSceneFrameUploadBytes = 2240;
        diagnostics.gpuSceneFrameUploadRangeCount = 10;

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();

        EXPECT_NE(json.find("\"schemaVersion\": 6"), std::string::npos);
        EXPECT_NE(json.find("\"gpuDrivenInstanceUploadBytes\": 448000"),
                  std::string::npos);
        EXPECT_NE(json.find("\"directRasterInstanceUploadBytes\": 224000"),
                  std::string::npos);
        EXPECT_NE(json.find("\"extractionAvailable\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"extractionActorRebuildCount\": 10"),
                  std::string::npos);
        EXPECT_NE(json.find("\"sceneWorkAvailable\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"sceneLastRebuiltObjectCount\": 10"),
                  std::string::npos);
        EXPECT_NE(json.find("\"drawPacketInvalidationCount\": 10"),
                  std::string::npos);
        EXPECT_NE(json.find("\"gpuScenePublicationPublished\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"gpuSceneNoOpCount\": 990"),
                  std::string::npos);
        EXPECT_NE(json.find("\"gpuSceneFrameUploadBytes\": 2240"),
                  std::string::npos);
        EXPECT_EQ(json.find("\"gpuDrivenActiveRowUploadBytes\""),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         VersionSevenReportPreservesStableGpuCullingRowEvidence)
    {
        RVX::SampleReport report;
        report.schemaVersion = 7;
        auto& diagnostics = report.renderDiagnostics;
        diagnostics.gpuDrivenActiveRowUploadBytes = 640;
        diagnostics.gpuDrivenActiveRowCount = 20;
        diagnostics.gpuDrivenActiveRowHighWatermark = 24;
        diagnostics.gpuDrivenInstancePatchedRowCount = 4;
        diagnostics.gpuDrivenCandidatePatchedRowCount = 4;
        diagnostics.gpuDrivenActiveRowPatchedRowCount = 2;
        diagnostics.gpuDrivenInstanceFullMaterializationCount = 1;
        diagnostics.gpuDrivenCandidateFullMaterializationCount = 2;
        diagnostics.gpuDrivenActiveRowFullMaterializationCount = 3;
        diagnostics.gpuDrivenContinuityFullMaterializationCount = 4;
        diagnostics.gpuDrivenCapacityFullMaterializationCount = 5;

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();

        EXPECT_NE(json.find("\"schemaVersion\": 7"), std::string::npos);
        EXPECT_NE(json.find("\"gpuDrivenActiveRowUploadBytes\": 640"),
                  std::string::npos);
        EXPECT_NE(json.find("\"gpuDrivenActiveRowCount\": 20"),
                  std::string::npos);
        EXPECT_NE(json.find("\"gpuDrivenActiveRowHighWatermark\": 24"),
                  std::string::npos);
        EXPECT_NE(json.find("\"gpuDrivenInstancePatchedRowCount\": 4"),
                  std::string::npos);
        EXPECT_NE(
            json.find("\"gpuDrivenCandidateFullMaterializationCount\": 2"),
            std::string::npos);
        EXPECT_NE(
            json.find("\"gpuDrivenContinuityFullMaterializationCount\": 4"),
            std::string::npos);
        EXPECT_EQ(json.find("\"directRasterInstancePatchedRowCount\""),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         VersionEightReportPreservesDirectPersistentRowEvidence)
    {
        RVX::SampleReport report;
        report.schemaVersion = 8;
        auto& diagnostics = report.renderDiagnostics;
        diagnostics.directRasterInstancePatchedRowCount = 10;
        diagnostics.directRasterIndexPatchedRowCount = 4;
        diagnostics.directRasterActiveInstanceCount = 1000;
        diagnostics.directRasterActiveInstanceCapacity = 1024;
        diagnostics.directRasterInstanceFullMaterializationCount = 2;
        diagnostics.directRasterIndexFullMaterializationCount = 1;

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();

        EXPECT_NE(json.find("\"schemaVersion\": 8"), std::string::npos);
        EXPECT_NE(json.find("\"directRasterInstancePatchedRowCount\": 10"),
                  std::string::npos);
        EXPECT_NE(json.find("\"directRasterIndexPatchedRowCount\": 4"),
                  std::string::npos);
        EXPECT_NE(json.find("\"directRasterActiveInstanceCount\": 1000"),
                  std::string::npos);
        EXPECT_NE(json.find("\"directRasterActiveInstanceCapacity\": 1024"),
                  std::string::npos);
        EXPECT_NE(
            json.find("\"directRasterInstanceFullMaterializationCount\": 2"),
            std::string::npos);
        EXPECT_NE(
            json.find("\"directRasterIndexFullMaterializationCount\": 1"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         VersionNineReportPreservesRangeReceiptEvidenceAndUnavailableState)
    {
        RVX::SampleReport report;
        report.schemaVersion = 9;
        auto& canonical =
            report.renderDiagnostics.gpuDrivenCanonicalInstanceUploadWork;
        canonical.cpuCopiedPayloadBytes = 96;
        canonical.committedPayloadBytes = 96;
        canonical.mappedRangeCount = 2;
        canonical.committedRangeCount = 2;
        canonical.hostVisibilitySynchronizedBytes =
            RVX::DiagnosticValue<RVX::uint64>::Available(128);
        canonical.hostVisibilitySynchronizationScopeRangeCounts[1] = 2;
        canonical.hostVisibilitySynchronizationScopeBytes[1] = 96;
        report.renderDiagnostics.gpuSceneUploadWork.cpuCopiedPayloadBytes = 64;
        report.renderDiagnostics.gpuSceneUploadWork.committedPayloadBytes = 64;
        report.renderDiagnostics.gpuSceneUploadWork.gpuCopyBytes = 64;
        report.renderDiagnostics.gpuSceneUploadWork.gpuCopyRangeCount = 1;
        report.renderDiagnostics.gpuSceneTableUploadWork[
            static_cast<RVX::uint32>(RVX::GPUSceneDiagnosticsTable::Primitives)]
            .committedPayloadBytes = 64;

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();

        EXPECT_NE(json.find("\"schemaVersion\": 9"), std::string::npos);
        EXPECT_NE(json.find("\"gpuDrivenCanonicalInstanceUploadWork\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"cpuCopiedPayloadBytes\": 96"),
                  std::string::npos);
        EXPECT_NE(json.find("\"hostVisibilitySynchronizedBytes\": {\"available\":true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"gpuSceneUploadWork\""), std::string::npos);
        EXPECT_NE(json.find("\"gpuCopyBytes\": 64"), std::string::npos);
        EXPECT_NE(json.find("\"gpuScenePrimitivesUploadWork\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"available\":false"), std::string::npos);
    }

    TEST(SampleCLIValidation,
         VersionTenReportPreservesAcceptedExtractionProvenanceAndTotals)
    {
        RVX::SampleReport report;
        report.schemaVersion = 10;
        auto& diagnostics = report.renderDiagnostics;
        diagnostics.acceptedExtractionDiagnosticsAvailable = true;
        diagnostics.acceptedExtractionPublicationCount = 17;
        diagnostics.acceptedExtractionLastSourceFrameSequence = 42;
        diagnostics.acceptedExtractionLastSceneRevision = 91;
        diagnostics.acceptedExtractionCumulativeFullScanCount = 1;
        diagnostics.acceptedExtractionCumulativeChangeFeedChangeCount = 128;
        diagnostics.acceptedExtractionCumulativeActorRebuildCount = 64;
        diagnostics.acceptedExtractionCumulativeProxyVisitCount = 64;
        diagnostics.acceptedExtractionCumulativeComponentVisitCount = 0;
        diagnostics.acceptedExtractionCumulativeFeatureProviderVisitCount = 0;
        diagnostics.acceptedExtractionContinuityLossCount = 0;

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();

        EXPECT_NE(json.find("\"schemaVersion\": 10"), std::string::npos);
        EXPECT_NE(json.find("\"acceptedExtractionDiagnosticsAvailable\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"acceptedExtractionPublicationCount\": 17"),
                  std::string::npos);
        EXPECT_NE(json.find("\"acceptedExtractionLastSourceFrameSequence\": 42"),
                  std::string::npos);
        EXPECT_NE(json.find("\"acceptedExtractionLastSceneRevision\": 91"),
                  std::string::npos);
        EXPECT_NE(json.find("\"acceptedExtractionCumulativeActorRebuildCount\": 64"),
                  std::string::npos);
        EXPECT_NE(json.find("\"acceptedExtractionCumulativeProxyVisitCount\": 64"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         VersionElevenReportSeparatesExpectedObservedAndVerificationStatus)
    {
        const auto makeIdentity = [](const std::string& digest)
        {
            RVX::Resource::ResourceContentIdentity identity;
            identity.schemaVersion =
                RVX::Resource::RVX_RESOURCE_CONTENT_IDENTITY_SCHEMA_VERSION;
            identity.domain =
                RVX::Resource::ResourceContentIdentityDomain::Source;
            identity.scope =
                RVX::Resource::ResourceContentIdentityScope::SelfContainedArtifact;
            identity.algorithm =
                RVX::Resource::ResourceContentHashAlgorithm::SHA256;
            identity.digest = digest;
            identity.byteCount = 4;
            identity.fileCount = 1;
            return identity;
        };

        const RVX::Resource::ResourceContentIdentity expected = makeIdentity(
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
        const RVX::Resource::ResourceContentIdentity observed = makeIdentity(
            "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
        RVX::SampleReport report;
        report.schemaVersion = 11;

        RVX::SampleReportAsset notRequested;
        notRequested.role = "catalog-only";
        notRequested.expectedContentIdentity = expected;
        report.assets.push_back(notRequested);

        RVX::SampleReportAsset observedOnly;
        observedOnly.role = "observed";
        observedOnly.observedContentIdentity = observed;
        observedOnly.verificationStatus =
            RVX::Resource::ResourceContentVerificationStatus::Observed;
        report.assets.push_back(observedOnly);

        RVX::SampleReportAsset verified;
        verified.role = "verified";
        verified.expectedContentIdentity = expected;
        verified.observedContentIdentity = expected;
        verified.verificationStatus =
            RVX::Resource::ResourceContentVerificationStatus::Verified;
        verified.verified = true;
        verified.packageContentId.schemaVersion = 1;
        verified.packageContentId.algorithm = "sha256";
        verified.packageContentId.digest =
            "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";
        verified.cookedAdmissionRequired = true;
        verified.cookedAdmissionAccepted = true;
        report.assets.push_back(verified);

        RVX::SampleReportAsset unavailable;
        unavailable.role = "unavailable";
        report.assets.push_back(unavailable);

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();

        EXPECT_NE(json.find("\"schemaVersion\": 11"), std::string::npos);
        EXPECT_NE(json.find("\"expectedContentIdentity\": {\"schemaVersion\":1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"observedContentIdentity\": {\"schemaVersion\":1"),
                  std::string::npos);
        EXPECT_NE(json.find("\"verificationStatus\": \"not-requested\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"verificationStatus\": \"observed\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"verificationStatus\": \"verified\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"verified\": true"), std::string::npos);
        EXPECT_NE(json.find("\"verified\": false"), std::string::npos);
        EXPECT_EQ(json.find("\"packageContentId\""), std::string::npos);
        EXPECT_EQ(json.find("\"cook\": {"), std::string::npos);
    }

    TEST(SampleCLIValidation, VersionTwelveReportPreservesCatalogPackageContentId)
    {
        RVX::SampleReport report;
        report.schemaVersion = RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        RVX::SampleReportAsset asset;
        asset.id = "water-bottle";
        asset.sourceContentId.schemaVersion = 1;
        asset.sourceContentId.algorithm = "sha256";
        asset.sourceContentId.digest =
            "4df540b802067f192a7aa38aed524dda141dc23d9cb7a7e6272fc021694198ed";
        asset.sourceContentId.byteCount = 8966700;
        asset.sourceContentId.fileCount = 1;
        report.assets.push_back(asset);

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();
        EXPECT_NE(json.find("\"sourceContentId\""), std::string::npos);
        EXPECT_NE(json.find(asset.sourceContentId.digest), std::string::npos);
        EXPECT_NE(json.find("\"byteCount\": 8966700"), std::string::npos);
        EXPECT_NE(json.find("\"fileCount\": 1"), std::string::npos);
    }

    TEST(SampleCLIValidation,
         VersionTwelveReportSerializesCookAdmissionEvidence)
    {
        const auto makeIdentity = [](RVX::Resource::ResourceContentIdentityDomain domain,
                                     const std::string& digest)
        {
            RVX::Resource::ResourceContentIdentity identity;
            identity.schemaVersion =
                RVX::Resource::RVX_RESOURCE_CONTENT_IDENTITY_SCHEMA_VERSION;
            identity.domain = domain;
            identity.scope =
                RVX::Resource::ResourceContentIdentityScope::SelfContainedArtifact;
            identity.algorithm =
                RVX::Resource::ResourceContentHashAlgorithm::SHA256;
            identity.digest = digest;
            identity.byteCount = 17;
            identity.fileCount = 1;
            return identity;
        };

        RVX::SampleReport report;
        report.schemaVersion = RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        RVX::SampleReportAsset asset;
        asset.id = "casual-female";
        asset.kind = "model";
        asset.packageContentId.schemaVersion = 1;
        asset.packageContentId.algorithm = "sha256";
        asset.packageContentId.digest =
            "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        asset.packageContentId.byteCount = 1234;
        asset.packageContentId.fileCount = 5;
        asset.cookedAdmissionRequired = true;
        asset.cookedAdmissionAccepted = true;
        asset.cookPackageOnly = true;
        asset.actualLoadDomain = "CookedArtifact";
        asset.cookedAdmissionCode = "accepted";
        asset.cookedAdmissionDetail = "manifest and mounted closure verified";
        asset.cookManifestPath = "cooked/CookManifest.rvxmanifest";
        asset.cookedRoot = "cooked";
        asset.declaredCookSourceContentIdentity = makeIdentity(
            RVX::Resource::ResourceContentIdentityDomain::Source,
            "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
        asset.declaredCookedContentIdentity = makeIdentity(
            RVX::Resource::ResourceContentIdentityDomain::CookedArtifact,
            "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc");
        asset.declaredCookManifestContentIdentity = makeIdentity(
            RVX::Resource::ResourceContentIdentityDomain::CookManifest,
            "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd");
        asset.observedCookSourceContentIdentity =
            asset.declaredCookSourceContentIdentity;
        asset.observedCookedContentIdentity =
            asset.declaredCookedContentIdentity;
        asset.observedCookManifestContentIdentity =
            asset.declaredCookManifestContentIdentity;
        asset.cookSettingsHash = "settings-hash";
        asset.cookRecipeHash = "recipe-hash";
        asset.cookToolName = "RVXCook";
        asset.cookToolVersion = "2.0.0";
        report.assets.push_back(asset);

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();

        EXPECT_NE(json.find("\"schemaVersion\": 36"), std::string::npos);
        EXPECT_NE(json.find("\"packageContentId\""), std::string::npos);
        EXPECT_NE(json.find(asset.packageContentId.digest), std::string::npos);
        EXPECT_NE(json.find("\"cook\": {\"required\": true, \"accepted\": true, \"packageOnly\": true, \"actualLoadDomain\": \"CookedArtifact\", \"code\": \"accepted\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"declaredSourceContentIdentity\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"declaredCookedContentIdentity\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"declaredManifestContentIdentity\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"observedSourceContentIdentity\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"observedCookedContentIdentity\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"observedManifestContentIdentity\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"cookSettingsHash\": \"settings-hash\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"recipeHash\": \"recipe-hash\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"toolName\": \"RVXCook\""),
                  std::string::npos);
        EXPECT_NE(json.find("\"toolVersion\": \"2.0.0\""),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         VersionTwelveReportProjectsPresentedSkinningPaletteReceipts)
    {
        RVX::SampleReport report;
        report.schemaVersion = RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        auto& diagnostics = report.renderDiagnostics;
        diagnostics.presentedSkinningPalettesAvailable = true;
        diagnostics.presentedSkinningPalettes.push_back(
            {0x0000000500000001ULL,
             812,
             9,
             0x9ABCDEF012345678ULL,
             2,
             RVX::RenderSkinningPaletteExecutionLane::Direct,
             40,
             40});

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();
        EXPECT_NE(json.find("\"presentedSkinningPalettesAvailable\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"providerComponentId\":21474836481"),
                  std::string::npos);
        EXPECT_NE(json.find("\"sourceModelResourceId\":812"),
                  std::string::npos);
        EXPECT_NE(json.find("\"lane\":\"Direct\""),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         CurrentReportProjectsPresentedMaterialV2Receipts)
    {
        RVX::SampleReport report;
        report.schemaVersion = RVX::RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        auto& diagnostics = report.renderDiagnostics;
        diagnostics.presentedMaterialBindingsAvailable = true;
        diagnostics.presentedMaterialBindings.push_back(
            {{17u, 9u},
             41u,
             51u,
             61u,
             {},
             false,
             71u,
             71u,
             RVX::GetMaterialParameterLayoutHashV2(),
             RVX::RVX_MATERIAL_FEATURE_SPECULAR |
                 RVX::RVX_MATERIAL_FEATURE_CLEARCOAT |
                 RVX::RVX_MATERIAL_FEATURE_IOR,
             RVX::MaterialShadingModel::StandardLit,
             RVX::SurfacePathEligibility::DeferredOpaque});

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();
        EXPECT_NE(json.find("\"schemaVersion\": 36"), std::string::npos);
        EXPECT_NE(json.find("\"presentedMaterialBindingsAvailable\": true"),
                  std::string::npos);
        EXPECT_NE(json.find("\"materialSlot\":17"), std::string::npos);
        EXPECT_NE(json.find("\"parameterLayoutHash\":" +
                                std::to_string(
                                    RVX::GetMaterialParameterLayoutHashV2())),
                  std::string::npos);
        EXPECT_NE(json.find("\"surfacePathEligibility\":\"DeferredOpaque\""),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         PresentedMaterialV2AggregateRequiresPresentationAndFeatureCoverage)
    {
        RVX::SampleRenderDiagnostics diagnostics;
        diagnostics.opaqueExecutionCompleted = true;
        diagnostics.gpuDrivenOpaqueSubmittedSourcePacketCount = 125;
        diagnostics.presentedMaterialBindingsAvailable = true;
        diagnostics.presentedMaterialBindings.push_back(
            {{17u, 9u},
             41u,
             51u,
             61u,
             {},
             false,
             71u,
             71u,
             RVX::GetMaterialParameterLayoutHashV2(),
             RVX::RVX_MATERIAL_FEATURE_SPECULAR |
                 RVX::RVX_MATERIAL_FEATURE_CLEARCOAT |
                 RVX::RVX_MATERIAL_FEATURE_IOR,
             RVX::MaterialShadingModel::StandardLit,
             RVX::SurfacePathEligibility::DeferredOpaque});

        const RVX::SampleRasterScenarioDiagnostics aggregate =
            RVX::ProjectSampleRasterScenarioDiagnostics(diagnostics);
        EXPECT_EQ(125u,
                  aggregate.gpuDrivenOpaqueSubmittedSourcePacketCount);
        EXPECT_TRUE(RVX::HasPresentedOpaqueStandardLitRasterEvidence(aggregate));
        EXPECT_TRUE(RVX::HasPresentedMaterialFeatureEvidence(
            aggregate,
            RVX::RVX_MATERIAL_FEATURE_SPECULAR |
                RVX::RVX_MATERIAL_FEATURE_CLEARCOAT |
                RVX::RVX_MATERIAL_FEATURE_IOR));

        RVX::SampleRasterScenarioDiagnostics mixedMaterialModel = aggregate;
        mixedMaterialModel.presentedMaterialBindings.push_back(
            {RVX::GetMaterialParameterLayoutHashV2(),
             RVX::RVX_MATERIAL_FEATURE_TRANSMISSION,
             RVX::MaterialShadingModel::ThinTransmission,
             RVX::SurfacePathEligibility::ForwardTranslucency,
             false,
             71u,
             71u});
        EXPECT_TRUE(RVX::HasPresentedOpaqueStandardLitRasterEvidence(
            mixedMaterialModel));

        mixedMaterialModel.presentedMaterialBindings.front()
            .surfacePathEligibility =
            RVX::SurfacePathEligibility::ForwardSpecialOpaque;
        EXPECT_TRUE(RVX::HasPresentedOpaqueStandardLitRasterEvidence(
            mixedMaterialModel));
        mixedMaterialModel.presentedMaterialBindings.front()
            .surfacePathEligibility =
            RVX::SurfacePathEligibility::ForwardTranslucency;
        EXPECT_FALSE(RVX::HasPresentedOpaqueStandardLitRasterEvidence(
            mixedMaterialModel));

        diagnostics.presentedMaterialBindingsOverflow = true;
        EXPECT_FALSE(RVX::HasPresentedOpaqueStandardLitRasterEvidence(
            RVX::ProjectSampleRasterScenarioDiagnostics(diagnostics)));
        diagnostics.presentedMaterialBindingsOverflow = false;
        diagnostics.presentedMaterialBindings.front().fallbackUsed = true;
        EXPECT_FALSE(RVX::HasPresentedMaterialFeatureEvidence(
            RVX::ProjectSampleRasterScenarioDiagnostics(diagnostics),
            RVX::RVX_MATERIAL_FEATURE_SPECULAR));
    }

    TEST(SampleCLIValidation,
         CompletionQualifiedMutationEvidenceRemainsAnInProcessContract)
    {
        RVX::SampleReport report;
        report.schemaVersion = 11;
        auto& evidence = report.renderDiagnostics.mutationEvidence;
        evidence.available = true;
        evidence.evidenceEpoch = 3u;
        evidence.completedPresentationCount = 9u;
        evidence.completedFrameSequence = 17u;
        evidence.appliedSceneRevision = 29u;
        evidence.sceneRemovedObjectCount = 256u;
        evidence.gpuCullingInstanceUploadedRowCount = 512u;
        evidence.gpuSceneSubmittedUploadedRowCount[
            static_cast<RVX::uint32>(RVX::GPUSceneDiagnosticsTable::Draws)] =
            256u;

        std::ostringstream stream;
        RVX::WriteSampleReportJson(stream, report);
        const std::string json = stream.str();

        EXPECT_TRUE(evidence.available);
        EXPECT_EQ(evidence.completedPresentationCount, 9u);
        EXPECT_EQ(evidence.sceneRemovedObjectCount, 256u);
        EXPECT_EQ(evidence.gpuCullingInstanceUploadedRowCount, 512u);
        EXPECT_EQ(evidence.gpuSceneSubmittedUploadedRowCount[
                      static_cast<RVX::uint32>(
                          RVX::GPUSceneDiagnosticsTable::Draws)],
                  256u);
        EXPECT_EQ(json.find("\"mutationEvidence\""), std::string::npos);
    }

    TEST(SampleCLIValidation,
         RuntimeFrameWaitUsesBarrierAwareEngineActions)
    {
        RVX::RuntimeFrameWaitRequest request;
        request.minimumPublishedSequence = 12;
        request.minimumSubmittedSequence = 12;
        request.minimumPresentedSequence = 12;

        RVX::RenderDiagnosticsSnapshot diagnostics;
        diagnostics.lastPublishedFrameSequence = 11;
        diagnostics.lastSubmittedFrameSequence = 11;
        diagnostics.lastPresentedFrameSequence = 11;
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::UsesFullTick(
            request, diagnostics));
        EXPECT_FALSE(RVX::RuntimeFrameDriverTestAccess::HasReached(
            request, diagnostics));

        diagnostics.lastPublishedFrameSequence = 12;
        RVX::EngineRenderRuntimeDiagnostics engineDiagnostics;
        engineDiagnostics.available = true;
        engineDiagnostics.requiredSceneFrameSequence = 12;
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::UsesProgressPoll(
            request, diagnostics, engineDiagnostics));
        EXPECT_FALSE(RVX::RuntimeFrameDriverTestAccess::HasReached(
            request, diagnostics));

        diagnostics.lastSubmittedFrameSequence = 12;
        diagnostics.lastPresentedFrameSequence = 12;
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::ObservesOnly(
            request, diagnostics, engineDiagnostics));
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::HasReached(
            request, diagnostics));

        request.advanceEngine = false;
        diagnostics.lastSubmittedFrameSequence = 11;
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::ObservesOnly(
            request, diagnostics, engineDiagnostics));

        request.pumpRenderProgressOnly = true;
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::UsesProgressPoll(
            request, diagnostics, engineDiagnostics));
    }

    TEST(SampleCLIValidation,
         QualificationTargetWaitPublishesAfterPendingOuterTickThenUsesRenderOnlyProgress)
    {
        constexpr RVX::uint64 TargetSequence = 73u;
        RVX::RuntimeFrameWaitRequest request;
        request.minimumPublishedSequence = TargetSequence;
        request.minimumSubmittedSequence = TargetSequence;
        request.minimumPresentedSequence = TargetSequence;
        // The carrying outer Tick was pending and did not publish. The wait
        // must permit precisely the next Engine-only publication attempt.
        request.advanceEngine = true;

        RVX::RenderDiagnosticsSnapshot diagnostics;
        diagnostics.lastPublishedFrameSequence = TargetSequence - 1u;
        diagnostics.lastSubmittedFrameSequence = TargetSequence - 1u;
        diagnostics.lastPresentedFrameSequence = TargetSequence - 1u;
        RVX::EngineRenderRuntimeDiagnostics engineDiagnostics;
        engineDiagnostics.available = true;
        engineDiagnostics.requiredSceneFrameSequence = TargetSequence - 1u;

        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::UsesFullTick(
            request, diagnostics, engineDiagnostics));
        // Model the one extra Engine tick that finally publishes the armed
        // target. Submission/presentation are still pending.
        diagnostics.lastPublishedFrameSequence = TargetSequence;
        engineDiagnostics.requiredSceneFrameSequence = TargetSequence;
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::UsesProgressPoll(
            request, diagnostics, engineDiagnostics));
        EXPECT_FALSE(RVX::RuntimeFrameDriverTestAccess::UsesFullTick(
            request, diagnostics, engineDiagnostics));

        diagnostics.lastSubmittedFrameSequence = TargetSequence;
        diagnostics.lastPresentedFrameSequence = TargetSequence;
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::ObservesOnly(
            request, diagnostics, engineDiagnostics));
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::HasReached(
            request, diagnostics));
    }

    TEST(SampleCLIValidation,
         FinalDrainPresentationWaitPublishesPendingTargetThenUsesRenderOnlyProgress)
    {
        constexpr RVX::uint64 TargetSequence = 74u;
        RVX::RuntimeFrameWaitRequest presentationRequest;
        presentationRequest.minimumPublishedSequence = TargetSequence;
        presentationRequest.minimumSubmittedSequence = TargetSequence;
        presentationRequest.minimumPresentedSequence = TargetSequence;
        presentationRequest.advanceEngine = true;

        RVX::RenderDiagnosticsSnapshot diagnostics;
        diagnostics.lastPublishedFrameSequence = TargetSequence - 1u;
        diagnostics.lastSubmittedFrameSequence = TargetSequence - 1u;
        diagnostics.lastPresentedFrameSequence = TargetSequence - 1u;
        RVX::EngineRenderRuntimeDiagnostics engineDiagnostics;
        engineDiagnostics.available = true;
        engineDiagnostics.requiredSceneFrameSequence = TargetSequence - 1u;

        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::UsesFullTick(
            presentationRequest, diagnostics, engineDiagnostics));
        // The final-drain outer Tick did not publish. Its sole necessary
        // successor publishes the exact target; no later engine tick is used
        // while submission and presentation finish.
        diagnostics.lastPublishedFrameSequence = TargetSequence;
        engineDiagnostics.requiredSceneFrameSequence = TargetSequence;
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::UsesProgressPoll(
            presentationRequest, diagnostics, engineDiagnostics));
        EXPECT_FALSE(RVX::RuntimeFrameDriverTestAccess::UsesFullTick(
            presentationRequest, diagnostics, engineDiagnostics));
    }

    TEST(SampleCLIValidation,
         FinalRenderDrainReservesOneFrameInsideReadinessBudget)
    {
        EXPECT_FALSE(RVX::SampleRunnerTestAccess::CanBeginFinalRenderDrain(
            7, 8, 600));
        EXPECT_TRUE(RVX::SampleRunnerTestAccess::CanBeginFinalRenderDrain(
            8, 8, 600));
        EXPECT_TRUE(RVX::SampleRunnerTestAccess::CanBeginFinalRenderDrain(
            599, 8, 600));
        EXPECT_FALSE(RVX::SampleRunnerTestAccess::CanBeginFinalRenderDrain(
            600, 8, 600));
        EXPECT_FALSE(RVX::SampleRunnerTestAccess::CanBeginFinalRenderDrain(
            8, 8, 8));
    }

    TEST(SampleCLIValidation,
         RenderQualityPerformanceArmsOnlyAtTheReadyDeclaredStartTick)
    {
        EXPECT_FALSE(
            RVX::SampleRunnerTestAccess::ShouldArmRenderQualityPerformanceSession(
                true, true, 119u, 120u));
        EXPECT_FALSE(
            RVX::SampleRunnerTestAccess::ShouldArmRenderQualityPerformanceSession(
                false, true, 120u, 120u));
        EXPECT_TRUE(
            RVX::SampleRunnerTestAccess::ShouldArmRenderQualityPerformanceSession(
                true, true, 120u, 120u));

        EXPECT_TRUE(RVX::SampleRunnerTestAccess::
                        HasMissedRenderQualityPerformanceSessionStart(
                            false, true, 120u, 120u));
        EXPECT_TRUE(RVX::SampleRunnerTestAccess::
                        HasMissedRenderQualityPerformanceSessionStart(
                            true, true, 121u, 120u));
        EXPECT_FALSE(RVX::SampleRunnerTestAccess::
                         HasMissedRenderQualityPerformanceSessionStart(
                             true, true, 119u, 120u));
    }

    TEST(SampleCLIValidation,
         RenderQualityPerformancePreventsGenericFiniteFrameShutdown)
    {
        EXPECT_TRUE(
            RVX::SampleRunnerTestAccess::ShouldDeferGenericFiniteCompletion(
                true));
        EXPECT_FALSE(
            RVX::SampleRunnerTestAccess::ShouldDeferGenericFiniteCompletion(
                false));
    }

    TEST(SampleCLIValidation,
         RuntimeFrameWaitUsesProducerPublicationBarrierDuringLongRender)
    {
        RVX::RuntimeFrameWaitRequest request;
        request.minimumPublishedSequence = 60;
        request.minimumSubmittedSequence = 60;
        request.minimumPresentedSequence = 60;

        RVX::RenderDiagnosticsSnapshot diagnostics;
        diagnostics.lastPublishedFrameSequence = 59;
        diagnostics.lastSubmittedFrameSequence = 59;
        diagnostics.lastPresentedFrameSequence = 59;

        RVX::EngineRenderRuntimeDiagnostics engineDiagnostics;
        engineDiagnostics.available = true;
        engineDiagnostics.requiredSceneFrameSequence = 66;
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::UsesProgressPoll(
            request, diagnostics, engineDiagnostics));
        EXPECT_FALSE(RVX::RuntimeFrameDriverTestAccess::HasReached(
            request, diagnostics));

        engineDiagnostics.available = false;
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::UsesFullTick(
            request, diagnostics, engineDiagnostics));
    }

    TEST(SampleCLIValidation,
         DeterministicFrameContractNeverIssuesHiddenSimulationTicks)
    {
        RVX::RuntimeFrameWaitRequest ordinaryRequest;
        RVX::SampleRunnerTestAccess::ConfigureFrameWaitPolicy(
            false, 1.0f / 60.0f, ordinaryRequest);
        EXPECT_TRUE(ordinaryRequest.advanceEngine);
        EXPECT_FALSE(ordinaryRequest.pumpRenderProgressOnly);

        RVX::RuntimeFrameWaitRequest deterministicRequest;
        RVX::SampleRunnerTestAccess::ConfigureFrameWaitPolicy(
            true, 1.0f / 120.0f, deterministicRequest);
        EXPECT_FALSE(deterministicRequest.advanceEngine);
        EXPECT_TRUE(deterministicRequest.pumpRenderProgressOnly);
        EXPECT_FLOAT_EQ(deterministicRequest.deltaTime, 1.0f / 120.0f);

        RVX::RenderDiagnosticsSnapshot diagnostics;
        diagnostics.lastPublishedFrameSequence = 9;
        deterministicRequest.minimumPublishedSequence = 10;
        deterministicRequest.minimumSubmittedSequence = 10;
        deterministicRequest.minimumPresentedSequence = 10;
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::UsesProgressPoll(
            deterministicRequest, diagnostics));
        EXPECT_FALSE(RVX::RuntimeFrameDriverTestAccess::UsesFullTick(
            deterministicRequest, diagnostics));
    }

    TEST(SampleCLIValidation,
         ManifestContractResolvesExactDeterministicCaptureDefaults)
    {
        RVX::SampleScenarioManifest manifest;
        manifest.id = "model-rendering";
        manifest.defaultRecipe =
            RVX::SamplePipelineRecipe::ForwardStandard;
        manifest.defaultQualityProfile = RVX::SampleQualityTier::High;
        manifest.fixedTime = {1u, 60u, 0x1234u};
        RVX::SampleCameraBookmark bookmark;
        bookmark.id = "hero";
        bookmark.position = {0.0f, 1.0f, 4.0f};
        bookmark.target = {0.0f, 1.0f, 0.0f};
        manifest.cameraBookmarks.push_back(bookmark);
        manifest.captureTicks = {8u};
        manifest.visualContractVersion = 1u;

        RVX::SampleRunnerCLIOptions options;
        options.sampleId = manifest.id;
        options.common.screenshotPath = "capture.ppm";
        options.common.frames = 100u;
        std::string error;
        ASSERT_TRUE(RVX::SampleRunnerTestAccess::ResolveManifestContract(
            manifest, options, error))
            << error;
        EXPECT_TRUE(options.manifestContractResolved);
        EXPECT_TRUE(options.deterministicContractActive);
        EXPECT_TRUE(options.viewBookmarkResolved);
        EXPECT_TRUE(options.captureTickResolved);
        EXPECT_EQ(options.viewBookmarkId, "hero");
        EXPECT_EQ(options.captureTick, 8u);
        EXPECT_EQ(options.common.frames, 8u);
        EXPECT_EQ(options.qualityTier, RVX::SampleQualityTier::High);
        EXPECT_EQ(options.common.quality, "high");
        EXPECT_EQ(options.fixedTimeNumerator, 1u);
        EXPECT_EQ(options.fixedTimeDenominator, 60u);
        EXPECT_EQ(options.deterministicSeed, 0x1234u);
        EXPECT_DOUBLE_EQ(options.fixedDeltaSeconds, 1.0 / 60.0);
    }

    TEST(SampleCLIValidation,
         ManifestContractBindsRenderQualityBundleToDeclaredTick)
    {
        RVX::SampleScenarioManifest manifest;
        manifest.id = "render-quality-lab";
        manifest.defaultRecipe =
            RVX::SamplePipelineRecipe::DeferredQuality;
        manifest.defaultQualityProfile = RVX::SampleQualityTier::High;
        manifest.fixedTime = {1u, 60u, 2401u};
        RVX::SampleCameraBookmark bookmark;
        bookmark.id = "hero";
        manifest.cameraBookmarks.push_back(bookmark);
        manifest.captureTicks = {120u, 360u};
        manifest.visualContractVersion = 1u;

        RVX::SampleRunnerCLIOptions options;
        options.sampleId = manifest.id;
        options.qualificationBundlePath =
            "artifacts/render-quality/bundle.json";
        std::string error;
        ASSERT_TRUE(RVX::SampleRunnerTestAccess::ResolveManifestContract(
            manifest, options, error))
            << error;
        EXPECT_TRUE(options.deterministicContractActive);
        EXPECT_TRUE(options.viewBookmarkResolved);
        EXPECT_TRUE(options.captureTickResolved);
        EXPECT_EQ(options.viewBookmarkId, "hero");
        EXPECT_EQ(options.captureTick, 120u);
        EXPECT_EQ(options.common.frames, 120u);
        EXPECT_TRUE(options.RequiresReadinessWait());
    }

    TEST(SampleCLIValidation,
         ManifestContractBindsPerformanceSessionToDeclaredStartTick)
    {
        RVX::SampleScenarioManifest manifest;
        manifest.id = "render-quality-lab";
        manifest.defaultRecipe =
            RVX::SamplePipelineRecipe::DeferredQuality;
        manifest.defaultQualityProfile = RVX::SampleQualityTier::High;
        manifest.fixedTime = {1u, 60u, 2401u};
        RVX::SampleCameraBookmark bookmark;
        bookmark.id = "hero";
        manifest.cameraBookmarks.push_back(bookmark);
        manifest.captureTicks = {120u, 360u};
        manifest.visualContractVersion = 1u;

        RVX::SampleRunnerCLIOptions options;
        options.sampleId = manifest.id;
        options.qualificationPerformancePath =
            "artifacts/render-quality/performance.json";
        options.qualificationPerformanceBaselineIdentity =
            "dx12-ci-candidate-v1";
        options.common.width = 2560u;
        options.common.height = 1440u;
        std::string error;
        ASSERT_TRUE(RVX::SampleRunnerTestAccess::ResolveManifestContract(
            manifest, options, error))
            << error;
        EXPECT_TRUE(options.deterministicContractActive);
        EXPECT_TRUE(options.captureTickResolved);
        EXPECT_EQ(options.captureTick, 120u);
        EXPECT_EQ(options.common.frames, 120u);

        RVX::SampleRunnerCLIOptions explicitTick = options;
        explicitTick.captureTickExplicit = true;
        explicitTick.captureTick = 360u;
        error.clear();
        ASSERT_TRUE(RVX::SampleRunnerTestAccess::ResolveManifestContract(
            manifest, explicitTick, error))
            << error;
        EXPECT_TRUE(explicitTick.captureTickResolved);
        EXPECT_EQ(explicitTick.captureTick, 360u);
        EXPECT_EQ(explicitTick.common.frames, 360u);
    }

    TEST(SampleCLIValidation,
         ManifestContractRejectsUnknownViewTickAndInexactTime)
    {
        RVX::SampleScenarioManifest manifest;
        manifest.id = "model-rendering";
        manifest.defaultRecipe =
            RVX::SamplePipelineRecipe::ForwardStandard;
        manifest.defaultQualityProfile = RVX::SampleQualityTier::Low;
        manifest.fixedTime = {1u, 60u, 7u};
        RVX::SampleCameraBookmark bookmark;
        bookmark.id = "hero";
        manifest.cameraBookmarks.push_back(bookmark);
        manifest.captureTicks = {8u};
        manifest.visualContractVersion = 1u;

        RVX::SampleRunnerCLIOptions unknownView;
        unknownView.sampleId = manifest.id;
        unknownView.viewBookmarkExplicit = true;
        unknownView.viewBookmarkId = "missing";
        std::string error;
        EXPECT_FALSE(RVX::SampleRunnerTestAccess::ResolveManifestContract(
            manifest, unknownView, error));
        EXPECT_NE(error.find("Unknown --view"), std::string::npos);

        RVX::SampleRunnerCLIOptions unknownTick;
        unknownTick.sampleId = manifest.id;
        unknownTick.common.screenshotPath = "capture.ppm";
        unknownTick.captureTickExplicit = true;
        unknownTick.captureTick = 9u;
        error.clear();
        EXPECT_FALSE(RVX::SampleRunnerTestAccess::ResolveManifestContract(
            manifest, unknownTick, error));
        EXPECT_NE(error.find("not declared"), std::string::npos);

        RVX::SampleRunnerCLIOptions inexactTime;
        inexactTime.sampleId = manifest.id;
        inexactTime.fixedDeltaExplicit = true;
        inexactTime.fixedDeltaSeconds = 1.0 / 30.0;
        error.clear();
        EXPECT_FALSE(RVX::SampleRunnerTestAccess::ResolveManifestContract(
            manifest, inexactTime, error));
        EXPECT_NE(error.find("does not match"), std::string::npos);
    }

    TEST(SampleCLIValidation,
         ManifestCapabilitiesMustMatchAssessmentGatingPolicy)
    {
        RVX::SampleScenarioManifest manifest;
        manifest.requiredCapabilities = {
            RVX::AssessmentCode("RENDER.CAPABILITY.REQUIRED")};
        manifest.optionalCapabilities = {
            RVX::AssessmentCode("RENDER.CAPABILITY.OPTIONAL")};
        RVX::SampleAssessmentContract contract =
            RVX::MakeDefaultSampleAssessmentContract();
        contract.capabilities = {
            {RVX::AssessmentCode("RENDER.CAPABILITY.REQUIRED"),
             "Required capability", true, "Required by scenario"},
            {RVX::AssessmentCode("RENDER.CAPABILITY.OPTIONAL"),
             "Optional capability", false, "Optional by scenario"}};

        std::string error;
        EXPECT_TRUE(
            RVX::SampleRunnerTestAccess::ValidateManifestAssessmentContract(
                manifest, contract, error))
            << error;
        contract.capabilities[0].gating = false;
        error.clear();
        EXPECT_FALSE(
            RVX::SampleRunnerTestAccess::ValidateManifestAssessmentContract(
                manifest, contract, error));
        EXPECT_NE(error.find("not a gating capability"),
                  std::string::npos);
    }

    TEST(SampleCLIValidation,
         Gfx19HiZReflectionProfileReplacesTheMutuallyExclusiveGtaoGate)
    {
        RVX::SampleScenarioManifest manifest;
        manifest.requiredCapabilities = {
            RVX::AssessmentCode("RENDER.CAPABILITY.POST_PROCESS_BLOOM"),
            RVX::AssessmentCode("RENDER.CAPABILITY.POST_PROCESS_TONE_MAPPING"),
            RVX::AssessmentCode("RENDER.CAPABILITY.POST_PROCESS_COLOR_GRADING"),
            RVX::AssessmentCode("RENDER.CAPABILITY.POST_PROCESS_FXAA"),
            RVX::AssessmentCode("RENDER.CAPABILITY.GTAO")};
        RVX::SampleAssessmentContract contract =
            RVX::MakeDefaultSampleAssessmentContract();
        contract.revision = "post-processing-v3";
        contract.capabilities = {
            {RVX::AssessmentCode("RENDER.CAPABILITY.POST_PROCESS_BLOOM"),
             "Bloom base qualification", true, "Base scenario contract"},
            {RVX::AssessmentCode("RENDER.CAPABILITY.POST_PROCESS_TONE_MAPPING"),
             "Tone mapping base qualification", true, "Base scenario contract"},
            {RVX::AssessmentCode("RENDER.CAPABILITY.POST_PROCESS_COLOR_GRADING"),
             "Color grading base qualification", true, "Base scenario contract"},
            {RVX::AssessmentCode("RENDER.CAPABILITY.POST_PROCESS_FXAA"),
             "FXAA base qualification", true, "Base scenario contract"},
            {RVX::AssessmentCode("RENDER.CAPABILITY.GTAO"),
             "GTAO base qualification", true, "Base scenario contract"}};

        std::string error;
        EXPECT_TRUE(
            RVX::SampleRunnerTestAccess::ApplyHiZReflectionQualificationProfile(
                "post-processing", false, manifest, contract, error))
            << error;
        EXPECT_EQ(manifest.requiredCapabilities.size(), 5u);
        EXPECT_EQ(contract.capabilities.size(), 5u);

        EXPECT_TRUE(
            RVX::SampleRunnerTestAccess::ApplyHiZReflectionQualificationProfile(
                "post-processing", true, manifest, contract, error))
            << error;
        ASSERT_EQ(manifest.requiredCapabilities.size(), 5u);
        ASSERT_EQ(contract.capabilities.size(), 5u);
        const auto hasRequired = [&manifest](std::string_view code)
        {
            return std::any_of(
                manifest.requiredCapabilities.begin(),
                manifest.requiredCapabilities.end(),
                [code](const RVX::AssessmentCode& value)
                {
                    return value.GetValue() == code;
                });
        };
        EXPECT_TRUE(hasRequired("RENDER.CAPABILITY.POST_PROCESS_BLOOM"));
        EXPECT_TRUE(hasRequired("RENDER.CAPABILITY.POST_PROCESS_TONE_MAPPING"));
        EXPECT_TRUE(hasRequired("RENDER.CAPABILITY.POST_PROCESS_COLOR_GRADING"));
        EXPECT_TRUE(hasRequired("RENDER.CAPABILITY.POST_PROCESS_FXAA"));
        EXPECT_TRUE(hasRequired("RENDER.CAPABILITY.HIZ_SCREEN_SPACE_REFLECTION"));
        EXPECT_FALSE(hasRequired("RENDER.CAPABILITY.GTAO"));
        EXPECT_TRUE(contract.capabilities.back().gating);
        EXPECT_TRUE(
            RVX::SampleRunnerTestAccess::ValidateManifestAssessmentContract(
                manifest, contract, error))
            << error;

        RVX::SampleScenarioManifest wrongSampleManifest = manifest;
        RVX::SampleAssessmentContract wrongSampleContract = contract;
        error.clear();
        EXPECT_FALSE(
            RVX::SampleRunnerTestAccess::ApplyHiZReflectionQualificationProfile(
                "model-viewer", true, wrongSampleManifest,
                wrongSampleContract, error));
        EXPECT_NE(error.find("post-processing"), std::string::npos);
    }

    TEST(SampleCLIValidation,
         RuntimeFrameWaitCaptureBarrierUsesSaturatingPublicationTarget)
    {
        constexpr RVX::uint64 PublishedBeforeOuterTick = 41;
        constexpr RVX::uint64 CaptureRequestId = 7;
        const RVX::uint64 target =
            RVX::SampleRunnerTestAccess::ResolveFrameWaitTargetSequence(
                PublishedBeforeOuterTick, PublishedBeforeOuterTick);
        EXPECT_EQ(target, PublishedBeforeOuterTick + 1u);
        EXPECT_EQ(
            RVX::SampleRunnerTestAccess::ResolveFrameWaitTargetSequence(
                PublishedBeforeOuterTick, target),
            target);
        EXPECT_EQ(
            RVX::SampleRunnerTestAccess::ResolveFrameWaitTargetSequence(
                std::numeric_limits<RVX::uint64>::max(),
                std::numeric_limits<RVX::uint64>::max()),
            std::numeric_limits<RVX::uint64>::max());

        RVX::RuntimeFrameWaitRequest request;
        request.minimumPublishedSequence = target;
        request.minimumSubmittedSequence = target;
        request.minimumPresentedSequence = target;
        request.requireExactPresentation = true;
        request.captureRequestId = CaptureRequestId;

        RVX::RenderDiagnosticsSnapshot diagnostics;
        diagnostics.lastPublishedFrameSequence = PublishedBeforeOuterTick;
        diagnostics.lastSubmittedFrameSequence = PublishedBeforeOuterTick;
        diagnostics.lastPresentedFrameSequence = PublishedBeforeOuterTick;
        diagnostics.lastCapture.code = RVX::RenderFrameCaptureResultCode::Completed;
        diagnostics.lastCapture.requestId = CaptureRequestId;
        diagnostics.lastCapture.frameSequence = target;
        diagnostics.lastCapture.width = 1;
        diagnostics.lastCapture.height = 1;
        diagnostics.lastCapture.rowPitch = 4;
        diagnostics.lastCapture.bytesPerPixel = 4;
        diagnostics.lastCapture.bytes = {0, 0, 0, 0};

        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::UsesFullTick(
            request, diagnostics));
        EXPECT_FALSE(RVX::RuntimeFrameDriverTestAccess::HasReached(
            request, diagnostics));

        diagnostics.lastPublishedFrameSequence = target;
        diagnostics.lastSubmittedFrameSequence = target;
        diagnostics.lastPresentedFrameSequence = target;
        diagnostics.lastCapture.frameSequence = target - 1u;
        EXPECT_EQ(RVX::RuntimeFrameDriverTestAccess::ResolveWaitOutcome(
                      request, diagnostics),
                  RVX::RuntimeFrameWaitCode::CaptureFailed);

        diagnostics.lastCapture.frameSequence = target;
        EXPECT_TRUE(RVX::RuntimeFrameDriverTestAccess::HasReached(
            request, diagnostics));
    }

    TEST(SampleCLIValidation,
         LoadingWaitBindsFirstAcceptedFrameAfterRejectedAttempts)
    {
        using Driver = RVX::RuntimeFrameDriverTestAccess;
        using Runner = RVX::SampleRunnerTestAccess;
        for (const RVX::uint64 previous : {0u, 1u})
        {
            SCOPED_TRACE(previous);
            RVX::RenderDiagnosticsSnapshot diagnostics;
            diagnostics.lifecycle = RVX::RenderLifecycleState::Running;
            diagnostics.lastPublishedFrameSequence = previous;
            diagnostics.lastSubmittedFrameSequence = previous;
            diagnostics.lastPresentedFrameSequence = previous;
            RVX::EngineRenderRuntimeDiagnostics producer;
            producer.available = true;
            producer.requiredSceneFrameSequence = previous;

            RVX::RuntimeFrameWaitRequest request;
            const auto target = Runner::ResolveFrameWaitTargetSequence(
                previous, diagnostics.lastPublishedFrameSequence);
            request.minimumPublishedSequence = target;
            request.minimumSubmittedSequence = target;
            request.minimumPresentedSequence = target;
            request.requireExactPresentation = true;
            request.allowSurfaceWaitDuringLoading = true;
            request.bindNextLoadingFrame = true;
            Runner::ConfigureFrameWaitPolicy(false, 1.0f / 60.0f, request);
            EXPECT_EQ(Driver::BindLoadingFrame(request, diagnostics, producer), 0u);
            ASSERT_TRUE(Driver::UsesFullTick(request, diagnostics, producer));

            // Extraction consumed one or two attempt IDs. The producer
            // accepts the next frame before Render updates its mailbox.
            const auto accepted = previous + (previous == 0 ? 3u : 2u);
            producer.requiredSceneFrameSequence = accepted;
            ASSERT_EQ(Driver::BindLoadingFrame(request, diagnostics, producer), accepted);
            EXPECT_EQ(request.minimumPublishedSequence, accepted);
            EXPECT_EQ(request.minimumSubmittedSequence, accepted);
            EXPECT_EQ(request.minimumPresentedSequence, accepted);
            EXPECT_TRUE(Driver::UsesProgressPoll(request, diagnostics, producer));
            diagnostics.lastPublishedFrameSequence = accepted;
            diagnostics.lastAcquiredFrameSequence = accepted;
            diagnostics.lastSubmittedFrameSequence = accepted;
            EXPECT_FALSE(Driver::ResolveWaitOutcome(request, diagnostics).has_value());

            auto dropped = diagnostics;
            dropped.lastUnpresentedFrameSequence = accepted;
            EXPECT_EQ(Driver::ResolveWaitOutcome(request, dropped),
                      RVX::RuntimeFrameWaitCode::TargetPresentationSkipped);
            diagnostics.lastPresentedFrameSequence = accepted;
            EXPECT_EQ(Driver::ResolveWaitOutcome(request, diagnostics),
                      RVX::RuntimeFrameWaitCode::Reached);

            diagnostics.lastPublishedFrameSequence = accepted + 1;
            diagnostics.lastSubmittedFrameSequence = accepted + 1;
            diagnostics.lastPresentedFrameSequence = accepted + 1;
            producer.requiredSceneFrameSequence = accepted + 1;
            EXPECT_EQ(Driver::BindLoadingFrame(request, diagnostics, producer), 0u);
            EXPECT_EQ(Driver::ResolveWaitOutcome(request, diagnostics),
                      RVX::RuntimeFrameWaitCode::TargetPresentationSuperseded);
        }
    }

    TEST(SampleCLIValidation,
         LoadingWaitOnlyBindsUncommittedFramesAndPreservesExactBarriers)
    {
        using Driver = RVX::RuntimeFrameDriverTestAccess;
        RVX::RuntimeFrameWaitRequest request;
        request.requireExactPresentation = true;
        request.allowSurfaceWaitDuringLoading = true;
        request.minimumPublishedSequence = 2;
        request.minimumSubmittedSequence = 2;
        request.minimumPresentedSequence = 2;
        RVX::RenderDiagnosticsSnapshot diagnostics;
        diagnostics.lifecycle = RVX::RenderLifecycleState::Running;
        diagnostics.lastPublishedFrameSequence = 3;
        diagnostics.lastSubmittedFrameSequence = 3;
        diagnostics.lastPresentedFrameSequence = 3;

        // Surface recovery alone never authorizes replacement of a target.
        EXPECT_EQ(Driver::BindLoadingFrame(request, diagnostics, {}), 0u);
        request.bindNextLoadingFrame = true;
        request.captureRequestId = 7;
        EXPECT_EQ(Driver::BindLoadingFrame(request, diagnostics, {}), 0u);
        request.captureRequestId = 0;
        RVX::SampleRunnerTestAccess::ConfigureFrameWaitPolicy(true, 1.0f / 60.0f, request);
        EXPECT_EQ(Driver::BindLoadingFrame(request, diagnostics, {}), 0u);
        EXPECT_EQ(Driver::ResolveWaitOutcome(request, diagnostics),
                  RVX::RuntimeFrameWaitCode::TargetPresentationSuperseded);

        // The first mailbox snapshot may already include presentation.
        RVX::SampleRunnerTestAccess::ConfigureFrameWaitPolicy(false, 1.0f / 60.0f, request);
        EXPECT_EQ(Driver::BindLoadingFrame(request, diagnostics, {}), 3u);
        EXPECT_EQ(Driver::ResolveWaitOutcome(request, diagnostics),
                  RVX::RuntimeFrameWaitCode::Reached);
    }

    TEST(SampleCLIValidation,
         ExactWaitDetectsMissedSurfaceDropsButStillWaitsForAPendingCapture)
    {
        RVX::RuntimeFrameWaitRequest request;
        request.requireExactPresentation = true;
        request.minimumPresentedSequence = 41;
        request.captureRequestId = 8;
        RVX::RenderDiagnosticsSnapshot diagnostics;
        diagnostics.lifecycle = RVX::RenderLifecycleState::Running;
        diagnostics.lastPublishedFrameSequence = 42;
        diagnostics.lastAcquiredFrameSequence = 42;
        diagnostics.lastUnpresentedFrameSequence = 42;
        diagnostics.lastPresentedFrameSequence = 40;
        diagnostics.lastSubmittedFrameSequence = 40;
        EXPECT_EQ(RVX::RuntimeFrameDriverTestAccess::ResolveWaitOutcome(
                      request, diagnostics),
                  RVX::RuntimeFrameWaitCode::TargetPresentationSuperseded);

        diagnostics.lastAcquiredFrameSequence = 41; // older compatible carry
        EXPECT_FALSE(RVX::RuntimeFrameDriverTestAccess::ResolveWaitOutcome(
            request, diagnostics).has_value());
        diagnostics.lastAcquiredFrameSequence = 42;
        diagnostics.lastPresentedFrameSequence = 41;
        diagnostics.lastSubmittedFrameSequence = 41;
        EXPECT_FALSE(RVX::RuntimeFrameDriverTestAccess::ResolveWaitOutcome(
            request, diagnostics).has_value());
        diagnostics.lastPresentedFrameSequence = 40;
        request.requireExactPresentation = false;
        EXPECT_FALSE(RVX::RuntimeFrameDriverTestAccess::ResolveWaitOutcome(
            request, diagnostics).has_value());
    }

    TEST(SampleCLIValidation,
         ExactFrameWaitRejectsSkippedTargetAndPreservesMinimumSemantics)
    {
        constexpr RVX::uint64 TargetSequence = 41;
        RVX::RuntimeFrameWaitRequest request;
        request.minimumPresentedSequence = TargetSequence;
        request.requireExactPresentation = true;

        RVX::RenderDiagnosticsSnapshot diagnostics;
        diagnostics.lifecycle = RVX::RenderLifecycleState::Running;
        diagnostics.lastPublishedFrameSequence = TargetSequence;
        diagnostics.lastSubmittedFrameSequence = TargetSequence;
        diagnostics.lastPresentedFrameSequence = TargetSequence - 1u;
        EXPECT_FALSE(RVX::RuntimeFrameDriverTestAccess::ResolveWaitOutcome(
            request, diagnostics).has_value());

        diagnostics.lastUnpresentedFrameSequence = TargetSequence;
        EXPECT_EQ(RVX::RuntimeFrameDriverTestAccess::ResolveWaitOutcome(
                      request, diagnostics),
                  RVX::RuntimeFrameWaitCode::TargetPresentationSkipped);

        diagnostics.lastPresentedFrameSequence = TargetSequence + 1u;
        EXPECT_EQ(RVX::RuntimeFrameDriverTestAccess::ResolveWaitOutcome(
                      request, diagnostics),
                  RVX::RuntimeFrameWaitCode::TargetPresentationSkipped);
        diagnostics.lastUnpresentedFrameSequence = 0;
        EXPECT_EQ(RVX::RuntimeFrameDriverTestAccess::ResolveWaitOutcome(
                      request, diagnostics),
                  RVX::RuntimeFrameWaitCode::TargetPresentationSuperseded);

        request.requireExactPresentation = false;
        EXPECT_EQ(RVX::RuntimeFrameDriverTestAccess::ResolveWaitOutcome(
                      request, diagnostics),
                  RVX::RuntimeFrameWaitCode::Reached);
    }

    TEST(SampleCLIValidation,
         ExactFrameWaitDetectsSuspendedNativeSurfaceBeforePublication)
    {
        RVX::RuntimeFrameWaitRequest request;
        request.requireExactPresentation = true;
        request.minimumPublishedSequence = 23;
        request.minimumPresentedSequence = 23;
        RVX::RenderDiagnosticsSnapshot diagnostics;
        diagnostics.surfaceGeneration = 1;
        diagnostics.surfaceWidth = 1280;
        diagnostics.surfaceHeight = 720;
        diagnostics.lastPublishedFrameSequence = 22;
        diagnostics.lastSubmittedFrameSequence = 22;
        diagnostics.lastPresentedFrameSequence = 22;
        RVX::EngineRenderRuntimeDiagnostics engineDiagnostics;
        engineDiagnostics.available = true;
        engineDiagnostics.requiredSceneFrameSequence = 22;
        RVX::HAL::NativeSurfaceDesc surface;
        surface.platform = RVX::HAL::NativeSurfacePlatform::Win32;
        surface.generation = 2;

        const auto isBlocked = [&]()
        {
            return RVX::RuntimeFrameDriverTestAccess::
                IsPublicationBlockedBySuspendedSurface(
                    request, diagnostics, engineDiagnostics, surface);
        };
        EXPECT_TRUE(isBlocked());
        EXPECT_FALSE(request.CanAwaitLoadingSurface());
        request.allowSurfaceWaitDuringLoading = true;
        EXPECT_TRUE(request.CanAwaitLoadingSurface());
        request.captureRequestId = 5;
        EXPECT_FALSE(request.CanAwaitLoadingSurface());
        request.captureRequestId = 0;
        request.pumpRenderProgressOnly = true;
        EXPECT_FALSE(request.CanAwaitLoadingSurface());
        request.pumpRenderProgressOnly = false;
        request.advanceEngine = false;
        EXPECT_FALSE(request.CanAwaitLoadingSurface());
        request.advanceEngine = true;
        EXPECT_TRUE(isBlocked());

        surface.width = 1280;
        surface.height = 720;
        EXPECT_FALSE(isBlocked());
        surface.width = 0;
        surface.height = 0;

        engineDiagnostics.requiredSceneFrameSequence = 23;
        EXPECT_FALSE(isBlocked());
        engineDiagnostics.requiredSceneFrameSequence = 22;
        diagnostics.lastPublishedFrameSequence = 23;
        EXPECT_FALSE(isBlocked());
        diagnostics.lastPublishedFrameSequence = 22;

        surface.generation = 0;
        EXPECT_FALSE(isBlocked());
        surface.generation = 2;
        request.requireExactPresentation = false;
        EXPECT_FALSE(isBlocked());
    }

    TEST(SampleCLIValidation,
         SceneRemovalBarrierPinsAcceptedRevisionBeforePresentation)
    {
        constexpr RVX::uint64 RemovalSceneRevision = 93;
        constexpr RVX::uint64 CarryingPublication = 57;
        RVX::EngineRenderRuntimeDiagnostics engineDiagnostics;
        engineDiagnostics.available = true;
        engineDiagnostics.requiredSceneFrameSequence = CarryingPublication;
        engineDiagnostics.requiredSceneRevision = RemovalSceneRevision - 1u;

        EXPECT_EQ(
            RVX::SampleRunnerTestAccess::ResolveSceneRemovalPublicationSequence(
                RemovalSceneRevision, engineDiagnostics),
            0u);

        engineDiagnostics.requiredSceneRevision = RemovalSceneRevision;
        const RVX::uint64 pinnedPublication =
            RVX::SampleRunnerTestAccess::ResolveSceneRemovalPublicationSequence(
                RemovalSceneRevision, engineDiagnostics);
        EXPECT_EQ(pinnedPublication, CarryingPublication);

        RVX::RenderDiagnosticsSnapshot diagnostics;
        diagnostics.sceneValues.available = true;
        diagnostics.sceneValues.frameSequence = CarryingPublication;
        diagnostics.sceneValues.requiredSceneRevision = RemovalSceneRevision;
        diagnostics.sceneValues.appliedSceneRevision = RemovalSceneRevision;
        diagnostics.lastPublishedFrameSequence = CarryingPublication;
        diagnostics.lastSubmittedFrameSequence = CarryingPublication;
        diagnostics.lastPresentedFrameSequence = CarryingPublication;

        diagnostics.lifecycle = RVX::RenderLifecycleState::Running;
        EXPECT_TRUE(
            RVX::SampleRunnerTestAccess::HasCompletedSceneRemovalPublication(
                true,
                false,
                RemovalSceneRevision,
                pinnedPublication,
                diagnostics));

        diagnostics.sceneValues.appliedSceneRevision =
            RemovalSceneRevision - 1u;
        EXPECT_FALSE(
            RVX::SampleRunnerTestAccess::HasCompletedSceneRemovalPublication(
                true,
                false,
                RemovalSceneRevision,
                pinnedPublication,
                diagnostics));

        diagnostics.sceneValues.appliedSceneRevision = RemovalSceneRevision;
        diagnostics.lastSubmittedFrameSequence = CarryingPublication - 1u;
        EXPECT_FALSE(
            RVX::SampleRunnerTestAccess::HasCompletedSceneRemovalPublication(
                true,
                false,
                RemovalSceneRevision,
                pinnedPublication,
                diagnostics));

        diagnostics.lastSubmittedFrameSequence = CarryingPublication;
        diagnostics.lastPresentedFrameSequence = CarryingPublication - 1u;
        EXPECT_FALSE(
            RVX::SampleRunnerTestAccess::HasCompletedSceneRemovalPublication(
                true,
                false,
                RemovalSceneRevision,
                pinnedPublication,
                diagnostics));

        diagnostics.lastPresentedFrameSequence = CarryingPublication;
        diagnostics.lastFailure.available = true;
        diagnostics.lastFailure.runtime.resultClass =
            RVX::RenderResultClass::FrameFatal;
        EXPECT_FALSE(
            RVX::SampleRunnerTestAccess::HasCompletedSceneRemovalPublication(
                true,
                false,
                RemovalSceneRevision,
                pinnedPublication,
                diagnostics));

        diagnostics.lastFailure.available = false;
        diagnostics.lifecycle = RVX::RenderLifecycleState::Stopped;
        EXPECT_FALSE(
            RVX::SampleRunnerTestAccess::HasCompletedSceneRemovalPublication(
                true,
                false,
                RemovalSceneRevision,
                pinnedPublication,
                diagnostics));

        diagnostics.lifecycle = RVX::RenderLifecycleState::Running;
        EXPECT_FALSE(
            RVX::SampleRunnerTestAccess::HasCompletedSceneRemovalPublication(
                false,
                false,
                RemovalSceneRevision,
                pinnedPublication,
                diagnostics));
        EXPECT_FALSE(
            RVX::SampleRunnerTestAccess::HasCompletedSceneRemovalPublication(
                true,
                true,
                RemovalSceneRevision,
                pinnedPublication,
                diagnostics));
    }
} // namespace
