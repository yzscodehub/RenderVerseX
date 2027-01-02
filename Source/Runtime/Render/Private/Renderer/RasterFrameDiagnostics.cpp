#include "Renderer/RasterFrameDiagnostics.h"

#include "Diagnostics/RenderMutationCounter.h"
#include "Render/GPUDriven/GPUCulling.h"
#include "Render/Passes/RenderPassRecordContext.h"

#include <algorithm>
#include <utility>

namespace RVX
{
namespace
{
    void AccumulateDirectMutationTotals(
        DirectRasterMutationTotals& target,
        const DirectRasterMutationTotals& source,
        bool& saturated) noexcept
    {
        AccumulateRenderCounter(target.instancePatchedRowCount,
                      source.instancePatchedRowCount,
                      saturated);
        AccumulateRenderCounter(target.indexPatchedRowCount,
                      source.indexPatchedRowCount,
                      saturated);
        AccumulateRenderCounter(target.instanceUploadBytes,
                      source.instanceUploadBytes,
                      saturated);
        AccumulateRenderCounter(target.indexUploadBytes,
                      source.indexUploadBytes,
                      saturated);
        AccumulateRenderCounter(target.instanceFullMaterializationCount,
                      source.instanceFullMaterializationCount,
                      saturated);
        AccumulateRenderCounter(target.indexFullMaterializationCount,
                      source.indexFullMaterializationCount,
                      saturated);
    }

    void AccumulateUploadWork(RenderUploadWorkDiagnostics& target,
                              const RenderUploadWorkDiagnostics& source)
    {
        const bool targetHadCommittedRanges = target.committedRangeCount != 0;
        const bool sourceHasCommittedRanges = source.committedRangeCount != 0;
        target.cpuCopiedPayloadBytes += source.cpuCopiedPayloadBytes;
        target.committedPayloadBytes += source.committedPayloadBytes;
        target.mappedRangeCount += source.mappedRangeCount;
        target.committedRangeCount += source.committedRangeCount;
        target.gpuCopyBytes += source.gpuCopyBytes;
        target.gpuCopyRangeCount += source.gpuCopyRangeCount;
        for (uint32 scope = 0;
             scope < RVX_RENDER_HOST_WRITE_SYNCHRONIZATION_SCOPE_COUNT;
             ++scope)
        {
            target.hostVisibilitySynchronizationScopeRangeCounts[scope] +=
                source.hostVisibilitySynchronizationScopeRangeCounts[scope];
            target.hostVisibilitySynchronizationScopeBytes[scope] +=
                source.hostVisibilitySynchronizationScopeBytes[scope];
        }

        if (!sourceHasCommittedRanges)
        {
            return;
        }
        if (!source.hostVisibilitySynchronizedBytes.IsAvailable())
        {
            target.hostVisibilitySynchronizedBytes =
                DiagnosticValue<uint64>::Unavailable(
                    source.hostVisibilitySynchronizedBytes.GetReason());
            return;
        }
        if (!targetHadCommittedRanges)
        {
            target.hostVisibilitySynchronizedBytes =
                source.hostVisibilitySynchronizedBytes;
            return;
        }
        if (!target.hostVisibilitySynchronizedBytes.IsAvailable())
        {
            return;
        }
        target.hostVisibilitySynchronizedBytes =
            DiagnosticValue<uint64>::Available(
                target.hostVisibilitySynchronizedBytes.GetValue().value_or(0) +
                source.hostVisibilitySynchronizedBytes.GetValue().value_or(0));
    }

    void AccumulateCulling(SceneGPUDrivenCullingStats& stats, const GPUCulling* culling)
    {
        if (!culling)
            return;
        stats.instanceUploadBytes +=
            culling->GetLastInstanceUploadBytes();
        stats.gpuSceneCandidateUploadBytes +=
            culling->GetLastGPUSceneCandidateUploadBytes();
        const GPUCullingIncrementalDiagnostics& incremental =
            culling->GetIncrementalDiagnostics();
        stats.activeRowUploadBytes +=
            culling->GetLastActiveRowUploadBytes();
        stats.activeRowCount +=
            incremental.activeRowCount;
        stats.activeRowHighWatermark = std::max(
            stats.activeRowHighWatermark,
            incremental.activeRowHighWatermark);
        stats.instancePatchedRowCount +=
            incremental.instancePatchedRowCount;
        stats.gpuSceneCandidatePatchedRowCount +=
            incremental.candidatePatchedRowCount;
        stats.activeRowPatchedRowCount +=
            incremental.activeRowPatchedRowCount;
        stats.instanceFullMaterializationCount +=
            incremental.instanceFullMaterializationCount;
        stats.gpuSceneCandidateFullMaterializationCount +=
            incremental.candidateFullMaterializationCount;
        stats.activeRowFullMaterializationCount +=
            incremental.activeRowFullMaterializationCount;
        stats.continuityFullMaterializationCount +=
            incremental.continuityFullMaterializationCount;
        stats.capacityFullMaterializationCount +=
            incremental.capacityFullMaterializationCount;
        AccumulateUploadWork(
            stats.canonicalInstanceUploadWork,
            incremental.instanceUploadWork);
        AccumulateUploadWork(
            stats.canonicalCandidateUploadWork,
            incremental.candidateUploadWork);
        AccumulateUploadWork(
            stats.canonicalActiveRowUploadWork,
            incremental.activeRowUploadWork);
    }

    // All three raster passes publish the same Direct stream counters.
    template<typename DrawStats>
    void AccumulateDirect(RasterFrameProjection& out, const DrawStats& draw)
    {
        auto& stats = out.culling;
        stats.directRasterInstanceUploadBytes += draw.directInstanceUploadBytes;
        stats.directRasterInstanceIndexUploadBytes += draw.directInstanceIndexUploadBytes;
        stats.directRasterInstancePatchedRowCount += draw.directInstancePatchedRowCount;
        stats.directRasterIndexPatchedRowCount += draw.directInstanceIndexPatchedRowCount;
        stats.directRasterActiveInstanceCount += draw.directInstanceActiveCount;
        stats.directRasterActiveInstanceCapacity += draw.directInstanceActiveCapacity;
        stats.directRasterInstanceFullMaterializationCount +=
            draw.directInstanceFullMaterialization ? 1U : 0U;
        stats.directRasterIndexFullMaterializationCount +=
            draw.directInstanceIndexFullMaterialization ? 1U : 0U;
        AccumulateUploadWork(stats.directRasterInstanceUploadWork, draw.directInstanceUploadWork);
        AccumulateUploadWork(stats.directRasterIndexUploadWork, draw.directInstanceIndexUploadWork);
    }
} // namespace

RasterFrameProjection RasterFrameDiagnostics::Project(
    const RasterFrameInput& input, SceneGPUDrivenCullingStats culling)
{
    RasterFrameProjection out{.culling = std::move(culling), .instancing = input.instancing};
    auto& stats = out.culling;
    // Depth and opaque have independent completion-safe input slots. Report
    // the real sum of both CPU copies rather than one logical object count.
    stats.instanceUploadBytes = 0;
    stats.gpuSceneCandidateUploadBytes = 0;
    stats.activeRowUploadBytes = 0;
    stats.activeRowCount = 0;
    stats.activeRowHighWatermark = 0;
    stats.instancePatchedRowCount = 0;
    stats.gpuSceneCandidatePatchedRowCount = 0;
    stats.activeRowPatchedRowCount = 0;
    stats.instanceFullMaterializationCount = 0;
    stats.gpuSceneCandidateFullMaterializationCount = 0;
    stats.activeRowFullMaterializationCount = 0;
    stats.continuityFullMaterializationCount = 0;
    stats.capacityFullMaterializationCount = 0;
    stats.canonicalInstanceUploadWork = {};
    stats.canonicalCandidateUploadWork = {};
    stats.canonicalActiveRowUploadWork = {};
    stats.directRasterInstanceUploadBytes = 0;
    stats.directRasterInstanceIndexUploadBytes = 0;
    stats.directRasterInstancePatchedRowCount = 0;
    stats.directRasterIndexPatchedRowCount = 0;
    stats.directRasterActiveInstanceCount = 0;
    stats.directRasterActiveInstanceCapacity = 0;
    stats.directRasterInstanceFullMaterializationCount = 0;
    stats.directRasterIndexFullMaterializationCount = 0;
    stats.directRasterInstanceUploadWork = {};
    stats.directRasterIndexUploadWork = {};
    stats.directOpaqueRasterTranscript = {};
    AccumulateCulling(stats, input.depthCulling);
    AccumulateCulling(stats, input.opaqueCulling);

    out.instancing.directOpaqueObjectSequenceHash = 0;
    out.instancing.recordedOpaqueSourceOrderHash = 0;
    out.instancing.recordedCookedOrderPackets = 0;
    auto& deferredWork = out.instancing.deferred;
    deferredWork = {};
    deferredWork.requested = input.deferredDirectInstancing;
    if (!input.rendered || !input.submissionQualified || !input.identity.IsValid() || !input.results ||
        input.results->identity != input.identity)
    {
        return out;
    }

    const auto& results = *input.results;
    const auto& motion = results.objectVelocityStats;
    if (motion.velocityRecorded && motion.previousViewProjectionAvailable &&
        motion.MatchesVelocityTarget(input.velocityTarget, input.identity))
    {
        out.vegetationVelocityDraws = motion.vegetationVelocityDraws;
    }

    AccumulateDirect(out, results.depthStats);
    AccumulateDirect(out, results.opaqueStats);
    AccumulateDirect(out, results.shadowStats);
    stats.directOpaqueRasterTranscript = results.opaqueStats.directRasterTranscript;

    const auto& route = results.deferredOpaqueRoute;
    if (deferredWork.requested && route.available &&
        route.status == RenderExecutionStatus::Completed && !route.drawStats.gpuDrivenSubmitted)
    {
        const auto& drawStats = route.drawStats;
        deferredWork.frameSequence = results.identity.frameSequence;
        deferredWork.preflightSucceeded = drawStats.instancingPreflightSucceeded;
        deferredWork.plannedPackets = drawStats.plannedInstancingPacketCount;
        deferredWork.plannedBatches = drawStats.plannedInstancingBatchCount;
        deferredWork.executedPackets = drawStats.executedPacketCount;
        deferredWork.draws = drawStats.submittedDrawCount;
        deferredWork.instances = drawStats.submittedInstanceCount;
        deferredWork.batches = drawStats.instancedBatchCount;
        deferredWork.fallbackBatches = drawStats.instancingFallbackBatchCount;
    }
    const auto& draws = results.opaqueStats;
    if (!draws.gpuDrivenSubmitted && draws.instancedBatchCount == 0 &&
        draws.directPacketPathUsed && draws.directDrawCount != 0 &&
        draws.directDrawCount == draws.submittedDrawCount &&
        draws.executedPacketCount == draws.directDrawCount)
    {
        out.instancing.directOpaqueObjectSequenceHash = draws.directObjectSequenceHash;
    }
    const uint64 submittedSources =
        static_cast<uint64>(draws.directDrawCount) + draws.virtualGeometryBatchCount;
    const bool consistentPages = draws.virtualGeometryBatchCount == 0
        ? draws.virtualGeometryCommandCount == 0 &&
          draws.recordedOpaqueSourceOrderHash == draws.directObjectSequenceHash
        : draws.virtualGeometryCommandCount >= draws.virtualGeometryBatchCount;
    if (!draws.gpuDrivenSubmitted && draws.instancedBatchCount == 0 &&
        draws.directPacketPathUsed && draws.failureReason == RenderPolicyReason::None &&
        draws.skippedMaterialBindingCount == 0 && consistentPages && submittedSources != 0 &&
        draws.recordedOpaqueSourceOrderHash != 0 && draws.recordedCookedOrderPackets <= submittedSources &&
        submittedSources == draws.submittedDrawCount && submittedSources == draws.executedPacketCount)
    {
        out.instancing.recordedOpaqueSourceOrderHash = draws.recordedOpaqueSourceOrderHash;
        out.instancing.recordedCookedOrderPackets = draws.recordedCookedOrderPackets;
    }
    return out;
}
DirectRasterMutationSnapshot RasterFrameDiagnostics::CombineOwners(
    const std::array<DirectRasterMutationSnapshot, 3>& owners) noexcept
{
    DirectRasterMutationSnapshot result;
    for (const auto& owner : owners)
    {
        if (owner.ownerCount == 0)
            continue;
        AccumulateDirectMutationTotals(result.totals, owner.totals, result.saturated);
        result.saturated |= owner.saturated;
        result.ownerCount += owner.ownerCount;
    }
    return result;
}
} // namespace RVX
