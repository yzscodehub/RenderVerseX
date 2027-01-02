/**
 * @file SampleRenderQualityDiagnostics.cpp
 * @brief Renderer-backed predicates for the RenderQualityLab sample contract.
 */

#include "Samples/SampleRenderQualityDiagnostics.h"

#include "Samples/SampleCLI.h"
#include "Samples/SampleParticleVfxDiagnostics.h"
#include "Samples/SampleWaterSurfaceDiagnostics.h"

#include <algorithm>
#include <cmath>

namespace RVX
{
    bool HasSamplePointLightGIEvidence(const SampleRenderDiagnostics& d, uint32 expectedLights) noexcept
    {
        if (!d.pointLightsEnabled || d.pointLightCount != expectedLights || expectedLights > 2 ||
            d.pointLightTruncated != 0 || d.pointLightVisible > d.pointLightRays ||
            d.pointLightRays > d.diffuseGIRays)
            return false;
        return expectedLights == 0 ? d.pointLightRays == 0 : d.pointLightVisible > 0;
    }

    SampleDiffuseGIEvidence ProjectSampleDiffuseGIEvidence(const SampleRenderDiagnostics& diagnostics) noexcept
    {
        return {diagnostics.diffuseGIRequested,diagnostics.diffuseGICompleted,
            diagnostics.diffuseGIFrameSequence,diagnostics.diffuseGIRays,diagnostics.diffuseGIInvalidSamples,
            diagnostics.litReflectionRays};
    }

    bool HasSamplePointBounceCaptureEvidence(const SampleRenderDiagnostics& d,
                                             const SampleRoomPointBounce& request,
                                             uint64 targetFrame) noexcept
    {
        const auto& post = d.postProcessActualExecution;
        if (!targetFrame || d.lastPresentedFrameSequence.GetValue().value_or(0) != targetFrame ||
            !post.presentedFrameAligned || !post.mainView || post.receiptFrameSequence != targetFrame ||
            !post.exposureProbeRequested || !post.exposureProbeReady || !post.exposureExecuted ||
            post.exposureMode != RenderExposureMode::ManualEV100 ||
            post.targetEV100 != 1.0f || post.adaptedEV100 != 1.0f ||
            !d.diffuseGIRequested || !d.diffuseGICompleted || d.diffuseGIFrameSequence != targetFrame ||
            !d.diffuseGIHistorySampled || !d.diffuseGIHistoryCommitted ||
            d.diffuseGIHistoryFrameSequence != targetFrame || !d.diffuseGIRays || !d.diffuseGIHits ||
            d.diffuseGIInvalidSamples || d.litReflectionRays || d.presentedSSRTrace.executed ||
            !d.localLightingAvailable || d.renderSceneLightCount != 1 || d.renderSceneValueLightCount != 1 ||
            d.pointLightRequestedCount != 1 || d.pointLightAdmittedCount != 1 || d.pointLightOverflowCount ||
            d.spotLightRequestedCount || d.spotLightAdmittedCount || !d.pointBounce)
            return false;

        const auto& p = *d.pointBounce;
        // A cone trace adds a first hit outside the original GI path. Only
        // hits that cannot come from those extra traces need a GI hit.
        // The fixed ceiling receiver sees the full lamp sphere in its normal-facing hemisphere.
        if (p.sampleLightCone != request.sampleLightCone || p.globalReceiverPixels < p.receiverPixels ||
            p.globalReceiverPixels > 2560u * 1440u || uint64(p.globalReceiverPixels) * 4 > d.diffuseGIRays ||
            (p.sampleLightCone ? p.coneRays != p.primaryRays : (p.globalConeRays || p.globalZeroSamples)) ||
            p.globalConeRays < p.coneRays || p.globalReusedRays < p.reusedRays ||
            p.globalZeroSamples < p.zeroSamples || p.globalDiffuseFirstHits < p.diffuseFirstHits ||
            p.globalVisibilityRays < p.visibilityRays || p.globalBlockedRays < p.blockedRays ||
            p.globalUnsupportedRays < p.unsupportedRays || p.litSurfacePixels < p.receiverLitPixels)
            return false;

        const auto validCounts = [](uint64 pixels, uint64 cone, uint64 reused, uint64 zero,
                                    uint64 hits, uint64 visibility, uint64 blocked, uint64 unsupported,
                                    uint64 lit)
        {
            return reused % 4 == 0 && cone + reused + zero == pixels * 4 && hits <= cone + reused &&
                   visibility <= hits && lit <= pixels && lit + blocked + unsupported <= visibility;
        };
        // Validate the disjoint complement too: globally valid totals can hide
        // an impossible number of hits or blocked paths outside the receiver.
        const uint32 otherCone = p.globalConeRays - p.coneRays;
        const uint32 otherHits = p.globalDiffuseFirstHits - p.diffuseFirstHits;
        if (!validCounts(p.receiverPixels, p.coneRays, p.reusedRays, p.zeroSamples, p.diffuseFirstHits,
                         p.visibilityRays, p.blockedRays, p.unsupportedRays, p.receiverLitPixels) ||
            !validCounts(p.globalReceiverPixels - p.receiverPixels, otherCone, p.globalReusedRays - p.reusedRays,
                         p.globalZeroSamples - p.zeroSamples, otherHits, p.globalVisibilityRays - p.visibilityRays,
                         p.globalBlockedRays - p.blockedRays, p.globalUnsupportedRays - p.unsupportedRays,
                         p.litSurfacePixels - p.receiverLitPixels) ||
            uint64(p.diffuseFirstHits - std::min(p.diffuseFirstHits, p.coneRays)) +
                (otherHits - std::min(otherHits, otherCone)) > d.diffuseGIHits)
            return false;
        const auto validRGB = [](const Vec3& rgb)
        {
            return std::isfinite(rgb.x) && std::isfinite(rgb.y) && std::isfinite(rgb.z) &&
                   rgb.x >= 0 && rgb.y >= 0 && rgb.z >= 0;
        };
        return p.frameSequence == targetFrame && p.lightId != 0 && p.candela == request.candela &&
               p.lightPosition == Vec3(request.positionX, 2.32f, -3.45f) && p.lightColor == Vec3(1.0f) &&
               p.range == 0.34f && std::isfinite(p.lightRightDistance) && p.samplesPerPixel == 4 &&
               p.receiverPixels && p.primaryRays == uint64(p.receiverPixels) * p.samplesPerPixel &&
               p.visibilityRays && d.diffuseGIHits <= d.diffuseGIRays &&
               p.outsideRightRays <= p.visibilityRays && !p.unsupportedRays && !p.directRays &&
               p.meanDirectRadiance == Vec3(0.0f) &&
               (p.receiverLitPixels || p.meanIndirectRadiance == Vec3(0.0f)) &&
               validRGB(p.meanIndirectRadiance) && validRGB(p.meanTotalRadiance) &&
               (request.candela != 0 || (!p.litSurfacePixels && p.meanIndirectRadiance == Vec3(0.0f)));
    }

    bool HasSampleRoomGISsrWarmupEvidence(const SampleRenderDiagnostics& diagnostics) noexcept
    {
        const uint64 presented = diagnostics.lastPresentedFrameSequence.GetValue().value_or(0);
        return diagnostics.presentedSSRTrace.ExecutedFor(presented) &&
               diagnostics.diffuseGIRequested && diagnostics.diffuseGICompleted &&
               diagnostics.diffuseGIFrameSequence != 0 && diagnostics.diffuseGIFrameSequence <= presented &&
               diagnostics.diffuseGIRays != 0 && diagnostics.diffuseGIInvalidSamples == 0 &&
               diagnostics.litReflectionRays == 0;
    }

    bool HasSampleRoomGISsrCaptureEvidence(const SampleRenderDiagnostics& diagnostics, uint64 targetFrame) noexcept
    {
        return HasSampleRoomGISsrWarmupEvidence(diagnostics) &&
               diagnostics.diffuseGIHits != 0 && diagnostics.diffuseGIHits <= diagnostics.diffuseGIRays &&
               diagnostics.diffuseGIFrameSequence == targetFrame &&
               diagnostics.presentedSSRTrace.frameSequence == targetFrame &&
               diagnostics.diffuseGIHistoryFrameSequence == targetFrame &&
               diagnostics.diffuseGIHistorySampled && diagnostics.diffuseGIHistoryCommitted;
    }

    bool HasSampleRoomLayeredSsrCaptureEvidence(
        const SampleRenderDiagnostics& d, uint64 targetFrame,
        uint32 expectedLights, bool pointHistoryReset) noexcept
    {
        // The jump fixture moves the blue light on the last tick. Only that
        // layer may discard prior samples, and both histories must commit.
        return HasSampleRoomGISsrWarmupEvidence(d) &&
               d.presentedSSRTrace.ExecutedFor(targetFrame) &&
               d.diffuseGIHits != 0 && d.diffuseGIHits <= d.diffuseGIRays &&
               d.diffuseGIFrameSequence == targetFrame &&
               d.diffuseGIHistoryFrameSequence == targetFrame && d.diffuseGIHistoryCommitted &&
               d.diffuseGIHistorySampled != pointHistoryReset &&
               d.diffuseGIEnvironmentHistoryFrameSequence == targetFrame &&
               d.diffuseGIEnvironmentHistoryCommitted && d.diffuseGIEnvironmentHistorySampled &&
               (!pointHistoryReset || expectedLights == 2) &&
               HasSamplePointLightGIEvidence(d, expectedLights);
    }

    bool HasSamplePresentedRiver(const SampleRenderDiagnostics& diagnostics) noexcept
    {
        return diagnostics.presentedRiverSurface;
    }

    bool HasSamplePresentedLocalIrradiance(const SampleRenderDiagnostics& diagnostics) noexcept
    {
        const uint64 presented = diagnostics.lastPresentedFrameSequence.GetValue().value_or(0);
        return presented != 0 && diagnostics.localIrradianceRequested &&
               diagnostics.localIrradianceReady && diagnostics.textureIBLEnabled &&
               diagnostics.localIrradianceExecutedFrame == presented &&
               diagnostics.localIrradiancePresentedFrame == presented;
    }

    bool HasSamplePresentedRiver(
        const RenderExecutionReceipt& receipt, uint64 expectedPresentedFrame) noexcept
    {
        if (!receipt.available || !receipt.graphComposed || !receipt.executionSucceeded ||
            !receipt.presented || !receipt.succeeded || expectedPresentedFrame == 0 ||
            receipt.frameIdentity.frameSequence != expectedPresentedFrame ||
            receipt.viewIdentity.role != ViewRole::Main || receipt.viewIdentity.subViewIndex != 0)
        {
            return false;
        }
        return std::any_of(receipt.features.begin(), receipt.features.end(),
                           [](const auto& feature)
                           {
                               return feature.selected && feature.readiness.IsReadyToExecute() &&
                                   feature.readiness.executed && !feature.fallbackUsed && feature.graphPassCount != 0 &&
                                   feature.executedGraphPassCount == feature.graphPassCount &&
                                   feature.graphPassNames.size() == feature.graphPassCount &&
                                   std::count(feature.graphPassNames.begin(), feature.graphPassNames.end(), "River") ==
                                   1;
                           });
    }

    bool IsSampleRenderQualityFrameAvailable(
        const SampleRenderDiagnostics& diagnostics) noexcept
    {
        return diagnostics.available && diagnostics.rendered;
    }

    bool HasSampleRenderQualityDirectionalShadowExecution(
        const SampleRenderDiagnostics& diagnostics) noexcept
    {
        return diagnostics.directionalShadowRequested &&
               diagnostics.directionalShadowSupported &&
               diagnostics.directionalShadowOutputReady &&
               diagnostics.directionalShadowSamplingEnabled &&
               diagnostics.directionalShadowRequestedCascadeCount != 0 &&
               diagnostics.directionalShadowProducedCascadeCount ==
                   diagnostics.directionalShadowRequestedCascadeCount &&
               diagnostics.directionalShadowResolvedCascadeCount ==
                   diagnostics.directionalShadowRequestedCascadeCount &&
               diagnostics.directionalShadowCasterCount != 0 &&
               diagnostics.directionalShadowDrawCount != 0;
    }

    bool HasSampleTransparentTemporalExecution(
        const RenderExecutionReceipt& receipt, uint64 expectedPresentedFrame) noexcept
    {
            if (!receipt.available || !receipt.graphComposed || !receipt.executionSucceeded ||
                !receipt.presented || !receipt.succeeded ||
                receipt.frameIdentity.frameSequence == 0 ||
                receipt.frameIdentity.frameSequence != expectedPresentedFrame)
                return false;
            const RenderFeatureExecutionReceipt* temporal = nullptr;
            for (const auto& feature : receipt.features)
            {
                if (feature.featureId != BuiltinRenderFeatureIds::Translucency) continue;
                if (temporal) return false;
                temporal = &feature;
            }
            if (!temporal || !temporal->selected || !temporal->readiness.IsReadyToExecute() ||
                !temporal->readiness.executed || temporal->fallbackUsed ||
                temporal->graphPassCount == 0 ||
                temporal->executedGraphPassCount != temporal->graphPassCount ||
                temporal->graphPassNames.size() != temporal->graphPassCount) return false;
            for (const char* name : {"TransparentMeshReactiveClear", "TransparentTemporalCandidates", "TransparentTemporalResolve"})
                if (std::count(temporal->graphPassNames.begin(), temporal->graphPassNames.end(), name) != 1)
                    return false;
        return true;
    }

    bool HasSampleRenderQualityTranslucencyExecution(
        const SampleRenderDiagnostics& diagnostics) noexcept
    {
        if (diagnostics.postProcessActualExecution.taaRequested &&
            !diagnostics.transparentTemporalExecutionQualified) return false;
        return diagnostics.transparentAlphaBlendDrawCount != 0 &&
               diagnostics.transparentPremultipliedDrawCount != 0 &&
               diagnostics.transparentAdditiveDrawCount != 0 &&
               diagnostics.transparentThinTransmissionDrawCount != 0 &&
               diagnostics.transparentOpaqueSceneColorPyramidReady &&
               diagnostics.transparentOpaqueSceneColorPyramidBuilt &&
               diagnostics.transparentReactiveMaskAttachmentBound &&
               diagnostics.transparentReactiveMaskWriteDrawCount != 0 &&
               diagnostics.transparentPriorityBucketCount >= 4u &&
               diagnostics.transparentFallbackCount == 0;
    }

    bool HasSampleMixedWeightedBlendedOITExecution(
        const SampleRenderDiagnostics& diagnostics) noexcept
    {
        const auto& execution = diagnostics.weightedBlendedOITActualExecution;
        return execution.HasQualifiedExecution() &&
               execution.meshWeightedGraphPassCount >= 1u &&
               execution.particleWeightedGraphPassCount >= 1u;
    }

    bool HasSampleRenderQualityCompositionExecution(
        const SampleRenderDiagnostics& diagnostics) noexcept
    {
        if (!IsSampleRenderQualityFrameAvailable(diagnostics))
        {
            return false;
        }

        return diagnostics.postProcessActualExecution
                   .HasQualifiedPresentation() &&
               diagnostics.postProcessActualExecution
                   .IsTemporalAAQualificationReady() &&
               HasSampleRenderQualityDirectionalShadowExecution(diagnostics) &&
               HasSampleRenderQualityTranslucencyExecution(diagnostics) &&
               GetSampleParticleVfxExecutionDiagnostics(diagnostics)
                   .HasFireAndSmokeExecution() &&
               GetSampleWaterSurfaceExecutionDiagnostics(diagnostics)
                   .HasWaterExecution();
    }

    bool HasSampleRenderQualityPresentedScene(
        const SampleRenderDiagnostics& diagnostics,
        const uint32 minimumVisibleObjectCount) noexcept
    {
        return IsSampleRenderQualityFrameAvailable(diagnostics) &&
               diagnostics.graphBuilt && diagnostics.graphCompiled &&
               diagnostics.visibleObjectCount >= minimumVisibleObjectCount;
    }
} // namespace RVX
