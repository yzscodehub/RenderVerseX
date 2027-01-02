#pragma once

#include "Render/RenderDiagnostics.h"

namespace RVX
{
    [[nodiscard]] inline bool HasShippingFrameProof(
        const RenderDiagnosticsSnapshot& snapshot, uint64 requiredSequence)
    {
        const auto& frame = snapshot.frameFeatures;
        const auto& receipt = frame.executionReceipt;
        const auto& gpu = frame.gpuDrivenCulling;
        return requiredSequence != 0 &&
               snapshot.lastPresentedFrameSequence == requiredSequence &&
               frame.available && frame.rendered && frame.frameSequence == requiredSequence &&
               receipt.frameIdentity.frameSequence == requiredSequence &&
               receipt.backend == snapshot.backend &&
               receipt.viewIdentity.role == ViewRole::Main &&
               receipt.viewIdentity.subViewIndex == 0 &&
               receipt.available && receipt.graphComposed && receipt.executionSucceeded &&
               receipt.presented && receipt.succeeded && receipt.IsStructurallyValid() &&
               receipt.quality == RenderQualityTier::Low &&
               receipt.profileHash == ComputeRenderPipelineProfileHash(
                   receipt.resolvedRecipe, RenderQualityTier::Low) &&
               gpu.policyDecisionAvailable &&
               gpu.policyDecision.requestedMode == RenderGPUDrivenMode::ForceDisabled &&
               gpu.policyDecision.reason == GPUDrivenPolicyReason::ForcedDisabled &&
               !gpu.policyDecision.enabled && !gpu.enabled && !gpu.gpuExecutionRecorded &&
               !gpu.opaqueIndirectRequested && !gpu.opaqueIndirectSubmitted &&
               gpu.opaqueGpuDrivenIndirectBatchCount == 0 &&
               gpu.opaqueGpuDrivenSubmittedSourcePacketCount == 0 &&
               gpu.opaqueGpuDrivenIndirectSubmittedDrawUpperBound == 0 &&
               gpu.opaqueGpuDrivenIndirectDrawCount == 0;
    }
}
