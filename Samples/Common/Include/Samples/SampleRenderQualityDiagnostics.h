#pragma once

/**
 * @file SampleRenderQualityDiagnostics.h
 * @brief Opaque, scenario-facing predicates for RenderQualityLab evidence.
 *
 * The complete SampleRenderDiagnostics value is owned by the Sample host and
 * is intentionally not made a compile dependency of scenario-only targets.
 * These predicates keep the scenario contract value-only while leaving the
 * renderer-backed projection in SampleCommon.
 */

#include "Core/Types.h"

namespace RVX
{
    struct SampleRoomPointBounce;
    struct SampleRenderDiagnostics;
    [[nodiscard]] bool HasSamplePointLightGIEvidence(
        const SampleRenderDiagnostics& diagnostics, uint32 expectedLights) noexcept;
    struct RenderExecutionReceipt;
    /** Normal presented graph execution, independent of the pixel-route qualification probe. */
    struct SamplePresentedSSRTrace
    {
        uint64 frameSequence = 0;
        bool presented = false;
        bool graphExecutionFinalized = false;
        bool executed = false;
        bool hiZBuilt = false;
        bool traceScheduled = false;
        uint32 hiZMipCount = 0;
        uint32 hiZPassCount = 0;
        uint32 tracePassCount = 0;
        uint32 resolvePassCount = 0;

        [[nodiscard]] bool ExecutedFor(uint64 frame) const noexcept
        {
            return frame != 0 && frame == frameSequence && presented && graphExecutionFinalized &&
                   executed && hiZBuilt && traceScheduled && hiZMipCount != 0 &&
                   hiZPassCount == hiZMipCount && tracePassCount == 1 && resolvePassCount == 1;
        }
    };

    struct SampleDiffuseGIEvidence
    {
        bool requested = false;
        bool completed = false;
        uint64 frameSequence = 0;
        uint32 rays = 0;
        uint32 invalidSamples = 0;
        uint32 reflectedRays = 0;
    };
    [[nodiscard]] SampleDiffuseGIEvidence ProjectSampleDiffuseGIEvidence(
        const SampleRenderDiagnostics& diagnostics) noexcept;
    [[nodiscard]] bool HasSamplePointBounceCaptureEvidence(
        const SampleRenderDiagnostics& diagnostics, const SampleRoomPointBounce& request,
        uint64 targetFrame) noexcept;
    [[nodiscard]] bool HasSampleRoomGISsrWarmupEvidence(
        const SampleRenderDiagnostics& diagnostics) noexcept;
    [[nodiscard]] bool HasSampleRoomGISsrCaptureEvidence(
        const SampleRenderDiagnostics& diagnostics, uint64 targetFrame) noexcept;
    /** Both diffuse histories and the screen trace must belong to the captured presentation. */
    [[nodiscard]] bool HasSampleRoomLayeredSsrCaptureEvidence(
        const SampleRenderDiagnostics& diagnostics, uint64 targetFrame,
        uint32 expectedLights, bool pointHistoryReset) noexcept;

    [[nodiscard]] bool IsSampleRenderQualityFrameAvailable(
        const SampleRenderDiagnostics& diagnostics) noexcept;

    [[nodiscard]] bool HasSampleRenderQualityDirectionalShadowExecution(
        const SampleRenderDiagnostics& diagnostics) noexcept;

    [[nodiscard]] bool HasSampleRenderQualityTranslucencyExecution(
        const SampleRenderDiagnostics& diagnostics) noexcept;

    [[nodiscard]] bool HasSampleRenderQualityCompositionExecution(
        const SampleRenderDiagnostics& diagnostics) noexcept;

    [[nodiscard]] bool HasSampleMixedWeightedBlendedOITExecution(
        const SampleRenderDiagnostics& diagnostics) noexcept;

    [[nodiscard]] bool HasSampleRenderQualityPresentedScene(
        const SampleRenderDiagnostics& diagnostics,
        uint32 minimumVisibleObjectCount) noexcept;
    [[nodiscard]] bool HasSamplePresentedRiver(const SampleRenderDiagnostics& diagnostics) noexcept;
    [[nodiscard]] bool HasSamplePresentedLocalIrradiance(const SampleRenderDiagnostics& diagnostics) noexcept;
    [[nodiscard]] bool HasSamplePresentedRiver(
        const RenderExecutionReceipt& receipt, uint64 expectedPresentedFrame) noexcept;
} // namespace RVX
