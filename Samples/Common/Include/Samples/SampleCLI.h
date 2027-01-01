#pragma once

/**
 * @file SampleCLI.h
 * @brief Shared command-line and JSON report helpers for sample applications.
 */

#include "Core/Diagnostics/DiagnosticValue.h"
#include "Core/Types.h"
#include "Render/GPUScene/GPUSceneDiagnostics.h"
#include "Render/RenderDiagnostics.h"
#include "RenderContracts/RenderExposure.h"
#include "RenderContracts/RenderFrameTypes.h"
#include "RenderContracts/RenderIdentity.h"
#include "RHI/RHIDefinitions.h"
#include "Resource/ResourceContentIdentity.h"
#include "Samples/SampleAssetCatalog.h"
#include "Samples/SampleFeatureReporter.h"
#include "Samples/SampleInfo.h"
#include "Samples/SampleParticleVfxDiagnostics.h"
#include "Samples/SampleRenderQualityDiagnostics.h"
#include "Samples/SampleWaterSurfaceDiagnostics.h"

#include <array>
#include <cmath>
#include <filesystem>
#include <iosfwd>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace RVX
{
    // Both the native receipt and its sample projection carry these temporal facts.
    [[nodiscard]] inline bool HasSampleSceneGIAdaptiveHistory(bool diffuseSampled, const auto& post) noexcept
    {
        return diffuseSampled && post.historySampled && post.historyResetReasons == RenderHistoryResetReason::None;
    }

    [[nodiscard]] inline bool MatchesSampleSceneGISampling(
        const RenderSceneGIStats& scene, uint32 requestedFlags, uint32 width = 0, uint32 height = 0,
        RenderSceneGISurfaceMode surfaceMode = RenderSceneGISurfaceMode::Disabled, uint64 frame = 0,
        RenderSceneGIRadianceMode radianceMode = RenderSceneGIRadianceMode::Disabled,
        RenderSceneGIAdaptiveMode adaptiveMode = RenderSceneGIAdaptiveMode::Disabled, bool historyValid = false) noexcept
    {
        if (!requestedFlags)
            return !scene.sampling && surfaceMode == RenderSceneGISurfaceMode::Disabled &&
                   radianceMode == RenderSceneGIRadianceMode::Disabled && adaptiveMode == RenderSceneGIAdaptiveMode::Disabled;
        return !scene.litReflections && scene.sampling && scene.sampling->tracedReceivers &&
               scene.sampling->Matches(scene.receivers, requestedFlags) &&
               (scene.sampling->surfaceCache
                    ? scene.sampling->surfaceCache->mode == surfaceMode && scene.sampling->surfaceCache->MatchesFrame(frame)
                    : surfaceMode == RenderSceneGISurfaceMode::Disabled) &&
               (scene.sampling->radianceCache
                    ? width == 2560u && height == 1440u && scene.sampling->radianceCache->mode == radianceMode &&
                      scene.sampling->radianceCache->MatchesFrame(frame)
                    : radianceMode == RenderSceneGIRadianceMode::Disabled) &&
               (scene.sampling->adaptive
                    ? width == 2560u && height == 1440u && scene.sampling->adaptive->mode == adaptiveMode &&
                      scene.sampling->adaptive->MatchesFrame(frame) && (!scene.sampling->adaptive->sourceFrame || historyValid)
                    : adaptiveMode == RenderSceneGIAdaptiveMode::Disabled) &&
               (!scene.sampling->screen || scene.sampling->screen->eligibleSlots <= scene.materials) &&
               (!scene.sampling->gather || (scene.sampling->gather->width == width &&
                                             scene.sampling->gather->height == height));
    }

    // Keep final and capture-window reports on the same dispatch counters.
    [[nodiscard]] inline auto SampleSceneGIGatherFields(const RenderSceneGIGatherStats& gather) noexcept
    {
        return std::array{
            std::pair{"width", gather.width}, std::pair{"height", gather.height},
            std::pair{"dispatchWidth", gather.dispatchWidth}, std::pair{"dispatchHeight", gather.dispatchHeight},
            std::pair{"activeProbes", gather.activeProbes}, std::pair{"probeDirections", gather.probeDirections},
            std::pair{"fallbackReceivers", gather.fallbackReceivers}, std::pair{"plannedFallback", gather.plannedFallback},
            std::pair{"gatheredReceivers", gather.gatheredReceivers}, std::pair{"resolvedFallback", gather.resolvedFallback},
            std::pair{"probeRays", gather.probeRays}, std::pair{"fallbackRays", gather.fallbackRays},
            std::pair{"plannedProbes", gather.plannedProbes}, std::pair{"plannedReceivers", gather.plannedReceivers},
            std::pair{"invalidPlans", gather.invalidPlans}};
    }

    [[nodiscard]] inline auto SampleSceneGISurfaceFields(const RenderSceneGISurfaceStats& cache) noexcept
    {
        using Field = std::pair<const char*, uint64>;
        return std::array{
            Field{"generation", cache.generation}, Field{"sourceFrame", cache.sourceFrame},
            Field{"capacity", cache.capacity}, Field{"stride", cache.stride}, Field{"eligible", cache.eligible},
            Field{"queries", cache.queries}, Field{"hits", cache.hits}, Field{"written", cache.written},
            Field{"contended", cache.contended}, Field{"reused", cache.reused}, Field{"refreshed", cache.refreshed},
            Field{"verified", cache.verified}, Field{"mismatches", cache.mismatches}, Field{"failures", cache.failures}};
    }

    [[nodiscard]] inline auto SampleSceneGIRadianceFields(const RenderSceneGIRadianceStats& cache) noexcept
    {
        using Field = std::pair<const char*, uint64>;
        return std::array{
            Field{"generation", cache.generation}, Field{"sourceFrame", cache.sourceFrame},
            Field{"capacity", cache.capacity}, Field{"stride", cache.stride}, Field{"eligible", cache.eligible},
            Field{"queries", cache.queries}, Field{"hits", cache.hits}, Field{"written", cache.written},
            Field{"collisions", cache.collisions}, Field{"rejected", cache.rejected}, Field{"overflow", cache.overflow},
            Field{"reused", cache.reused}, Field{"refreshed", cache.refreshed}, Field{"verified", cache.verified},
            Field{"highResiduals", cache.highResiduals}, Field{"tailSegments", cache.tailSegments},
            Field{"keyMisses", cache.keyMisses}, Field{"underfilled", cache.underfilled},
            Field{"poisoned", cache.poisoned}, Field{"failures", cache.failures}};
    }

    [[nodiscard]] inline auto SampleSceneGIAdaptiveFields(const RenderSceneGIAdaptiveStats& stats) noexcept
    {
        using Field = std::pair<const char*, uint64>;
        return std::array{
            Field{"sourceFrame", stats.sourceFrame}, Field{"fullQuads", stats.fullQuads},
            Field{"surfaceRejected", stats.surfaceRejected}, Field{"materialRejected", stats.materialRejected},
            Field{"motionRejected", stats.motionRejected}, Field{"historyRejected", stats.historyRejected},
            Field{"plannedQuads", stats.plannedQuads}, Field{"plannedMasked", stats.plannedMasked},
            Field{"testedQuads", stats.testedQuads}, Field{"contactRejected", stats.contactRejected},
            Field{"varianceRejected", stats.varianceRejected}, Field{"safeQuads", stats.safeQuads},
            Field{"safeMasked", stats.safeMasked}, Field{"sharedQuads", stats.sharedQuads},
            Field{"physicalFallback", stats.physicalFallback}, Field{"failures", stats.failures}};
    }

    // A screen hit replaces exactly one first ray and one hit. Visibility
    // queries remain physical, including their occluded segments.
    [[nodiscard]] inline bool HasSampleSceneGISamplingBudget(
        const RenderSceneGIStats& scene, uint32 rays, uint32 hits, uint32 transmissionSegments) noexcept
    {
        if (!scene.sampling)
            return false;
        const auto& sampling = *scene.sampling;
        const uint64 directions = sampling.DirectionCount();
        if (!sampling.screen && !sampling.gather)
            return directions + scene.shadowRays <= rays;
        if (sampling.gather && !sampling.MatchesPhysicalRays(rays, scene.shadowRays))
            return false;
        // Radiance reuse only terminates the suffix. Its first hit is still physical.
        if (sampling.radianceCache && !sampling.radianceCache->MatchesPhysicalRays(
                directions, rays, hits, scene.shadowRays, scene.shadowVisible, transmissionSegments, sampling.segmentLimit))
            return false;
        const auto* screen = sampling.screen ? &*sampling.screen : nullptr;
        // Eligible surfaces and confirmed screen proposals are physical diffuse hits.
        // Shadow hits can themselves be transmissions, so test the budgets separately.
        const uint64 confirmed = sampling.surfaceCache ? sampling.surfaceCache->eligible :
            screen && (sampling.flags & RenderSceneGISamplingSettings::RVX_SCREEN_VERIFY)
                ? screen->proposed - screen->differentMaterial : 0u;
        const uint64 reused = screen ? screen->reused : 0u;
        const uint64 logicalRays = uint64{rays} + reused;
        const uint64 logicalHits = uint64{hits} + reused;
        const uint64 evaluatedOrTransmitted = uint64{scene.lightEvaluations} + transmissionSegments;
        return directions && hits <= rays && scene.shadowRays <= rays &&
               confirmed + transmissionSegments <= hits && evaluatedOrTransmitted <= logicalHits &&
               scene.shadowRays <= evaluatedOrTransmitted &&
               scene.shadowVisible <= scene.shadowRays && scene.shadowVisible <= scene.lightEvaluations &&
               uint64{hits} + scene.shadowVisible <= rays &&
               confirmed + (scene.shadowRays - scene.shadowVisible) <= hits &&
               (!screen || screen->hardwareFirst <= rays - scene.shadowRays) &&
               directions + scene.shadowRays <= logicalRays &&
               logicalRays - scene.shadowRays <= directions * sampling.segmentLimit &&
               logicalRays - logicalHits - scene.shadowVisible <= directions &&
               scene.lightEvaluations <= directions &&
               uint64{scene.lightEvaluations} + scene.shadowRays <= logicalHits + scene.shadowVisible &&
               scene.shadowRays <= uint64{scene.lightEvaluations} * sampling.segmentLimit;
    }

    /** Host-only projection; scenario headers expose only the resulting diagnostic value. */
    [[nodiscard]] bool HasSampleTransparentTemporalExecution(
        const RenderExecutionReceipt& receipt, uint64 expectedPresentedFrame) noexcept;

    /** @brief Current JSON schema version written by sample report producers. */
    inline constexpr uint32 RVX_SAMPLE_REPORT_SCHEMA_VERSION = 36;
    /** Optional room study diagnostics use the current visual-contract report. */
    inline constexpr uint32 RVX_SAMPLE_REPORT_ROOM_GI_SSR_SCHEMA_VERSION = 36;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_RENDER_EXECUTION_RECEIPT_SCHEMA_VERSION = 20;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_POST_PROCESS_EXECUTION_SCHEMA_VERSION = 21;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_TEMPORAL_AA_EXECUTION_SCHEMA_VERSION = 22;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_EXPOSURE_EXECUTION_SCHEMA_VERSION = 23;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_AMBIENT_OCCLUSION_EXECUTION_SCHEMA_VERSION = 24;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_AMBIENT_OCCLUSION_MOTION_REPROJECTION_SCHEMA_VERSION =
            25;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_TOON_EXECUTION_SCHEMA_VERSION = 26;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_TRANSLUCENCY_EXECUTION_SCHEMA_VERSION = 27;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_COOKED_ONLY_ADMISSION_SCHEMA_VERSION = 28;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_PARTICLE_VFX_EXECUTION_SCHEMA_VERSION = 29;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_WATER_SURFACE_EXECUTION_SCHEMA_VERSION = 30;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_RUNTIME_ONLY_COMPOSITION_SCHEMA_VERSION = 31;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_HIZ_REFLECTION_EXECUTION_SCHEMA_VERSION = 32;
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_OPAQUE_SCENE_COLOR_PYRAMID_SCHEMA_VERSION = 33;
    /** Schema 34 has the legacy SSR projection without A3 trace-resolution evidence. */
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_HALF_RESOLUTION_SSR_EXECUTION_SCHEMA_VERSION = 34;
    /** Schema 35 has presentation receipts without Material V2 routing facts. */
    inline constexpr uint32
        RVX_SAMPLE_REPORT_PRE_PRESENTED_MATERIAL_V2_SCHEMA_VERSION = 35;
    inline constexpr uint32 RVX_SAMPLE_REPORT_PRE_VISUAL_CONTRACT_SCHEMA_VERSION = 19;
    inline constexpr uint32 RVX_SAMPLE_REPORT_SCENARIO_SCHEMA_VERSION = 12;
    inline constexpr uint32 RVX_SAMPLE_REPORT_ECS_DIAGNOSTICS_SCHEMA_VERSION = 13;
    inline constexpr uint32 RVX_SAMPLE_REPORT_PIXEL_PROBE_SCHEMA_VERSION = 16;

    /**
     * @brief Compatibility boundary for presentation-qualified renderer
     *        receipts consumed by Samples.
     *
     * Samples deliberately accept only the current RenderExecutionReceipt ABI:
     * an older receipt may be structurally meaningful for its own producer,
     * but cannot prove fields introduced by a current qualification contract.
     */
    [[nodiscard]] constexpr bool IsCurrentRenderExecutionReceiptSchema(
        const uint32 schemaVersion) noexcept
    {
        return schemaVersion == RVX_RENDER_EXECUTION_RECEIPT_SCHEMA_VERSION;
    }

    /** @brief Serialized value-only receipt evidence for one render upload stream. */
    struct SampleRenderUploadWorkDiagnostics
    {
        uint64 cpuCopiedPayloadBytes = 0;
        uint64 committedPayloadBytes = 0;
        uint32 mappedRangeCount = 0;
        uint32 committedRangeCount = 0;
        DiagnosticValue<uint64> hostVisibilitySynchronizedBytes =
            DiagnosticValue<uint64>::Unavailable(
                "No committed mapped host-write receipts were recorded");
        std::array<uint64,
                   RVX_RENDER_HOST_WRITE_SYNCHRONIZATION_SCOPE_COUNT>
            hostVisibilitySynchronizationScopeRangeCounts{};
        std::array<uint64,
                   RVX_RENDER_HOST_WRITE_SYNCHRONIZATION_SCOPE_COUNT>
            hostVisibilitySynchronizationScopeBytes{};
        uint64 gpuCopyBytes = 0;
        uint32 gpuCopyRangeCount = 0;
    };

    /** @brief Ordered and multiset summaries of actual raster dereferences. */
    struct SampleRasterTranscript
    {
        bool available = false;
        uint32 entryCount = 0;
        uint64 orderedIdentityHash = 0;
        uint64 consumedPayloadHash = 0;
        uint64 unorderedIdentityHash = 0;
        uint64 unorderedIdentityHashSecondary = 0;
        uint64 unorderedConsumedPayloadHash = 0;
        uint64 unorderedConsumedPayloadHashSecondary = 0;
    };

    /** @brief Scalar post-fence GPU-scene culling qualification evidence. */
    struct SampleGPUSceneCullingQualification
    {
        bool requested = false;
        bool required = false;
        bool readbackAllocated = false;
        bool copyRecorded = false;
        bool submissionAccepted = false;
        bool completionObserved = false;
        bool compared = false;
        bool matched = false;
        bool inputCoverageCompared = false;
        bool inputCoverageMatched = false;
        bool directVisibilityCoverageCompared = false;
        bool directVisibilityCoverageMatched = false;
        bool cullOutputsCompared = false;
        bool cullOutputsMatched = false;
        bool indirectArgumentsCompared = false;
        bool indirectArgumentsMatched = false;
        bool rasterPayloadCompared = false;
        bool rasterPayloadMatched = false;
        std::string mismatch = "NotRequested";
        uint32 activeRowCount = 0;
        uint32 drawGroupCount = 0;
        uint32 expectedInputPacketCount = 0;
        uint32 expectedGPUInputPacketCount = 0;
        uint32 observedGPUInputPacketCount = 0;
        uint32 expectedDirectVisiblePacketCount = 0;
        uint32 observedGPUVisiblePacketCount = 0;
        uint32 missingDirectVisiblePacketCount = 0;
        uint32 gpuOnlyVisiblePacketCount = 0;
        uint32 directInputPacketCount = 0;
        uint32 skippedInputPacketCount = 0;
        uint32 expectedVisibleInstanceCount = 0;
        uint32 observedVisibleInstanceCount = 0;
        uint32 expectedSubmittedDrawCount = 0;
        uint32 observedSubmittedDrawCount = 0;
        uint32 firstMismatchActiveRow = RVX_INVALID_INDEX;
        uint32 firstMismatchDrawGroup = RVX_INVALID_INDEX;
        uint32 firstMismatchResidentRow = RVX_INVALID_INDEX;
        uint32 expectedValue = 0;
        uint32 observedValue = 0;
        uint64 expectedGPUInputIdentityHash = 0;
        uint64 observedGPUInputIdentityHash = 0;
        uint64 planPacketIdentityHash = 0;
        uint64 expectedDirectVisibleIdentityHash = 0;
        uint64 observedGPUVisibleIdentityHash = 0;
        uint64 expectedRasterPayloadHash = 0;
        uint64 observedRasterPayloadHash = 0;
        uint64 expectedIndirectArgumentsHash = 0;
        uint64 observedIndirectArgumentsHash = 0;
        SampleRasterTranscript tierOneRasterTranscript{};
        SampleRasterTranscript tierOneRasterTranscriptReference{};
        bool tierOneRasterTranscriptCompared = false;
        bool tierOneRasterTranscriptMatched = false;
        uint32 firstRasterTranscriptMismatchEntry = RVX_INVALID_INDEX;
        uint64 expectedRasterTranscriptIdentityHash = 0;
        uint64 observedRasterTranscriptIdentityHash = 0;
        uint64 expectedRasterTranscriptPayloadHash = 0;
        uint64 observedRasterTranscriptPayloadHash = 0;
        uint64 cpuPayloadBytes = 0;
        std::string capturedTier = "Direct";
        uint64 frameSequence = 0;
        uint64 recordEpoch = 0;
        uint64 gpuSceneLeaseVersion = 0;
        uint64 candidateVersion = 0;
        uint64 activeRowVersion = 0;
        uint64 completionValue = 0;
    };

    /** @brief Scalar post-fence Direct Opaque physical readback evidence. */
    struct SampleDirectRasterReadbackQualification
    {
        bool requested = false;
        bool required = false;
        bool readbackAllocated = false;
        bool copyRecorded = false;
        bool submissionAccepted = false;
        bool completionObserved = false;
        bool compared = false;
        bool matched = false;
        bool identity = false;
        bool allDirectDrawsInstanced = false;
        std::string mismatch = "NotRequested";
        uint64 frameSequence = 0;
        uint64 recordEpoch = 0;
        uint32 sourceFrameSlot = RVX_INVALID_INDEX;
        uint32 firstMismatchIndex = RVX_INVALID_INDEX;
        uint32 firstMismatchRow = RVX_INVALID_INDEX;
        uint64 cpuPayloadBytes = 0;
        uint64 completionValue = 0;
        SampleRasterTranscript expectedTranscript{};
        SampleRasterTranscript observedTranscript{};
    };

    /**
     * @brief Completion-qualified owner cumulative mutation evidence.
     *
     * This intentionally stays in the in-process Sample diagnostics contract.
     * Per-frame Sample report JSON retains its established schema while stress
     * qualification can compare durable completed-frame watermarks.
     */
    struct SampleRenderMutationEvidenceDiagnostics
    {
        bool available = false;
        bool saturated = false;
        uint64 evidenceEpoch = 0;
        uint64 completedPresentationCount = 0;
        uint64 completedFrameSequence = 0;
        uint64 requiredSceneRevision = 0;
        uint64 appliedSceneRevision = 0;

        uint64 sceneFullRebuildCount = 0;
        uint64 sceneIncrementalCommitCount = 0;
        uint64 sceneRebuiltObjectCount = 0;
        uint64 sceneRemovedObjectCount = 0;

        uint64 gpuSceneFullPublicationCount = 0;
        uint64 gpuSceneIncrementalPublicationCount = 0;
        uint64 gpuSceneIdentityOnlyPublicationCount = 0;
        uint64 gpuSceneMaterializedObjectCount = 0;
        uint64 gpuSceneAddCount = 0;
        uint64 gpuSceneUpdateCount = 0;
        uint64 gpuSceneRemoveCount = 0;
        uint64 gpuSceneNoOpCount = 0;

        uint64 gpuSceneSubmittedUploadCount = 0;
        uint64 gpuSceneUploadBytes = 0;
        uint64 gpuSceneUploadRangeCount = 0;
        uint64 gpuSceneFullUploadCount = 0;
        std::array<uint64, GPU_SCENE_DIAGNOSTICS_TABLE_COUNT>
            gpuSceneSubmittedUploadedRowCount{};

        uint64 gpuCullingInstancePatchedRowCount = 0;
        uint64 gpuCullingCandidatePatchedRowCount = 0;
        uint64 gpuCullingActiveRowPatchedRowCount = 0;
        uint64 gpuCullingInstanceUploadedRowCount = 0;
        uint64 gpuCullingCandidateUploadedRowCount = 0;
        uint64 gpuCullingActiveRowUploadedRowCount = 0;
        uint64 gpuCullingInstanceUploadBytes = 0;
        uint64 gpuCullingCandidateUploadBytes = 0;
        uint64 gpuCullingActiveRowUploadBytes = 0;
        uint64 gpuCullingInstanceFullMaterializationCount = 0;
        uint64 gpuCullingCandidateFullMaterializationCount = 0;
        uint64 gpuCullingActiveRowFullMaterializationCount = 0;
        uint64 gpuCullingContinuityFullMaterializationCount = 0;
        uint64 gpuCullingCapacityFullMaterializationCount = 0;

        uint64 directRasterInstancePatchedRowCount = 0;
        uint64 directRasterIndexPatchedRowCount = 0;
        uint64 directRasterInstanceUploadBytes = 0;
        uint64 directRasterIndexUploadBytes = 0;
        uint64 directRasterInstanceFullMaterializationCount = 0;
        uint64 directRasterIndexFullMaterializationCount = 0;

        uint32 gpuCullingOwnerCount = 0;
        uint32 directRasterOwnerCount = 0;
    };

    /** @brief Completion-qualified value receipt for an actually rendered material. */
    struct SamplePresentedMaterialBindingReceipt
    {
        RenderResourceHandle material{};
        uint64 contentRevision = 0;
        uint64 descriptorContentKey = 0;
        uint64 descriptorRevision = 0;
        std::vector<MaterialBindingTextureEntry> textureEntries{};
        bool fallbackUsed = false;
        uint64 frameSequence = 0;
        uint64 presentationSequence = 0;
        uint64 parameterLayoutHash = 0;
        uint64 featureMask = 0;
        MaterialShadingModel shadingModel = MaterialShadingModel::StandardLit;
        SurfacePathEligibility surfacePathEligibility =
            SurfacePathEligibility::Unsupported;

        [[nodiscard]] bool IsValid() const noexcept
        {
            return material.IsValid() && contentRevision != 0 &&
                   descriptorContentKey != 0 && descriptorRevision != 0 &&
                   MatchesMaterialParameterLayout(parameterLayoutHash, featureMask) &&
                   shadingModel <= MaterialShadingModel::ThinTransmission &&
                   surfacePathEligibility < SurfacePathEligibility::Unsupported &&
                   frameSequence != 0 && presentationSequence != 0;
        }
    };

    /** @brief Completion-qualified value receipt for a fully uploaded palette. */
    struct SamplePresentedSkinningPaletteReceipt
    {
        uint64 providerComponentId = 0;
        uint64 sourceModelResourceId = 0;
        uint64 poseSequence = 0;
        uint64 paletteHash = 0;
        uint32 paletteCount = 0;
        RenderSkinningPaletteExecutionLane lane =
            RenderSkinningPaletteExecutionLane::Direct;
        uint64 frameSequence = 0;
        uint64 presentationSequence = 0;

        [[nodiscard]] bool IsValid() const noexcept
        {
            return providerComponentId != 0 && sourceModelResourceId != 0 &&
                   poseSequence != 0 && paletteHash != 0 &&
                   paletteCount != 0 &&
                   lane == RenderSkinningPaletteExecutionLane::Direct &&
                   frameSequence != 0 && presentationSequence != 0;
        }
    };

    struct SampleCLIOptions
    {
        RHIBackendType backend = RHIBackendType::Auto;
        bool smoke = false;
        uint32 frames = 0;
        std::filesystem::path screenshotPath;
        std::filesystem::path reportPath;
        bool pixelProbeEnabled = false;
        uint32 pixelProbeX = 0;
        uint32 pixelProbeY = 0;
        /** @brief Explicit one-shot post-fence GPUScene culling readback. */
        bool gpuSceneCullingQualificationEnabled = false;
        /** @brief Explicit one-shot Direct Opaque physical readback. */
        bool directOpaqueRasterReadbackQualificationEnabled = false;
        /** @brief Explicit one-shot post-Present exposure-state readback. */
        bool exposureQualificationProbeEnabled = false;
        /** @brief Explicit one-shot post-Present GTAO readback. */
        bool ambientOcclusionQualificationProbeEnabled = false;
        /** Explicit one-shot post-Present Hi-Z SSR route-mask readback. */
        bool hiZReflectionQualificationProbeEnabled = false;
        /**
         * @brief Explicit one-shot Toon/outline presentation probe.
         *
         * The runner accepts this intent now, but it must remain fail-closed
         * until the Render facade publishes the matching immutable receipt and
         * implements RequestToonOutlineQualificationProbe().
         */
        bool toonOutlineQualificationProbeEnabled = false;
        /** GFX15 qualification intent; execution evidence remains renderer-owned. */
        bool translucencyQualificationProbeEnabled = false;
        uint32 width = RVX_SAMPLE_DEFAULT_WIDTH;
        uint32 height = RVX_SAMPLE_DEFAULT_HEIGHT;
        std::string quality = "default";
        bool diagnostics = false;
        bool enableValidation = true;
        bool showHelp = false;
        bool borderlessWindow = false;
    };

    /**
     * @brief Narrow, presentation-bound post-process execution evidence.
     *
     * This is deliberately a value projection rather than a copy of
     * RenderExecutionReceipt. Sample scenarios may evaluate the public
     * contract without receiving renderer-private graph or pass objects.
     */
    struct SamplePostProcessExecutionDiagnostics
    {
        bool available = false;
        uint32 executionReceiptSchemaVersion = 0;
        bool executionReceiptStructurallyValid = false;
        bool executionReceiptAvailable = false;
        bool executionReceiptGraphComposed = false;
        bool executionReceiptExecutionSucceeded = false;
        bool executionReceiptPresented = false;
        bool executionReceiptSucceeded = false;
        uint64 frameFeatureSequence = 0;
        uint64 receiptFrameSequence = 0;
        uint64 lastPresentedFrameSequence = 0;
        bool presentedFrameAligned = false;
        bool mainView = false;
        uint64 sceneRuntimeId = 0;
        uint64 cameraEntityPacked = 0;
        uint32 subViewIndex = 0;

        bool postProcessFeatureFound = false;
        bool postProcessFeatureSelected = false;
        bool postProcessFeatureExecuted = false;
        bool postProcessFeatureFallbackUsed = false;
        uint32 postProcessFeatureGraphPassCount = 0;
        uint32 postProcessFeatureExecutedGraphPassCount = 0;

        bool postProcessReceiptStructurallyValid = false;
        uint64 planContentHash = 0;
        /** Renderer-projected immutable exposure state; never scenario-authored. */
        uint64 exposureStateContentHash = 0;
        uint64 toneMapExposureStateHash = 0;
        uint64 bloomExposureStateHash = 0;
        uint64 taaExposureStateHash = 0;
        RenderExposureMode exposureMode = RenderExposureMode::ManualEV100;
        bool exposureRequested = false;
        bool exposurePipelineReady = false;
        bool exposureInputsReady = false;
        bool exposureExecuted = false;
        uint32 exposureHistogramPassCount = 0;
        uint32 exposureAdaptationPassCount = 0;
        bool exposureHistoryAvailableBefore = false;
        bool exposureHistorySampled = false;
        bool exposureHistoryCandidateProduced = false;
        bool exposureHistoryCommitted = false;
        bool exposureHistoryAbandoned = false;
        RenderHistoryResetReason exposureHistoryResetReasons =
            RenderHistoryResetReason::None;
        bool exposureProbeRequested = false;
        bool exposureProbeReady = false;
        float32 targetEV100 = std::numeric_limits<float32>::quiet_NaN();
        float32 adaptedEV100 = std::numeric_limits<float32>::quiet_NaN();
        float32 exposureScale = std::numeric_limits<float32>::quiet_NaN();
        float32 preExposure = std::numeric_limits<float32>::quiet_NaN();
        float32 previousPreExposure =
            std::numeric_limits<float32>::quiet_NaN();
        uint32 toneMappingPassCount = 0;
        uint32 bloomPassCount = 0;
        uint32 colorGradingPassCount = 0;
        uint32 fxaaPassCount = 0;
        uint32 taaPassCount = 0;
        RenderAntiAliasingMode antiAliasingMode =
            RenderAntiAliasingMode::None;
        bool taaRequested = false;
        bool taaPipelineReady = false;
        bool taaInputsReady = false;
        bool taaExecuted = false;
        bool historyAvailableBefore = false;
        bool historySampled = false;
        bool historyCandidateProduced = false;
        bool historyCommitted = false;
        bool historyAbandoned = false;
        RenderHistoryResetReason historyResetReasons =
            RenderHistoryResetReason::None;
        Vec2 currentJitterPixels = Vec2(0.0f);
        Vec2 previousJitterPixels = Vec2(0.0f);
        uint32 taaResolveGraphPassCount = 0;
        /** Independent history-store nodes; fused TAA requires zero. */
        uint32 taaHistoryStoreGraphPassCount = 0;
        PostProcessColorDomain inputColorDomain =
            PostProcessColorDomain::Unknown;
        PostProcessColorDomain plannedOutputColorDomain =
            PostProcessColorDomain::Unknown;
        PostProcessColorDomain storedOutputColorDomain =
            PostProcessColorDomain::Unknown;
        RHIFormat finalOutputFormat = RHIFormat::Unknown;
        PostProcessTransfer toneMappingTransfer = PostProcessTransfer::None;
        PostProcessTransfer presentationTransfer = PostProcessTransfer::None;
        bool hdrInputReady = false;
        bool displayLinearOutputReady = false;
        bool encodedOutputReady = false;
        bool fallbackUsed = false;
        std::string diagnostic;

        /** @brief True only for a structurally valid, exactly presented main view. */
        [[nodiscard]] bool HasQualifiedPresentation() const noexcept
        {
            const bool presentedMainView =
                presentedFrameAligned && frameFeatureSequence != 0 &&
                frameFeatureSequence == receiptFrameSequence &&
                receiptFrameSequence == lastPresentedFrameSequence && mainView;
            const bool commonColorContract =
                inputColorDomain == PostProcessColorDomain::SceneLinearHDR &&
                storedOutputColorDomain ==
                    PostProcessColorDomain::DisplayEncodedLDR &&
                finalOutputFormat != RHIFormat::Unknown;
            const bool srgbPresentationContract =
                commonColorContract &&
                plannedOutputColorDomain ==
                    PostProcessColorDomain::DisplayLinearLDR &&
                IsSRGBFormat(finalOutputFormat) &&
                toneMappingTransfer ==
                    PostProcessTransfer::SceneLinearToDisplayLinear &&
                presentationTransfer ==
                    PostProcessTransfer::DisplayLinearToEncoded &&
                displayLinearOutputReady;
            const bool unormPresentationContract =
                commonColorContract &&
                plannedOutputColorDomain ==
                    PostProcessColorDomain::DisplayEncodedLDR &&
                !IsSRGBFormat(finalOutputFormat) &&
                toneMappingTransfer ==
                    PostProcessTransfer::SceneLinearToDisplayEncoded &&
                presentationTransfer ==
                    PostProcessTransfer::SceneLinearToDisplayEncoded &&
                !displayLinearOutputReady;

            const bool supportedExecutionReceipt =
                IsCurrentRenderExecutionReceiptSchema(
                    executionReceiptSchemaVersion);
            return available && supportedExecutionReceipt &&
                   executionReceiptStructurallyValid &&
                   executionReceiptAvailable && executionReceiptGraphComposed &&
                   executionReceiptExecutionSucceeded &&
                   executionReceiptPresented && executionReceiptSucceeded &&
                   presentedMainView &&
                   postProcessFeatureFound && postProcessFeatureSelected &&
                   postProcessFeatureExecuted && !postProcessFeatureFallbackUsed &&
                   postProcessFeatureGraphPassCount != 0 &&
                   postProcessFeatureExecutedGraphPassCount ==
                       postProcessFeatureGraphPassCount &&
                   postProcessReceiptStructurallyValid &&
                   planContentHash != 0 && toneMappingPassCount == 1 &&
                   hdrInputReady &&
                   encodedOutputReady && !fallbackUsed &&
                   (srgbPresentationContract || unormPresentationContract);
        }

        /** @brief Exact immutable exposure-state identity shared by HDR consumers. */
        [[nodiscard]] bool HasSharedExposureState() const noexcept
        {
            const bool bloomMatches = bloomPassCount == 0
                ? bloomExposureStateHash == 0
                : bloomExposureStateHash == exposureStateContentHash;
            const bool taaMatches = antiAliasingMode != RenderAntiAliasingMode::TAA
                ? taaExposureStateHash == 0
                : taaExposureStateHash == exposureStateContentHash;
            return exposureStateContentHash != 0 &&
                   toneMapExposureStateHash == exposureStateContentHash &&
                   bloomMatches && taaMatches;
        }

        /** @brief Probe values obey the sole public EV100 calibration. */
        [[nodiscard]] bool HasPhysicallyConsistentExposureProbe(
            float32 exposureCompensationEV = 0.0f) const noexcept
        {
            if (!exposureProbeRequested || !exposureProbeReady ||
                targetEV100 < RVX_RENDER_EXPOSURE_MIN_EV100 ||
                targetEV100 > RVX_RENDER_EXPOSURE_MAX_EV100 ||
                adaptedEV100 < RVX_RENDER_EXPOSURE_MIN_EV100 ||
                adaptedEV100 > RVX_RENDER_EXPOSURE_MAX_EV100)
            {
                return false;
            }
            float32 expectedScale = 0.0f;
            if (!TryCalculateRenderExposureScale(
                    adaptedEV100, exposureCompensationEV, expectedScale))
            {
                return false;
            }
            return AreRenderExposureScalesEquivalent(
                       exposureScale, expectedScale) &&
                   IsValidRenderExposureScale(preExposure) &&
                   IsValidRenderExposureScale(previousPreExposure);
        }

        /** @brief Exact GFX12 Manual EV100 receipt with qualification readback. */
        [[nodiscard]] bool IsManualEV100ExposureQualificationReady() const noexcept
        {
            return HasQualifiedPresentation() && HasSharedExposureState() &&
                   exposureMode == RenderExposureMode::ManualEV100 &&
                   exposureRequested && exposurePipelineReady &&
                   exposureInputsReady && exposureExecuted &&
                   exposureHistogramPassCount == 0 &&
                   exposureAdaptationPassCount == 1 &&
                   exposureHistoryAvailableBefore && exposureHistorySampled &&
                   exposureHistoryCandidateProduced &&
                   exposureHistoryCommitted && !exposureHistoryAbandoned &&
                   exposureHistoryResetReasons == RenderHistoryResetReason::None &&
                   HasPhysicallyConsistentExposureProbe() &&
                   AreRenderExposureScalesEquivalent(
                       preExposure, exposureScale) &&
                   AreRenderExposureScalesEquivalent(
                       previousPreExposure, exposureScale) &&
                   bloomPassCount == 1 &&
                   IsTemporalAAQualificationReady();
        }

        /** @brief Exact GFX12 histogram-auto receipt with Present-safe history. */
        [[nodiscard]] bool IsHistogramAutoExposureQualificationReady() const noexcept
        {
            return HasQualifiedPresentation() && HasSharedExposureState() &&
                   exposureMode == RenderExposureMode::HistogramAuto &&
                   exposureRequested && exposurePipelineReady &&
                   exposureInputsReady && exposureExecuted &&
                   exposureHistogramPassCount == 2 &&
                   exposureAdaptationPassCount == 1 &&
                   exposureHistoryAvailableBefore && exposureHistorySampled &&
                   exposureHistoryCandidateProduced && exposureHistoryCommitted &&
                   !exposureHistoryAbandoned &&
                   exposureHistoryResetReasons == RenderHistoryResetReason::None &&
                   HasPhysicallyConsistentExposureProbe() &&
                   bloomPassCount == 1 &&
                   IsTemporalAAQualificationReady();
        }

        /** @brief Exact GFX10 Bloom/ColorGrade/FXAA qualification contract. */
        [[nodiscard]] bool IsQualificationReady() const noexcept
        {
            return HasQualifiedPresentation() &&
                   antiAliasingMode == RenderAntiAliasingMode::FXAA &&
                   bloomPassCount == 1 && colorGradingPassCount == 1 &&
                   fxaaPassCount == 1 && taaPassCount == 0 && !taaRequested &&
                   !taaPipelineReady && !taaInputsReady && !taaExecuted &&
                   !historyAvailableBefore && !historySampled &&
                   !historyCandidateProduced && !historyCommitted &&
                   !historyAbandoned &&
                   historyResetReasons == RenderHistoryResetReason::None &&
                   currentJitterPixels == Vec2(0.0f) &&
                   previousJitterPixels == Vec2(0.0f) &&
                   taaResolveGraphPassCount == 0 &&
                   taaHistoryStoreGraphPassCount == 0;
        }

        /** @brief Exact GFX11 temporal resolve and present-commit qualification. */
        [[nodiscard]] bool IsTemporalAAQualificationReady() const noexcept
        {
            return HasQualifiedPresentation() &&
                   antiAliasingMode == RenderAntiAliasingMode::TAA &&
                   fxaaPassCount == 0 && taaPassCount == 1 && taaRequested &&
                   taaPipelineReady && taaInputsReady && taaExecuted &&
                   historyAvailableBefore && historySampled &&
                   historyCandidateProduced && historyCommitted &&
                   !historyAbandoned &&
                   historyResetReasons == RenderHistoryResetReason::None &&
                   std::isfinite(currentJitterPixels.x) &&
                   std::isfinite(currentJitterPixels.y) &&
                   std::isfinite(previousJitterPixels.x) &&
                   std::isfinite(previousJitterPixels.y) &&
                   currentJitterPixels != previousJitterPixels &&
                   taaResolveGraphPassCount == 1 &&
                   taaHistoryStoreGraphPassCount == 0;
        }
    };

    /**
     * @brief Narrow, presentation-bound ambient-occlusion execution evidence.
     *
     * This remains a separate projection from post processing: GTAO produces a
     * scene texture consumed by indirect lighting before HDR post processing.
     * Sample scenarios only receive immutable receipt values, never graph
     * handles, pass objects, or renderer-private history resources.
     */
    struct SampleAmbientOcclusionExecutionDiagnostics
    {
        bool available = false;
        uint32 executionReceiptSchemaVersion = 0;
        bool executionReceiptStructurallyValid = false;
        bool executionReceiptAvailable = false;
        bool executionReceiptGraphComposed = false;
        bool executionReceiptExecutionSucceeded = false;
        bool executionReceiptPresented = false;
        bool executionReceiptSucceeded = false;
        uint64 frameFeatureSequence = 0;
        uint64 receiptFrameSequence = 0;
        uint64 lastPresentedFrameSequence = 0;
        bool presentedFrameAligned = false;
        bool mainView = false;
        uint64 sceneRuntimeId = 0;
        uint64 cameraEntityPacked = 0;
        uint32 subViewIndex = 0;

        bool receiptStructurallyValid = false;
        uint64 planContentHash = 0;
        bool requested = false;
        bool pipelineReady = false;
        bool inputsReady = false;
        bool executed = false;
        bool lightingConsumerExecuted = false;
        bool linearDepthInputReady = false;
        bool worldNormalInputReady = false;
        /** @brief The GTAO resolve consumed the view's motion-vector field. */
        bool velocityInputReady = false;
        /** @brief The source velocity pass executed for the presented view. */
        bool velocityProducerExecuted = false;
        bool outputPublished = false;
        RHIFormat outputFormat = RHIFormat::Unknown;
        uint32 horizonSearchGraphPassCount = 0;
        uint32 bilateralDenoiseGraphPassCount = 0;
        uint32 temporalResolveGraphPassCount = 0;
        bool historyAvailableBefore = false;
        bool historySampled = false;
        /** @brief History sampling used motion-vector reprojection. */
        bool motionReprojectionUsed = false;
        /** @brief The qualified frame contains genuine unjittered camera motion. */
        bool viewProjectionMotionObserved = false;
        bool historyCandidateProduced = false;
        bool historyCommitted = false;
        bool historyAbandoned = false;
        RenderHistoryResetReason historyResetReasons =
            RenderHistoryResetReason::None;
        uint64 aoFieldContentHash = 0;
        uint64 lightingAOFieldContentHash = 0;
        uint64 velocityFieldIdentity = 0;
        uint32 consumerMask = 0;
        bool probeRequested = false;
        bool probeReady = false;
        uint32 probeSampleCount = 0;
        uint32 probeOccludedSampleCount = 0;
        float32 probeMinVisibility = std::numeric_limits<float32>::quiet_NaN();
        float32 probeMeanVisibility = std::numeric_limits<float32>::quiet_NaN();
        float32 probeMaxVisibility = std::numeric_limits<float32>::quiet_NaN();
        bool fallbackUsed = false;
        std::string diagnostic;

        /** @brief True once GTAO was genuinely executed for the presented view. */
        [[nodiscard]] bool IsExecutionReady() const noexcept
        {
            const bool presentedMainView =
                presentedFrameAligned && frameFeatureSequence != 0 &&
                frameFeatureSequence == receiptFrameSequence &&
                receiptFrameSequence == lastPresentedFrameSequence && mainView;
            return available && IsCurrentRenderExecutionReceiptSchema(
                   executionReceiptSchemaVersion) &&
                   executionReceiptStructurallyValid &&
                   executionReceiptAvailable && executionReceiptGraphComposed &&
                   executionReceiptExecutionSucceeded &&
                   executionReceiptPresented && executionReceiptSucceeded &&
                   presentedMainView && receiptStructurallyValid &&
                   planContentHash != 0 && requested && pipelineReady &&
                   inputsReady && executed && linearDepthInputReady &&
                   worldNormalInputReady && velocityInputReady &&
                   velocityProducerExecuted && velocityFieldIdentity != 0 &&
                   outputPublished &&
                   outputFormat == RHIFormat::R8_UNORM &&
                   horizonSearchGraphPassCount != 0 &&
                   bilateralDenoiseGraphPassCount >= 2 &&
                   temporalResolveGraphPassCount == 1 && !fallbackUsed;
        }

        /** @brief True only after a non-neutral probe and post-Present history commit. */
        [[nodiscard]] bool IsQualificationReady() const noexcept
        {
            constexpr uint32 ExpectedIndirectOnlyConsumerMask = 0x7u;
            return IsExecutionReady() && historyAvailableBefore &&
                   historySampled && motionReprojectionUsed &&
                   viewProjectionMotionObserved &&
                   historyCandidateProduced &&
                   historyCommitted && !historyAbandoned &&
                   historyResetReasons == RenderHistoryResetReason::None &&
                   lightingConsumerExecuted && aoFieldContentHash != 0 &&
                   aoFieldContentHash == lightingAOFieldContentHash &&
                   consumerMask == ExpectedIndirectOnlyConsumerMask &&
                   probeRequested && probeReady && probeSampleCount != 0 &&
                   probeOccludedSampleCount != 0 &&
                   probeOccludedSampleCount < probeSampleCount &&
                   std::isfinite(probeMinVisibility) &&
                   std::isfinite(probeMeanVisibility) &&
                   std::isfinite(probeMaxVisibility) &&
                   probeMinVisibility >= 0.0f && probeMinVisibility < 1.0f &&
                   probeMeanVisibility >= probeMinVisibility &&
                   probeMeanVisibility < 1.0f &&
                   probeMaxVisibility >= probeMeanVisibility &&
                   probeMaxVisibility <= 1.0f;
        }
    };

    /**
     * @brief Presentation-bound evidence for the exact Hi-Z screen-space route.
     *
     * Reflection scheduling alone is deliberately insufficient.  The sample
     * sees this projection only after the renderer's route-mask readback has
     * completed for the same frame that crossed the presentation boundary.
     */
    struct SampleHiZReflectionExecutionDiagnostics
    {
        bool available = false;
        uint32 executionReceiptSchemaVersion = 0;
        bool executionReceiptStructurallyValid = false;
        bool executionReceiptAvailable = false;
        bool executionReceiptGraphComposed = false;
        bool executionReceiptExecutionSucceeded = false;
        bool executionReceiptPresented = false;
        bool executionReceiptSucceeded = false;
        uint64 frameFeatureSequence = 0;
        uint64 receiptFrameSequence = 0;
        uint64 lastPresentedFrameSequence = 0;
        bool presentedFrameAligned = false;
        bool mainView = false;

        bool graphExecutionFinalized = false;
        bool requested = false;
        bool supported = false;
        bool scheduled = false;
        bool executed = false;
        bool hiZBuilt = false;
        bool globalIBLReady = false;
        bool fallbackChainResolved = false;
        bool screenSpaceRequested = false;
        bool screenSpaceTraceInputsReady = false;
        bool screenSpaceTraceScheduled = false;
        bool halfResolutionTrace = false;
        bool guidedUpscaleScheduled = false;
        bool guidedUpscaleExecuted = false;
        bool screenSpaceApplied = false;
        bool probesApplied = false;
        bool reflectionRouteEvidenceReady = false;
        uint32 routeMaskRadianceSchemaVersion = 0;
        bool localProbeRadianceQualified = false;
        bool globalIBLRadianceQualified = false;
        uint32 readyProbeCount = 0;
        uint32 hiZMipCount = 0;
        uint32 hiZGraphPassCount = 0;
        uint32 traceGraphPassCount = 0;
        uint32 resolveGraphPassCount = 0;
        RenderOutputExtent traceExtent{};
        RenderOutputExtent resolvedExtent{};
        uint64 reflectionFrameSequence = 0;
        uint64 reflectionPlanIdentity = 0;
        uint64 lightingPlanIdentity = 0;
        uint64 configurationIdentity = 0;
        uint64 pipelineIdentity = 0;
        uint64 depthPyramidIdentity = 0;
        uint64 reflectionSurfaceIdentity = 0;
        uint64 exposureStateContentHash = 0;
        uint64 screenSpaceHitPixelCount = 0;
        uint64 localProbePixelCount = 0;
        uint64 globalIBLPixelCount = 0;
        uint64 reflectionReadbackSampleCount = 0;
        uint64 reflectionRouteSampleCount = 0;
        uint64 backgroundPixelCount = 0;
        uint64 nonReflectivePixelCount = 0;
        std::string fallbackReason;

        [[nodiscard]] bool IsExecutionReady() const noexcept
        {
            const bool presentedMainView =
                presentedFrameAligned && frameFeatureSequence != 0 &&
                frameFeatureSequence == receiptFrameSequence &&
                receiptFrameSequence == lastPresentedFrameSequence && mainView;
            const RenderOutputExtent expectedHalfExtent{
                resolvedExtent.width / 2U + resolvedExtent.width % 2U,
                resolvedExtent.height / 2U + resolvedExtent.height % 2U};
            const bool traceResolutionMatches = traceExtent.IsValid() &&
                resolvedExtent.IsValid() &&
                (halfResolutionTrace
                    ? (traceExtent == expectedHalfExtent &&
                       guidedUpscaleScheduled && guidedUpscaleExecuted)
                    : (traceExtent == resolvedExtent &&
                       !guidedUpscaleScheduled && !guidedUpscaleExecuted));
            return available && IsCurrentRenderExecutionReceiptSchema(
                   executionReceiptSchemaVersion) &&
                   executionReceiptStructurallyValid &&
                   executionReceiptAvailable && executionReceiptGraphComposed &&
                   executionReceiptExecutionSucceeded &&
                   executionReceiptPresented && executionReceiptSucceeded &&
                   presentedMainView && graphExecutionFinalized && requested &&
                   supported && scheduled && executed && hiZBuilt &&
                   globalIBLReady && fallbackChainResolved &&
                   screenSpaceRequested && screenSpaceTraceInputsReady &&
                   screenSpaceTraceScheduled &&
                   screenSpaceApplied && probesApplied &&
                   reflectionRouteEvidenceReady &&
                   routeMaskRadianceSchemaVersion == 1 &&
                   localProbeRadianceQualified &&
                   globalIBLRadianceQualified && readyProbeCount != 0 &&
                   hiZMipCount != 0 && hiZGraphPassCount == hiZMipCount &&
                   traceGraphPassCount == 1 && resolveGraphPassCount == 1 &&
                   traceResolutionMatches &&
                   reflectionFrameSequence == receiptFrameSequence &&
                   reflectionPlanIdentity != 0 && lightingPlanIdentity != 0 &&
                   configurationIdentity != 0 && pipelineIdentity != 0 &&
                   depthPyramidIdentity != 0 && reflectionSurfaceIdentity != 0 &&
                   exposureStateContentHash != 0 &&
                   screenSpaceHitPixelCount != 0 &&
                   localProbePixelCount != 0 &&
                   globalIBLPixelCount != 0 &&
                   reflectionReadbackSampleCount != 0 &&
                   reflectionRouteSampleCount != 0 &&
                   screenSpaceHitPixelCount + localProbePixelCount +
                           globalIBLPixelCount ==
                       reflectionRouteSampleCount &&
                   backgroundPixelCount + nonReflectivePixelCount +
                           reflectionRouteSampleCount ==
                       reflectionReadbackSampleCount &&
                   fallbackReason.empty();
        }
    };

    /**
     * @brief Presentation-bound value projection of ToonLit raster evidence.
     *
     * The host constructs this only from an immutable schema-v11 renderer
     * receipt.  The public report intentionally contains only stable material
     * execution facts; it never derives a result from requested sample policy.
     */
    struct SampleToonLightingExecutionDiagnostics
    {
        bool available = false;
        uint32 executionReceiptSchemaVersion = 0;
        bool executionReceiptStructurallyValid = false;
        bool executionReceiptAvailable = false;
        bool executionReceiptGraphComposed = false;
        bool executionReceiptExecutionSucceeded = false;
        bool executionReceiptPresented = false;
        bool executionReceiptSucceeded = false;
        uint64 frameFeatureSequence = 0;
        uint64 receiptFrameSequence = 0;
        uint64 lastPresentedFrameSequence = 0;
        bool presentedFrameAligned = false;
        bool mainView = false;

        bool requested = false;
        bool pipelineReady = false;
        bool inputsReady = false;
        bool executed = false;
        /** Canonical program family resolved from the renderer value identity. */
        std::string programFamily;
        uint32 materialCount = 0;
        uint32 drawCount = 0;
        uint32 forwardShadedDrawCount = 0;
        uint32 deferredShadedDrawCount = 0;
        uint32 standardLitFallbackCount = 0;
        uint32 materialFallbackCount = 0;
        bool bandsApplied = false;
        bool specularThresholdApplied = false;
        bool rimApplied = false;
        bool shadowTintApplied = false;
        uint32 materialTableSchemaVersion = 0;
        uint64 materialTableContentHash = 0;

        [[nodiscard]] bool IsExecutionReady() const noexcept
        {
            const bool presentedMainView =
                presentedFrameAligned && frameFeatureSequence != 0 &&
                frameFeatureSequence == receiptFrameSequence &&
                receiptFrameSequence == lastPresentedFrameSequence && mainView;
            const bool oneRasterPathExecuted =
                (forwardShadedDrawCount != 0) !=
                (deferredShadedDrawCount != 0);
            return available && IsCurrentRenderExecutionReceiptSchema(
                   executionReceiptSchemaVersion) &&
                   executionReceiptStructurallyValid &&
                   executionReceiptAvailable && executionReceiptGraphComposed &&
                   executionReceiptExecutionSucceeded &&
                   executionReceiptPresented && executionReceiptSucceeded &&
                   presentedMainView && requested && pipelineReady && inputsReady &&
                   executed && !programFamily.empty() && materialCount != 0 &&
                   drawCount != 0 &&
                   forwardShadedDrawCount + deferredShadedDrawCount == drawCount &&
                   oneRasterPathExecuted && standardLitFallbackCount == 0 &&
                   materialFallbackCount == 0 && bandsApplied &&
                   specularThresholdApplied && rimApplied && shadowTintApplied &&
                   materialTableSchemaVersion != 0 &&
                   materialTableContentHash != 0;
        }
    };

    /**
     * @brief Presentation-bound value projection of the HDR Toon outline.
     *
     * Qualification-only verifier metadata remains in-process so the public
     * JSON shape stays limited to its documented, capability-facing facts.
     */
    struct SampleToonOutlineExecutionDiagnostics
    {
        bool available = false;
        uint32 executionReceiptSchemaVersion = 0;
        bool executionReceiptStructurallyValid = false;
        bool executionReceiptAvailable = false;
        bool executionReceiptGraphComposed = false;
        bool executionReceiptExecutionSucceeded = false;
        bool executionReceiptPresented = false;
        bool executionReceiptSucceeded = false;
        uint64 frameFeatureSequence = 0;
        uint64 receiptFrameSequence = 0;
        uint64 lastPresentedFrameSequence = 0;
        bool presentedFrameAligned = false;
        bool mainView = false;

        bool requested = false;
        bool pipelineReady = false;
        bool inputsReady = false;
        bool executed = false;
        bool depthInputReady = false;
        bool worldNormalInputReady = false;
        bool materialIdentityInputReady = false;
        bool materialTableInputReady = false;
        bool temporalOrderingValidated = false;
        uint32 taaSequenceIndex = 0;
        uint32 outlineSequenceIndex = 0;
        uint32 toneMapSequenceIndex = 0;
        uint32 eligibleToonMaterialCount = 0;
        uint64 outlinedPixelCount = 0;
        uint64 nonToonAffectedPixelCount = 0;
        bool resolutionAware = false;
        uint64 settingsHash = 0;
        bool fallbackUsed = false;

        /** Internal-only exact verifier state, copied from the renderer. */
        bool qualificationRequested = false;
        bool qualificationReady = false;
        uint32 renderWidth = 0;
        uint32 renderHeight = 0;
        uint64 materialTableContentHash = 0;
        std::string diagnostic;

        [[nodiscard]] bool IsExecutionReady() const noexcept
        {
            const bool presentedMainView =
                presentedFrameAligned && frameFeatureSequence != 0 &&
                frameFeatureSequence == receiptFrameSequence &&
                receiptFrameSequence == lastPresentedFrameSequence && mainView;
            return available && IsCurrentRenderExecutionReceiptSchema(
                   executionReceiptSchemaVersion) &&
                   executionReceiptStructurallyValid &&
                   executionReceiptAvailable && executionReceiptGraphComposed &&
                   executionReceiptExecutionSucceeded &&
                   executionReceiptPresented && executionReceiptSucceeded &&
                   presentedMainView && requested && pipelineReady && inputsReady &&
                   executed && depthInputReady && worldNormalInputReady &&
                   materialIdentityInputReady && materialTableInputReady &&
                   temporalOrderingValidated && eligibleToonMaterialCount != 0 &&
                   outlineSequenceIndex != 0 && toneMapSequenceIndex != 0 &&
                   outlineSequenceIndex < toneMapSequenceIndex &&
                   (taaSequenceIndex == 0 || taaSequenceIndex < outlineSequenceIndex) &&
                   settingsHash != 0 && materialTableContentHash != 0 &&
                   !fallbackUsed;
        }

        [[nodiscard]] bool IsQualificationReady() const noexcept
        {
            return IsExecutionReady() && qualificationRequested &&
                   qualificationReady && taaSequenceIndex != 0 &&
                   taaSequenceIndex < outlineSequenceIndex &&
                   outlineSequenceIndex < toneMapSequenceIndex &&
                   outlinedPixelCount != 0 && nonToonAffectedPixelCount == 0 &&
                   resolutionAware && renderWidth != 0 && renderHeight != 0 &&
                   diagnostic.empty();
        }
    };

    /**
     * @brief Presentation-bound proof that the translucent feature completed
     *        one weighted-blended OIT transaction.
     *
     * The projection deliberately contains only stable receipt facts. Sample
     * scenarios cannot infer it from quality policy, material authoring, or
     * graph scheduling: a presented, current renderer receipt must prove the
     * clear, at least one mesh/particle accumulation contributor, and the
     * composite in that exact order.
     */
    struct SampleWeightedBlendedOITExecutionDiagnostics
    {
        bool available = false;
        uint32 executionReceiptSchemaVersion = 0;
        bool executionReceiptStructurallyValid = false;
        bool executionReceiptAvailable = false;
        bool executionReceiptGraphComposed = false;
        bool executionReceiptExecutionSucceeded = false;
        bool executionReceiptPresented = false;
        bool executionReceiptSucceeded = false;
        uint64 frameFeatureSequence = 0;
        uint64 receiptFrameSequence = 0;
        uint64 lastPresentedFrameSequence = 0;
        bool presentedFrameAligned = false;
        bool mainView = false;

        bool featureFound = false;
        bool featureSelected = false;
        bool featureRequired = false;
        bool featureExecuted = false;
        bool featureFallbackUsed = false;
        bool allFeatureGraphPassesExecuted = false;
        uint32 featureGraphPassCount = 0;
        uint32 featureExecutedGraphPassCount = 0;
        uint32 clearGraphPassCount = 0;
        uint32 meshWeightedGraphPassCount = 0;
        uint32 particleWeightedGraphPassCount = 0;
        uint32 compositeGraphPassCount = 0;
        bool passOrderValid = false;
        std::string diagnostic;

        [[nodiscard]] bool HasQualifiedExecution() const noexcept
        {
            const bool presentedMainView =
                presentedFrameAligned && frameFeatureSequence != 0 &&
                frameFeatureSequence == receiptFrameSequence &&
                receiptFrameSequence == lastPresentedFrameSequence && mainView;
            const uint32 weightedContributorCount =
                meshWeightedGraphPassCount + particleWeightedGraphPassCount;
            return available &&
                   IsCurrentRenderExecutionReceiptSchema(
                       executionReceiptSchemaVersion) &&
                   executionReceiptStructurallyValid &&
                   executionReceiptAvailable && executionReceiptGraphComposed &&
                   executionReceiptExecutionSucceeded &&
                   executionReceiptPresented && executionReceiptSucceeded &&
                   presentedMainView && featureFound && featureSelected &&
                   featureRequired && featureExecuted && !featureFallbackUsed &&
                   featureGraphPassCount != 0 &&
                   featureExecutedGraphPassCount == featureGraphPassCount &&
                   allFeatureGraphPassesExecuted && clearGraphPassCount == 1 &&
                   weightedContributorCount != 0 && compositeGraphPassCount == 1 &&
                   passOrderValid && diagnostic.empty();
        }
    };

    struct SampleGeometryPageActivity
    {
        uint64 assetId = 0;
        uint64 sourceRevision = 0;
        uint64 streamGeneration = 0;
        uint64 epoch = 0;
        uint32 meshIndex = RVX_INVALID_INDEX;
        uint32 firstPage = RVX_INVALID_INDEX;
        uint32 pageCount = 0;
        uint32 waitTicks = 0;
        uint64 submitted = 0;
        uint64 published = 0;
        uint64 evicted = 0;
        uint32 inFlight = 0;
        uint32 residentPages = 0;
        uint32 meshSlot = 0;
        uint32 meshGeneration = 0;
        uint64 committedContentRevision = 0;
        uint32 enqueueRetries = 0;
    };

    struct SampleRenderDiagnostics
    {
        RenderWorkBudgetDiagnostics workBudget{};
        RenderWorkBudgetDiagnostics shutdownWorkBudget{};
        GPUSceneBudgetDiagnostics gpuSceneBudget{};
        bool diffuseGIRequested = false;
        bool virtualGeometryRequested = false;
        uint32 virtualGeometryBatchCount = 0;
        uint32 virtualGeometryCommandCount = 0;
        std::optional<VirtualGeometryEvidence> virtualGeometry;
        std::optional<VirtualGeometrySurfaces> geometrySurfaces;
        std::optional<SampleGeometryPageActivity> geometryPageActivity;
        std::string virtualGeometryDiagnostic;
        std::optional<RenderSceneGIStats> sceneGI;
        uint32 diffuseGIFailureMask = 0;
        bool diffuseGICompleted = false;
        uint64 diffuseGIFrameSequence = 0;
        uint32 diffuseGIRays = 0;
        uint32 diffuseGIInvalidSamples = 0;
        bool pointLightsEnabled = false;
        uint32 pointLightCount = 0;
        uint32 pointLightRays = 0;
        uint32 pointLightVisible = 0;
        uint32 pointLightTruncated = 0;
        uint32 litReflectionRays = 0;
        uint32 diffuseGIHits = 0;
        uint32 diffuseGITransmissionSegments = 0;
        uint64 diffuseGIHistoryFrameSequence = 0;
        bool diffuseGIHistorySampled = false;
        bool diffuseGIHistoryCommitted = false;
        uint64 diffuseGIEnvironmentHistoryFrameSequence = 0;
        bool diffuseGIEnvironmentHistorySampled = false;
        bool diffuseGIEnvironmentHistoryCommitted = false;
        std::optional<RenderPointBounceStats> pointBounce;
        SamplePresentedSSRTrace presentedSSRTrace{};
        bool available = false;
        bool renderAttempted = false;
        bool rendered = false;
        bool graphBuilt = false;
        bool graphCompiled = false;
        uint32 renderGraphTotalPasses = 0;
        uint32 visibleObjectCount = 0;
        uint32 renderSceneLightCount = 0;
        /** @brief Owner cumulative values frozen at one successful completion. */
        SampleRenderMutationEvidenceDiagnostics mutationEvidence{};
        bool renderSceneValuesAvailable = false;
        uint64 renderSceneFrameSequence = 0;
        uint64 renderSceneAppliedRevision = 0;
        uint64 renderSceneRequiredRevision = 0;
        uint32 renderSceneObjectCount = 0;
        uint32 renderSceneValueLightCount = 0;
        uint64 renderSceneLightStateHash = 0;
        bool engineRenderRuntimeAvailable = false;
        uint64 engineRequiredSceneFrameSequence = 0;
        uint64 engineRequiredSceneRevision = 0;
        uint64 temporalEpoch = 0;
        uint64 activeCameraIdentity = 0;
        uint64 activeCameraCutRevision = 0;
        uint64 temporalResetCount = 0;
        /**
         * @brief Host-level sequence observations.
         *
         * Zero is a valid value before an accepted frame has completed.  The
         * DiagnosticValue wrapper distinguishes that state from a missing
         * Engine/Render runtime observation.
         */
        DiagnosticValue<uint64> lastSubmittedFrameSequence =
            DiagnosticValue<uint64>::Unavailable(
                "Render runtime diagnostics are unavailable.");
        DiagnosticValue<uint64> lastPresentedFrameSequence =
            DiagnosticValue<uint64>::Unavailable(
                "Render runtime diagnostics are unavailable.");
        /** @brief Number of fully completed Engine update ticks. */
        DiagnosticValue<uint64> engineUpdateTickCount =
            DiagnosticValue<uint64>::Unavailable(
                "Engine update diagnostics are unavailable.");
        /** @brief Direct value projection of Render native-validation telemetry. */
        bool nativeValidationAvailable = false;
        bool nativeValidationEnabled = false;
        bool nativeValidationReadComplete = false;
        uint64 nativeValidationWarningCount = 0;
        uint64 nativeValidationErrorCount = 0;
        uint64 nativeValidationCorruptionCount = 0;
        uint32 requestedPostProcessEffectCount = 0;
        uint32 enabledPostProcessEffectCount = 0;
        uint32 unsupportedPostProcessSkippedCount = 0;
        uint32 postProcessGraphPassCount = 0;
        /** @brief Exact, main-view execution projection for post-process only. */
        SamplePostProcessExecutionDiagnostics postProcessActualExecution{};
        /** @brief Exact, main-view execution projection for GTAO only. */
        SampleAmbientOcclusionExecutionDiagnostics
            ambientOcclusionActualExecution{};
        /** Exact, presentation-bound Hi-Z SSR route evidence. */
        SampleHiZReflectionExecutionDiagnostics
            hizReflectionActualExecution{};
        /** Exact, main-view execution projection for ToonLit raster work. */
        SampleToonLightingExecutionDiagnostics toonLightingActualExecution{};
        /** Exact, main-view execution projection for HDR Toon outlines. */
        SampleToonOutlineExecutionDiagnostics toonOutlineActualExecution{};
        /** Exact, main-view execution projection for GFX17 CPU billboard VFX. */
        SampleParticleVfxExecutionDiagnostics particleVfxActualExecution{};
        /** Exact, main-view execution projection for GFX18 Gerstner water. */
        SampleWaterSurfaceExecutionDiagnostics waterSurfaceActualExecution{};
        /** Exact main-view receipt projection for GFX22 weighted-blended OIT. */
        SampleWeightedBlendedOITExecutionDiagnostics
            weightedBlendedOITActualExecution{};
        /** Renderer-owned GFX15 sorted-translucency receipt facts. */
        uint32 transparentAlphaBlendDrawCount = 0;
        uint32 transparentPremultipliedDrawCount = 0;
        uint32 transparentAdditiveDrawCount = 0;
        uint32 transparentThinTransmissionDrawCount = 0;
        bool transparentOpaqueSceneColorPyramidReady = false;
        bool transparentOpaqueSceneColorPyramidBuilt = false;
        bool transparentReactiveMaskAttachmentBound = false;
        bool transparentTemporalExecutionQualified = false;
        bool presentedRiverSurface = false;
        uint32 transparentReactiveMaskWriteDrawCount = 0;
        uint32 transparentPriorityBucketCount = 0;
        uint32 transparentFallbackCount = 0;
        /** Exact frame identity for the flat GFX15 renderer projection. */
        uint64 transparentFrameFeatureSequence = 0;
        uint64 transparentReceiptFrameSequence = 0;
        uint64 transparentLastPresentedFrameSequence = 0;
        bool transparentPresentedFrameAligned = false;
        bool clusteredLightingInitialized = false;
        uint32 clusteredLightingActiveClusters = 0;
        bool textureIBLEnabled = false;
        bool directionalShadowAvailable = false;
        bool directionalShadowRequested = false;
        bool directionalShadowSupported = false;
        bool directionalShadowOutputReady = false;
        bool directionalShadowSamplingEnabled = false;
        uint32 directionalShadowRequestedCascadeCount = 0;
        uint32 directionalShadowProducedCascadeCount = 0;
        uint32 directionalShadowResolvedCascadeCount = 0;
        uint32 directionalShadowMapSize = 0;
        uint32 directionalShadowCasterCount = 0;
        uint32 directionalShadowDrawCount = 0;
        std::string directionalShadowReason;
        bool localLightingAvailable = false;
        uint32 pointLightRequestedCount = 0;
        uint32 pointLightAdmittedCount = 0;
        uint32 pointLightCapacity = 0;
        uint32 pointLightOverflowCount = 0;
        uint32 spotLightRequestedCount = 0;
        uint32 spotLightAdmittedCount = 0;
        uint32 spotLightCapacity = 0;
        uint32 spotLightOverflowCount = 0;
        uint32 pointShadowRequestedCount = 0;
        bool pointShadowSupported = false;
        std::string pointShadowReason;
        uint32 spotShadowRequestedCount = 0;
        bool spotShadowSupported = false;
        std::string spotShadowReason;
        uint32 localShadowRequestCount = 0;
        uint32 localShadowCasterDrawCount = 0;
        bool localShadowAtlasReady = false;
        std::string localShadowFallbackReason;
        bool hzbRequested = false;
        bool hzbSupported = false;
        bool hzbEnabled = false;
        std::string hzbReason;
        bool transparentAvailable = false;
        bool transparentOrderValid = false;
        uint64 transparentOrderHash = 0;
        uint32 transparentRejectedNonFiniteDepthCount = 0;
        uint32 transparentCandidateDrawItemCount = 0;
        uint32 transparentPreparedDrawItemCount = 0;
        uint32 transparentExecutedPacketCount = 0;
        uint32 transparentExecutedDrawCount = 0;
        uint32 transparentSkippedMaterialBindingCount = 0;
        uint32 transparentSkippedResourceCount = 0;
        uint32 transparentSkippedExecutionDrawCount = 0;
        uint32 transparentMaterialBindingCount = 0;
        uint32 transparentMaterialFallbackBindingCount = 0;
        uint32 transparentMaterialTextureFlags = 0;
        uint32 transparentMaterialFallbackTextureFlags = 0;
        bool transparentNoWork = false;
        bool transparentPreflightFailed = false;
        bool transparentExecutionFailed = false;
        bool materialReady = false;
        bool materialUsedFallback = false;
        bool materialConstantsUpdated = false;
        bool materialDescriptorSetAvailable = false;
        uint32 materialTextureFlags = 0;
        bool presentedMaterialBindingsAvailable = false;
        bool presentedMaterialBindingsOverflow = false;
        std::vector<SamplePresentedMaterialBindingReceipt>
            presentedMaterialBindings{};
        bool presentedSkinningPalettesAvailable = false;
        bool presentedSkinningPalettesOverflow = false;
        std::vector<SamplePresentedSkinningPaletteReceipt>
            presentedSkinningPalettes{};
        /** Live queue telemetry; never used to invalidate a presented frame. */
        uint32 renderPendingUploadCount = 0;
        uint32 renderRetirementEntryCount = 0;
        bool opaqueExecutionCompleted = false;
        bool opaqueExecutedDrawCountAvailable = false;
        uint32 opaqueExecutedDrawCount = 0;
        std::string instancingRequestedMode;
        bool opaqueInstancingPlanAvailable = false;
        bool opaqueInstancingPreflightSucceeded = false;
        uint32 opaqueInstancingPlannedPacketCount = 0;
        uint32 opaqueInstancingPlannedDrawCount = 0;
        uint32 opaqueInstancingPlannedInstanceCount = 0;
        uint32 opaqueInstancingPlannedBatchCount = 0;
        uint32 opaqueInstancingExecutedPacketCount = 0;
        uint32 opaqueInstancingSubmittedDrawCount = 0;
        uint32 opaqueInstancingSubmittedInstanceCount = 0;
        uint32 opaqueInstancingBatchCount = 0;
        uint32 opaqueInstancingFallbackBatchCount = 0;
        bool opaqueMaterialBindingsAvailable = false;
        uint32 opaqueMaterialBindingCount = 0;
        uint32 opaqueMaterialFallbackBindingCount = 0;
        uint32 opaqueMaterialTextureFlags = 0;
        uint32 opaqueMaterialFallbackTextureFlags = 0;
        bool gpuDrivenPolicyDecisionAvailable = false;
        std::string gpuDrivenRequestedMode;
        std::string gpuDrivenPolicyReason;
        std::string gpuDrivenQualification;
        bool gpuDrivenBackendQualified = false;
        bool gpuDrivenCapabilitiesReady = false;
        bool gpuDrivenPipelineReady = false;
        bool gpuDrivenEnabled = false;
        bool gpuDrivenGraphPassAdded = false;
        bool gpuDrivenGraphPassRecorded = false;
        bool gpuDrivenExecutionRecorded = false;
        uint64 gpuDrivenInstanceUploadBytes = 0;
        uint64 gpuDrivenCandidateUploadBytes = 0;
        uint64 gpuDrivenActiveRowUploadBytes = 0;
        uint32 gpuDrivenActiveRowCount = 0;
        uint32 gpuDrivenActiveRowHighWatermark = 0;
        uint32 gpuDrivenInstancePatchedRowCount = 0;
        uint32 gpuDrivenCandidatePatchedRowCount = 0;
        uint32 gpuDrivenActiveRowPatchedRowCount = 0;
        uint64 gpuDrivenInstanceFullMaterializationCount = 0;
        uint64 gpuDrivenCandidateFullMaterializationCount = 0;
        uint64 gpuDrivenActiveRowFullMaterializationCount = 0;
        uint64 gpuDrivenContinuityFullMaterializationCount = 0;
        uint64 gpuDrivenCapacityFullMaterializationCount = 0;
        uint64 directRasterInstanceUploadBytes = 0;
        uint64 directRasterInstanceIndexUploadBytes = 0;
        SampleRenderUploadWorkDiagnostics gpuDrivenCanonicalInstanceUploadWork{};
        SampleRenderUploadWorkDiagnostics gpuDrivenCanonicalCandidateUploadWork{};
        SampleRenderUploadWorkDiagnostics gpuDrivenCanonicalActiveRowUploadWork{};
        SampleRenderUploadWorkDiagnostics directRasterInstanceUploadWork{};
        SampleRenderUploadWorkDiagnostics directRasterIndexUploadWork{};
        uint32 directRasterInstancePatchedRowCount = 0;
        uint32 directRasterIndexPatchedRowCount = 0;
        uint32 directRasterActiveInstanceCount = 0;
        uint32 directRasterActiveInstanceCapacity = 0;
        uint32 directRasterInstanceFullMaterializationCount = 0;
        uint32 directRasterIndexFullMaterializationCount = 0;
        bool extractionAvailable = false;
        uint32 extractionFullScanCount = 0;
        uint32 extractionChangeFeedChangeCount = 0;
        uint32 extractionActorRebuildCount = 0;
        uint32 extractionProxyVisitCount = 0;
        uint32 extractionComponentVisitCount = 0;
        uint32 extractionFeatureProviderVisitCount = 0;
        bool extractionContinuityLost = false;
        /** @brief Engine producer/transport observation is available. */
        bool acceptedExtractionDiagnosticsAvailable = false;
        /** @brief Accepted producer/transport publication provenance. */
        uint64 acceptedExtractionPublicationCount = 0;
        uint64 acceptedExtractionLastSourceFrameSequence = 0;
        uint64 acceptedExtractionLastSceneRevision = 0;
        /** @brief Monotonic work totals from accepted extraction publications. */
        uint64 acceptedExtractionCumulativeFullScanCount = 0;
        uint64 acceptedExtractionCumulativeChangeFeedChangeCount = 0;
        uint64 acceptedExtractionCumulativeActorRebuildCount = 0;
        uint64 acceptedExtractionCumulativeProxyVisitCount = 0;
        uint64 acceptedExtractionCumulativeComponentVisitCount = 0;
        uint64 acceptedExtractionCumulativeFeatureProviderVisitCount = 0;
        uint64 acceptedExtractionContinuityLossCount = 0;
        uint32 gpuDrivenGraphInputDrawItemCount = 0;
        uint32 gpuDrivenVisibilityCandidateCount = 0;
        uint32 gpuDrivenVisibleCullableDrawItemCount = 0;
        uint32 gpuDrivenCpuReferenceVisibleCount = 0;
        uint32 gpuDrivenCpuReferenceCulledCount = 0;
        bool gpuDrivenOpaqueIndirectRequested = false;
        bool gpuDrivenOpaqueIndirectEligible = false;
        bool gpuDrivenOpaqueIndirectSubmitted = false;
        uint32 gpuDrivenOpaqueDirectDrawCount = 0;
        /** Ordered recorded object/submesh pairs, including paged sources once. */
        uint64 recordedOpaqueSourceOrderHash = 0;
        /** Recorded non-instanced source packets with both cooked order hints. */
        uint32 recordedCookedOrderPackets = 0;
        uint32 gpuDrivenOpaqueIndirectBatchCount = 0;
        uint32 gpuDrivenOpaqueSubmittedSourcePacketCount = 0;
        uint32 gpuDrivenOpaqueIndirectDrawUpperBound = 0;
        std::string gpuDrivenOpaqueFallbackReason;
        SampleRasterTranscript directOpaqueRasterTranscript{};
        SampleDirectRasterReadbackQualification
            directOpaqueRasterReadbackQualification{};
        SampleGPUSceneCullingQualification gpuSceneDepthQualification{};
        SampleGPUSceneCullingQualification gpuSceneOpaqueQualification{};
        /** Exact final frame selected for the one-shot qualification capture. */
        uint64 gpuSceneQualificationTargetFrameSequence = 0;
        uint64 gpuSceneQualificationTargetPublishedSequence = 0;
        uint64 gpuSceneQualificationTargetSubmittedSequence = 0;
        uint64 gpuSceneQualificationTargetPresentedSequence = 0;
        /** Exact final source frame selected for Direct Opaque readback. */
        uint64 directOpaqueRasterReadbackQualificationTargetFrameSequence = 0;
        uint64 directOpaqueRasterReadbackQualificationTargetPublishedSequence = 0;
        uint64 directOpaqueRasterReadbackQualificationTargetSubmittedSequence = 0;
        uint64 directOpaqueRasterReadbackQualificationTargetPresentedSequence = 0;
        bool sceneWorkAvailable = false;
        uint64 sceneFullRebuildCount = 0;
        uint64 sceneIncrementalUpdateCount = 0;
        uint64 sceneStaticReuseCount = 0;
        uint64 sceneAppliedRevision = 0;
        uint32 sceneLastRebuiltObjectCount = 0;
        uint32 sceneLastRemovedObjectCount = 0;
        uint64 drawPacketResolveCount = 0;
        uint64 drawPacketHitCount = 0;
        uint64 drawPacketMissCount = 0;
        uint64 drawPacketDynamicBypassCount = 0;
        uint64 drawPacketBuildCount = 0;
        uint64 drawPacketEntryCreationCount = 0;
        uint64 drawPacketInvalidationCount = 0;
        uint64 drawPacketObjectRevisionInvalidationCount = 0;
        uint64 drawPacketClearCount = 0;
        uint64 drawPacketEntryCount = 0;
        bool gpuSceneAvailable = false;
        bool gpuScenePublicationAttempted = false;
        bool gpuScenePublicationPublished = false;
        bool gpuScenePublicationFailed = false;
        bool gpuScenePublicationComplete = false;
        uint32 gpuSceneAttemptedObjectCount = 0;
        uint32 gpuScenePublishedObjectCount = 0;
        uint32 gpuSceneAddCount = 0;
        uint32 gpuSceneUpdateCount = 0;
        uint32 gpuSceneRemoveCount = 0;
        uint32 gpuSceneNoOpCount = 0;
        uint64 gpuSceneCommittedVersion = 0;
        uint64 gpuSceneResidentVersion = 0;
        uint64 gpuSceneCpuPayloadBytes = 0;
        uint64 gpuSceneCpuReservedBytes = 0;
        uint64 gpuSceneAllocationBytes = 0;
        uint64 gpuSceneFrameUploadBytes = 0;
        uint64 gpuSceneCumulativeUploadBytes = 0;
        uint32 gpuSceneFrameUploadRangeCount = 0;
        uint32 gpuSceneCurrentBufferSetCount = 0;
        uint32 gpuScenePendingBufferSetCount = 0;
        uint32 gpuSceneInFlightBufferSetCount = 0;
        bool gpuSceneFullUpload = false;
        SampleRenderUploadWorkDiagnostics gpuSceneUploadWork{};
        std::array<SampleRenderUploadWorkDiagnostics,
                   GPU_SCENE_DIAGNOSTICS_TABLE_COUNT>
            gpuSceneTableUploadWork{};
        bool renderPolicyPlanAvailable = false;
        bool renderPolicyReportAvailable = false;
        /** @brief Policy request receipt for the rendered frame. */
        bool renderPolicyRequestAvailable = false;
        uint64 renderPolicyRequestFrameSequence = 0;
        uint64 renderPolicyPlanFrameSequence = 0;
        uint64 renderPolicyReportFrameSequence = 0;
        /** @brief Last completed presentation observed by the Engine runtime. */
        uint64 completedPresentedFrameSequence = 0;
        std::string renderPolicyRequestedMode;
        std::string renderPolicyExecutionStatus;
        std::string renderPolicySelectedTier;
        std::string renderPolicyExecutedTier;
        std::string renderPolicyTierFallbackReason;
        bool localIrradianceRequested = false;
        bool localIrradianceReady = false;
        uint64 localIrradianceExecutedFrame = 0;
        uint64 localIrradiancePresentedFrame = 0;
        DeferredDirectInstancingDiagnostics deferredInstancing{};
        uint32 vegetationVelocityDraws = 0;
    };

    /** @brief One resolved asset and its provenance in a sample report. */
    struct SampleReportAsset
    {
        std::string role;
        std::string id;
        std::filesystem::path path;
        std::string kind;
        std::filesystem::path catalogPath;
        std::filesystem::path assetRoot;
        std::string licenseSpdx;
        std::filesystem::path licenseFile;
        std::string sourceName;
        std::string sourceUri;
        std::string author;
        std::string attribution;
        bool redistributable = false;
        bool loaded = false;
        /** Legacy v11 alias for the verified package identity. */
        AssetContentId sourceContentId;
        /** Canonical package identity declared by catalog v4. */
        AssetContentId packageContentId;
        /** Catalog expectation and owner-thread observed receipt are distinct. */
        Resource::ResourceContentIdentity expectedContentIdentity;
        Resource::ResourceContentIdentity observedContentIdentity;
        Resource::ResourceContentVerificationStatus verificationStatus =
            Resource::ResourceContentVerificationStatus::NotRequested;
        bool verified = false;
        bool cookedAdmissionRequired = false;
        bool cookedAdmissionAccepted = false;
        /** True when the catalog admitted only the staged cooked package. */
        bool cookPackageOnly = false;
        /**
         * @brief Runtime domain observed from the exact loader receipt.
         *
         * Values use RuntimeResourcePolicy spelling (for example
         * CookedArtifact); ResourceContentIdentity fields retain their
         * lower-case identity-domain spelling.
         */
        std::string actualLoadDomain = "Unknown";
        std::string cookedAdmissionCode;
        std::string cookedAdmissionDetail;
        std::filesystem::path cookManifestPath;
        std::filesystem::path cookedRoot;
        Resource::ResourceContentIdentity declaredCookSourceContentIdentity;
        Resource::ResourceContentIdentity declaredCookedContentIdentity;
        Resource::ResourceContentIdentity declaredCookManifestContentIdentity;
        Resource::ResourceContentIdentity observedCookSourceContentIdentity;
        Resource::ResourceContentIdentity observedCookedContentIdentity;
        Resource::ResourceContentIdentity observedCookManifestContentIdentity;
        std::string cookSettingsHash;
        std::string cookRecipeHash;
        std::string cookToolName;
        std::string cookToolVersion;
    };

    /** @brief Bounded sample readiness state recorded by the shared host. */
    struct SampleReportReadiness
    {
        bool waitRequested = false;
        bool ready = true;
        uint32 minimumFrames = 0;
        uint32 maximumFrames = 0;
        uint32 timeoutMs = 0;
        std::string reason;
    };

    /**
     * @brief Compact outcome of an optional framework-assessment sidecar report.
     *
     * The complete assessment remains in RVX.FrameworkAssessmentReport.  This
     * value-only summary deliberately keeps SampleCLI independent from the
     * assessment implementation while allowing report consumers to discover
     * the result and its artifact without opening a second file first.
     */
    struct SampleAssessmentSummary
    {
        bool enabled = false;
        std::filesystem::path reportPath;
        std::string blockGrade = "not-run";
        uint32 findingCount = 0;
        uint32 advisoryCount = 0;
        uint32 blockingCount = 0;
        uint64 droppedEventCount = 0;
        bool pass = true;
    };

    /** @brief One completed, scenario-specific action receipt. */
    struct SampleReportScenarioAction
    {
        std::string name;
        uint64 targetSceneRevision = 0;
        uint64 completedPresentationSequence = 0;
        uint64 appliedSceneRevision = 0;
        bool passed = false;
    };

    /** @brief One scenario invariant and the evidence supporting its result. */
    struct SampleReportScenarioInvariant
    {
        std::string name;
        bool passed = false;
        std::string evidence;
    };

    /** @brief One named, scalar scenario metric. */
    struct SampleReportScenarioMetric
    {
        std::string name;
        uint64 value = 0;
    };

    /** @brief Schema-v12 scenario contract receipts emitted by a sample. */
    struct SampleReportScenario
    {
        /** Zero denotes a report-only producer without a scenario contract. */
        uint32 contractRevision = 0;
        std::string phase = "not-applicable";
        std::vector<SampleReportScenarioAction> actions;
        std::vector<SampleReportScenarioInvariant> invariants;
        std::vector<SampleReportScenarioMetric> metrics;
    };

    /** @brief Exact runtime composition selected for this Sample execution. */
    struct SampleRuntimeCompositionEvidence
    {
        bool runtimeOnlyComposition = false;
        bool cookedShaderProvider = false;
        bool sourceShaderFallbackEnabled = true;
        bool cookedResourcePolicy = false;
        std::filesystem::path cookedShaderRoot;
        std::filesystem::path cookedResourceRoot;
        std::string shaderProgramProvider = "Development";
        std::string diagnostic;

        [[nodiscard]] bool HasCookedOnlyShaderProvider() const noexcept
        {
            return runtimeOnlyComposition && cookedShaderProvider &&
                   !sourceShaderFallbackEnabled && cookedResourcePolicy &&
                   !cookedShaderRoot.empty() && !cookedResourceRoot.empty() &&
                   shaderProgramProvider == "CookedShaderArtifactV2" &&
                   diagnostic.empty();
        }
    };

    /**
     * @brief Completion-qualified evidence for one Sample visual contract.
     *
     * Fixed time remains an exact integer rational. An absent observed
     * pipeline is serialized as "unavailable" and cannot satisfy report
     * validation. Schema v21 additionally binds this contract to the exact
     * presentation-qualified renderer execution receipt.
     */
    struct SampleVisualContractReceipt
    {
        std::string manifestSchema = "RVX.SampleManifest";
        uint32 manifestSchemaVersion = 0;
        std::string manifestContentSha256;
        uint32 visualContractVersion = 0;
        SampleDomain domain = SampleDomain::Rendering;
        SampleIntent intent = SampleIntent::Demonstration;
        SamplePipelineRecipe requestedPipeline =
            SamplePipelineRecipe::Minimal;
        std::optional<SamplePipelineRecipe> observedPipeline;
        SampleQualityTier quality = SampleQualityTier::Default;
        std::string cameraBookmarkId;
        uint32 fixedTimeNumerator = 0;
        uint32 fixedTimeDenominator = 0;
        uint32 deterministicSeed = 0;
        uint32 captureTick = 0;
        uint64 captureCarryingFrameSequence = 0;
        /** @brief Independently observed capture identity for receipt binding. */
        uint64 captureSceneRuntimeId = 0;
        uint64 captureCameraEntityPacked = 0;
        uint64 captureSceneRevision = 0;
        uint64 captureSurfaceGeneration = 0;
        uint64 captureConfigurationRevision = 0;
        bool deterministicQualification = false;
        std::optional<RenderExecutionReceipt> renderExecutionReceipt;
        bool satisfied = false;
    };

    /** @brief Optional raw ToneMapping input/final-output pixel receipt. */
    struct SamplePixelProbeReport
    {
        bool complete = false;
        uint32 resultCode = 0;
        uint64 requestId = 0;
        uint64 frameSequence = 0;
        uint64 requiredSceneRevision = 0;
        uint64 runtimeSurfaceGeneration = 0;
        uint32 x = 0;
        uint32 y = 0;
        std::array<uint16, 4> preToneRGBA16FloatBits{};
        std::array<uint8, 4> finalBGRA8Bits{};
        std::string message;
    };

    /** @brief Pure-value ECS runtime evidence captured by SampleRunner. */
    struct SampleEcsRuntimeDiagnostics
    {
        bool available = false;
        uint64 sceneRuntimeId = 0;
        uint64 sceneFrameSequence = 0;
        uint64 sceneFixedStepSequence = 0;
        uint64 sceneSnapshotRevision = 0;
        uint32 entityCount = 0;
        uint32 pendingDestroyEntityCount = 0;
        uint32 cleanupRequiredEntityCount = 0;
        uint32 retiringEntityCount = 0;
        uint32 recyclableEntityCount = 0;
        uint32 spatialEntryCount = 0;
        uint64 nextStructuralJournalSequence = 0;
        uint64 nextCleanupJournalSequence = 0;
        uint64 cleanupJournalContinuityLossCount = 0;
        uint32 queuedCommandBufferCount = 0;
        uint64 appliedCommandBufferCount = 0;
        uint64 rejectedCommandBufferCount = 0;
        uint64 localTransformWriteVersion = 0;
        uint64 renderWorldTransformWriteVersion = 0;
        uint32 physicsBodySideTableEntryCount = 0;
        uint32 animationBindingSideTableEntryCount = 0;
        uint32 resourceAnimationPlaybackSideTableEntryCount = 0;
        uint32 audioPlaybackSideTableEntryCount = 0;
        uint32 scriptInstanceSideTableEntryCount = 0;
        uint32 particleFeatureSnapshotCount = 0;
        uint32 waterFeatureSnapshotCount = 0;
        uint32 terrainFeatureSnapshotCount = 0;
        uint32 trackedModelRequestCount = 0;
        uint32 trackedEnvironmentRequestCount = 0;
        uint32 trackedAnimationRequestCount = 0;
        /** @brief Must remain zero; no compatibility scene path exists. */
        uint64 legacyFallbackCount = 0;
    };

    struct SampleReport
    {
        std::string schemaId = "RVX.SampleReport";
        uint32 schemaVersion = RVX_SAMPLE_REPORT_SCHEMA_VERSION;
        /** Opaque required-suite identity; empty outside validation runners. */
        std::string validationRunId;
        std::string sampleName;
        std::string category = "sample";
        SampleShowcaseProfile showcaseProfile = SampleShowcaseProfile::Legacy;
        bool showcaseTour = false;
        RHIBackendType requestedBackend = RHIBackendType::Auto;
        RHIBackendType backend = RHIBackendType::Auto;
        uint32 frameCount = 0;
        uint64 submittedFrameSequence = 0;
        uint64 presentedFrameSequence = 0;
        uint32 width = 0;
        uint32 height = 0;
        std::string quality = "default";
        /** Compatibility alias; always identical to requestedRenderPath. */
        std::string renderPath = "auto";
        /** Path configured by the Sample host before the scene is created. */
        std::string requestedRenderPath = "auto";
        /** Completion-qualified path executed by the reported presented frame. */
        std::string actualRenderPath = "unavailable";
        /** Live PhysicsWorld backend receipt, or unavailable without a subsystem. */
        std::string requestedPhysicsBackend = "unavailable";
        std::string actualPhysicsBackend = "unavailable";
        bool physicsBackendFallbackActive = false;
        bool physicsDiagnosticsAvailable = false;
        bool diagnostics = false;
        std::filesystem::path screenshotPath;
        std::string assetId;
        std::filesystem::path assetPath;
        std::string assetKind;
        std::filesystem::path catalogPath;
        std::filesystem::path assetRoot;
        std::string assetLicenseSpdx;
        std::filesystem::path assetLicenseFile;
        std::string assetSourceName;
        std::string assetSourceUri;
        std::string assetAuthor;
        std::string assetAttribution;
        bool assetRedistributable = false;
        bool assetLoaded = false;
        std::vector<SampleReportAsset> assets;
        SampleReportReadiness readiness;
        SampleRuntimeCompositionEvidence runtimeComposition;
        SampleAssessmentSummary assessment;
        SampleReportScenario scenario;
        std::optional<SampleVisualContractReceipt> visualContractReceipt;
        std::vector<std::string> enabledFeatures;
        std::vector<std::string> unsupportedFeatures;
        std::vector<std::string> fallbackReasons;
        std::vector<std::string> resourceDiagnostics;
        SampleEcsRuntimeDiagnostics ecsDiagnostics;
        SampleRenderDiagnostics renderDiagnostics;
        std::optional<SamplePixelProbeReport> pixelProbe;
        bool pass = false;
        bool includeRoomGISsrDiagnostics = false;
        std::optional<std::string> sceneGIRequest;
        uint32 sceneGISamples = 1;
        uint32 sceneGISamplingFlags = 0;
        RenderSceneGISurfaceMode sceneGISurfaceMode = RenderSceneGISurfaceMode::Disabled;
        RenderSceneGIRadianceMode sceneGIRadianceMode = RenderSceneGIRadianceMode::Disabled;
        RenderSceneGIAdaptiveMode sceneGIAdaptiveMode = RenderSceneGIAdaptiveMode::Disabled;
        /** Last measured Scene GI frame only. Benchmarks do not have a visual contract receipt. */
        std::optional<RenderExecutionReceipt> sceneGIExecutionReceipt;
        std::optional<SampleRoomPointBounce> roomPointBounce;
        bool roomGlobalIBL = false;
    };

    struct SampleAppDesc
    {
        std::string sampleName;
        std::string category = "sample";
        std::vector<std::string> enabledFeatures;
        std::vector<std::string> unsupportedFeatures;
        std::vector<std::string> fallbackReasons;
        std::vector<std::string> resourceDiagnostics;
        SampleRenderDiagnostics renderDiagnostics;
        bool supportsScreenshot = false;
        bool supportsQualityProfiles = false;
    };

    struct SampleRunContext
    {
        SampleCLIOptions options;
        RHIBackendType resolvedBackend = RHIBackendType::Auto;
        uint32 frameCount = 0;
    };

    bool ParseSampleBackend(const std::string& text, RHIBackendType& outBackend);
    const char* GetSampleBackendName(RHIBackendType backend);

    bool ParseSampleCLI(int argc,
                        const char* const* argv,
                        SampleCLIOptions& options,
                        std::string* outError = nullptr);

    void PrintSampleCLIUsage(std::ostream& stream, const char* executableName);

    /**
     * @brief Write the canonical JSON representation of one renderer receipt.
     *
     * Sample reports use this human-readable projection. Qualification digest
     * binding uses RenderExecutionReceiptDigest so it can be computed inside
     * the Render completion owner without a Samples dependency.
     */
    void WriteRenderExecutionReceiptJson(
        std::ostream& stream,
        const RenderExecutionReceipt& receipt);

    /** @brief Return the deterministic, locale-independent receipt JSON bytes. */
    [[nodiscard]] std::string SerializeRenderExecutionReceiptJson(
        const RenderExecutionReceipt& receipt);

    /** @brief SHA-256 from Render's full canonical receipt representation. */
    [[nodiscard]] std::string ComputeRenderExecutionReceiptSha256(
        const RenderExecutionReceipt& receipt);

    /** The fixed-room control must present texture IBL without a local or ray-traced contribution. */
    [[nodiscard]] bool HasSamplePresentedRoomGlobalIBL(
        const SampleRenderDiagnostics& diagnostics, uint64 frameSequence) noexcept;

    void WriteSampleReportJson(std::ostream& stream, const SampleReport& report);
    bool WriteSampleReportJson(const SampleReport& report,
                               const std::filesystem::path& path,
                               std::string* outError = nullptr);

    /** @brief Required GPU culling lanes must all reach post-fence comparison. */
    [[nodiscard]] bool HasRequiredGPUCullingQualificationComparison(
        const SampleRenderDiagnostics& diagnostics) noexcept;
    /** @brief Required GPU culling lanes must all match both evidence layers. */
    [[nodiscard]] bool HasRequiredGPUCullingQualificationMatch(
        const SampleRenderDiagnostics& diagnostics) noexcept;

    /**
     * @brief Project renderer-owned GFX14 evidence into the public Sample ABI.
     *
     * These functions fail closed for a non-presented or non-schema-v11
     * receipt.  Sample scenarios must not manufacture the corresponding
     * values from settings, assets, or image output.
     */
    [[nodiscard]] SampleToonLightingExecutionDiagnostics
        ProjectSampleToonLightingExecutionDiagnostics(
            const RenderDiagnosticsSnapshot& renderDiagnostics);
    [[nodiscard]] SampleToonOutlineExecutionDiagnostics
        ProjectSampleToonOutlineExecutionDiagnostics(
            const RenderDiagnosticsSnapshot& renderDiagnostics);
    [[nodiscard]] SampleParticleVfxExecutionDiagnostics
        ProjectSampleParticleVfxExecutionDiagnostics(
            const RenderDiagnosticsSnapshot& renderDiagnostics);
    [[nodiscard]] SampleWaterSurfaceExecutionDiagnostics
        ProjectSampleWaterSurfaceExecutionDiagnostics(
            const RenderDiagnosticsSnapshot& renderDiagnostics);

    /** Terminal state of the exact presented Toon-outline qualification target. */
    enum class SampleToonOutlineQualificationTargetState : uint8
    {
        Unrelated = 0,
        Pending,
        Ready,
        Failed,
    };

    /** Fail-closed target evaluation used by the host completion-only pump. */
    struct SampleToonOutlineQualificationTargetEvaluation
    {
        SampleToonOutlineQualificationTargetState state =
            SampleToonOutlineQualificationTargetState::Unrelated;
        std::string diagnostic;

        [[nodiscard]] bool IsReady() const noexcept
        {
            return state ==
                SampleToonOutlineQualificationTargetState::Ready;
        }

        [[nodiscard]] bool IsFailed() const noexcept
        {
            return state ==
                SampleToonOutlineQualificationTargetState::Failed;
        }
    };

    /**
     * @brief Evaluate only the exact frame/view receipt selected for capture.
     *
     * A matching receipt with a terminal renderer diagnostic, completed but
     * semantically invalid pixel evidence, or a missing requested probe is a
     * failure.  Only an exact matching receipt without terminal evidence may
     * remain pending.
     */
    [[nodiscard]] SampleToonOutlineQualificationTargetEvaluation
        EvaluateSampleToonOutlineQualificationTarget(
            const RenderDiagnosticsSnapshot& renderDiagnostics,
            uint64 targetFrameSequence);

    SampleReport BuildSampleReport(const SampleAppDesc& desc, const SampleRunContext& context);
    int RunReportOnlySample(int argc, char* argv[], const SampleAppDesc& desc);
} // namespace RVX
