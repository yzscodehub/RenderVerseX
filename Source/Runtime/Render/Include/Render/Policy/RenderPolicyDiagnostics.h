#pragma once

/**
 * @file RenderPolicyDiagnostics.h
 * @brief Value-only diagnostics projection for render policy selection.
 */

#include "Render/Policy/RenderFrameExecutionPlan.h"

namespace RVX
{
    /**
     * @brief Non-decision CPU-side observation of one selected frame policy.
     *
     * Counts are pass-packet aggregates. A source primitive may therefore be
     * represented once by Depth and again by Opaque; these values deliberately
     * do not claim to be unique scene-primitive counts.
     */
    struct RenderPolicyMeasurement
    {
        uint64 frameSequence = 0;
        uint64 planCpuNanoseconds = 0;
        uint64 submissionCpuNanoseconds = 0;
        uint64 candidatePacketCount = 0;
        uint64 drawGroupCount = 0;
        uint64 semanticPacketCount = 0;
        uint64 visiblePacketCount = 0;
        uint64 semanticPrimitiveCount = 0;
        uint64 visiblePrimitiveCount = 0;
        uint64 materialBindingCount = 0;
        uint64 uniqueMaterialCount = 0;
        uint64 semanticDrawGroupCount = 0;
        uint64 drawPlanHash = 0;
        float64 averageGroupOccupancy = 0.0;
        bool planCpuTimingAvailable = false;
        bool submissionCpuTimingAvailable = false;
        bool averageGroupOccupancyAvailable = false;
        /// Measurements are informational only and must never gate a frame.
        bool nonGating = true;
        /// Preserves the explicit contract that Auto policy never reads this.
        bool usedForAutoDecision = false;
    };

    /** @brief Request, selected plan, and observed report for one frame policy. */
    struct RenderPolicyDiagnostics
    {
        bool requestAvailable = false;
        bool planAvailable = false;
        bool reportAvailable = false;
        RenderFramePolicyRequest request{};
        RenderFrameExecutionPlan selectedPlan{};
        RenderFrameExecutionReport executionReport{};
        /**
         * Exact GPU-scene versions observed by the current frame only.
         * They stay zero unless the selected Tier 2 path observed a resident
         * set and acquired its corresponding graph lease.  These are
         * diagnostic values, not retained resource ownership.
         */
        uint64 gpuSceneResidentVersion = 0;
        uint64 gpuSceneLeaseVersion = 0;
        RenderPolicyMeasurement measurement{};
    };

    /** Lightweight telemetry for presentation, polling and host reports.
     * Full source signatures stay on the render owner and in the frozen graph.
     * GetRenderPolicyDiagnostics() remains the detailed per-packet inspection API.
     */
    struct RenderPolicyFrameSummary
    {
        struct Plan
        {
            uint64 frameSequence = 0;
            uint32 viewOrdinal = 0;
            RenderViewPolicy viewPolicy{};
            uint64 packetReferenceCount = 0;
            std::vector<RenderPassExecutionPlan> passes{};
            RenderCapabilitySnapshot capabilities{};
            RenderQualificationSnapshot qualification{};
        };

        bool requestAvailable = false;
        bool planAvailable = false;
        bool reportAvailable = false;
        RenderFramePolicyRequest request{};
        Plan selectedPlan{};
        RenderFrameExecutionReport executionReport{};
        uint64 gpuSceneResidentVersion = 0;
        uint64 gpuSceneLeaseVersion = 0;
        RenderPolicyMeasurement measurement{};

        [[nodiscard]] static RenderPolicyFrameSummary Capture(const RenderPolicyDiagnostics& source)
        {
            const auto& plan = source.selectedPlan;
            return {
                .requestAvailable = source.requestAvailable,
                .planAvailable = source.planAvailable,
                .reportAvailable = source.reportAvailable,
                .request = source.request,
                .selectedPlan = {
                    .frameSequence = plan.frameSequence,
                    .viewOrdinal = plan.viewOrdinal,
                    .viewPolicy = plan.viewPolicy,
                    .packetReferenceCount = plan.packetReferences.size(),
                    .passes = plan.passes,
                    .capabilities = plan.capabilities,
                    .qualification = plan.qualification,
                },
                .executionReport = source.executionReport,
                .gpuSceneResidentVersion = source.gpuSceneResidentVersion,
                .gpuSceneLeaseVersion = source.gpuSceneLeaseVersion,
                .measurement = source.measurement,
            };
        }
    };
} // namespace RVX
