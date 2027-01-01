#include "Renderer/SceneRendererEvidence.h"

#include "Diagnostics/RenderMutationCounter.h"
#include "GPUScene/GPUSceneUpdate.h"
#include "GPUScene/GPUSceneUploader.h"
#include "Render/GPUDriven/GPUCulling.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Renderer/RenderScene.h"


namespace RVX
{
namespace
{
    void AccumulateGPUCullingMutationTotals(
        GPUCullingCanonicalMutationTotals& target,
        const GPUCullingCanonicalMutationTotals& source,
        bool& saturated) noexcept
    {
        AccumulateRenderCounter(target.instancePatchedRowCount, source.instancePatchedRowCount, saturated);
        AccumulateRenderCounter(target.candidatePatchedRowCount, source.candidatePatchedRowCount, saturated);
        AccumulateRenderCounter(target.activeRowPatchedRowCount, source.activeRowPatchedRowCount, saturated);
        AccumulateRenderCounter(target.instanceUploadedRowCount, source.instanceUploadedRowCount, saturated);
        AccumulateRenderCounter(target.candidateUploadedRowCount, source.candidateUploadedRowCount, saturated);
        AccumulateRenderCounter(target.activeRowUploadedRowCount, source.activeRowUploadedRowCount, saturated);
        AccumulateRenderCounter(target.instanceUploadBytes, source.instanceUploadBytes, saturated);
        AccumulateRenderCounter(target.candidateUploadBytes, source.candidateUploadBytes, saturated);
        AccumulateRenderCounter(target.activeRowUploadBytes, source.activeRowUploadBytes, saturated);
        AccumulateRenderCounter(target.instanceFullMaterializationCount, source.instanceFullMaterializationCount, saturated);
        AccumulateRenderCounter(target.candidateFullMaterializationCount, source.candidateFullMaterializationCount, saturated);
        AccumulateRenderCounter(target.activeRowFullMaterializationCount, source.activeRowFullMaterializationCount, saturated);
        AccumulateRenderCounter(target.continuityFullMaterializationCount, source.continuityFullMaterializationCount, saturated);
        AccumulateRenderCounter(target.capacityFullMaterializationCount, source.capacityFullMaterializationCount, saturated);
    }

    bool MutationTotalsDecreased(
        const RenderSceneMutationTotals& current,
        const RenderSceneMutationTotals& previous) noexcept
    {
        return current.fullRebuildCount < previous.fullRebuildCount ||
               current.incrementalCommitCount < previous.incrementalCommitCount ||
               current.rebuiltObjectCount < previous.rebuiltObjectCount ||
               current.removedObjectCount < previous.removedObjectCount;
    }

    bool MutationTotalsDecreased(
        const GPUScenePublicationMutationTotals& current,
        const GPUScenePublicationMutationTotals& previous) noexcept
    {
        return current.fullPublicationCount < previous.fullPublicationCount ||
               current.incrementalPublicationCount < previous.incrementalPublicationCount ||
               current.identityOnlyPublicationCount < previous.identityOnlyPublicationCount ||
               current.materializedObjectCount < previous.materializedObjectCount ||
               current.addCount < previous.addCount ||
               current.updateCount < previous.updateCount ||
               current.removeCount < previous.removeCount ||
               current.noOpCount < previous.noOpCount;
    }

    bool MutationTotalsDecreased(
        const GPUSceneUploadMutationTotals& current,
        const GPUSceneUploadMutationTotals& previous) noexcept
    {
        if (current.submittedUploadCount < previous.submittedUploadCount ||
               current.uploadBytes < previous.uploadBytes ||
               current.uploadRangeCount < previous.uploadRangeCount ||
               current.fullUploadCount < previous.fullUploadCount)
        {
            return true;
        }
        for (uint32 tableIndex = 0;
             tableIndex < GPU_SCENE_DIAGNOSTICS_TABLE_COUNT;
             ++tableIndex)
        {
            if (current.submittedUploadedRowCount[tableIndex] <
                previous.submittedUploadedRowCount[tableIndex])
            {
                return true;
            }
        }
        return false;
    }

    bool MutationTotalsDecreased(
        const GPUCullingCanonicalMutationTotals& current,
        const GPUCullingCanonicalMutationTotals& previous) noexcept
    {
        return current.instancePatchedRowCount < previous.instancePatchedRowCount ||
               current.candidatePatchedRowCount < previous.candidatePatchedRowCount ||
               current.activeRowPatchedRowCount < previous.activeRowPatchedRowCount ||
               current.instanceUploadedRowCount < previous.instanceUploadedRowCount ||
               current.candidateUploadedRowCount < previous.candidateUploadedRowCount ||
               current.activeRowUploadedRowCount < previous.activeRowUploadedRowCount ||
               current.instanceUploadBytes < previous.instanceUploadBytes ||
               current.candidateUploadBytes < previous.candidateUploadBytes ||
               current.activeRowUploadBytes < previous.activeRowUploadBytes ||
               current.instanceFullMaterializationCount < previous.instanceFullMaterializationCount ||
               current.candidateFullMaterializationCount < previous.candidateFullMaterializationCount ||
               current.activeRowFullMaterializationCount < previous.activeRowFullMaterializationCount ||
               current.continuityFullMaterializationCount < previous.continuityFullMaterializationCount ||
               current.capacityFullMaterializationCount < previous.capacityFullMaterializationCount;
    }

    bool MutationTotalsDecreased(
        const DirectRasterMutationTotals& current,
        const DirectRasterMutationTotals& previous) noexcept
    {
        return current.instancePatchedRowCount < previous.instancePatchedRowCount ||
               current.indexPatchedRowCount < previous.indexPatchedRowCount ||
               current.instanceUploadBytes < previous.instanceUploadBytes ||
               current.indexUploadBytes < previous.indexUploadBytes ||
               current.instanceFullMaterializationCount < previous.instanceFullMaterializationCount ||
               current.indexFullMaterializationCount < previous.indexFullMaterializationCount;
    }

    bool MutationEvidenceDecreased(
        const RenderMutationEvidenceDiagnostics& current,
        const RenderMutationEvidenceDiagnostics& previous) noexcept
    {
        return current.gpuCullingOwnerCount < previous.gpuCullingOwnerCount ||
               current.directRasterOwnerCount < previous.directRasterOwnerCount ||
               MutationTotalsDecreased(current.scene, previous.scene) ||
               MutationTotalsDecreased(current.gpuScenePublication,
                                       previous.gpuScenePublication) ||
               MutationTotalsDecreased(current.gpuSceneUpload,
                                       previous.gpuSceneUpload) ||
               MutationTotalsDecreased(current.gpuCulling, previous.gpuCulling) ||
               MutationTotalsDecreased(current.directRaster, previous.directRaster);
    }
} // namespace

void SceneRendererEvidence::AdvanceMutationEpoch() noexcept
{
    if (++m_mutationEvidenceEpoch == 0)
        ++m_mutationEvidenceEpoch;
}

void SceneRendererEvidence::ResetDeviceEvidence() noexcept
{
    // The lifetime presentation count survives a device reset. No resource
    // total or scene receipt from the retired device may be projected again.
    if (m_completedMutationEvidence.completion.available)
        AdvanceMutationEpoch();
    m_liveMutationEvidence = {};
    m_lastObservedMutationEvidence = {};
    m_completedMutationEvidence = {};
    m_directTotalsSaturated = false;
    ClearPresentedBindings();
}

void SceneRendererEvidence::ClearPresentedBindings()
{
    m_completedPresentedMaterialBindingsAvailable = false;
    m_completedPresentedMaterialBindingsOverflow = false;
    m_completedPresentedMaterialBindings.clear();
    m_completedPresentedSkinningPalettesAvailable = false;
    m_completedPresentedSkinningPalettesOverflow = false;
    m_completedPresentedSkinningPalettes.clear();
}

void SceneRendererEvidence::ProjectPresentedBindings(
    SceneRendererFrameDiagnostics& diagnostics) const
{
    diagnostics.presentedMaterialBindingsAvailable =
        m_completedPresentedMaterialBindingsAvailable;
    diagnostics.presentedMaterialBindingsOverflow =
        m_completedPresentedMaterialBindingsOverflow;
    diagnostics.presentedMaterialBindings =
        m_completedPresentedMaterialBindings;
    diagnostics.presentedSkinningPalettesAvailable =
        m_completedPresentedSkinningPalettesAvailable;
    diagnostics.presentedSkinningPalettesOverflow =
        m_completedPresentedSkinningPalettesOverflow;
    diagnostics.presentedSkinningPalettes =
        m_completedPresentedSkinningPalettes;
}

void SceneRendererEvidence::UpdateLiveMutationEvidence(
    const RenderScene& scene, const GPUSceneUpdate* gpuSceneUpdate,
    const GPUSceneUploader* gpuSceneUploader, const GPUCulling* depthCulling,
    const GPUCulling* opaqueCulling, const DirectRasterMutationSnapshot& direct)
{
    RenderMutationEvidenceDiagnostics current{};
    current.scene = scene.GetMutationTotals();
    bool saturated = scene.IsMutationTotalsSaturated();

    if (gpuSceneUpdate)
    {
        current.gpuScenePublication = gpuSceneUpdate->GetMutationTotals();
        saturated = saturated || gpuSceneUpdate->IsMutationTotalsSaturated();
    }
    if (gpuSceneUploader)
    {
        current.gpuSceneUpload = gpuSceneUploader->GetMutationTotals();
        saturated = saturated || gpuSceneUploader->IsMutationTotalsSaturated();
    }

    const auto accumulateCulling = [&current, &saturated](const GPUCulling* culling)
    {
        if (culling == nullptr)
        {
            return;
        }
        ++current.gpuCullingOwnerCount;
        AccumulateGPUCullingMutationTotals(current.gpuCulling,
                                           culling->GetMutationTotals(),
                                           saturated);
        saturated = saturated || culling->IsMutationTotalsSaturated();
    };
    accumulateCulling(depthCulling);
    accumulateCulling(opaqueCulling);

    // A pass can be skipped without resetting its persistent upload totals.
    if (direct.ownerCount != 0)
    {
        current.directRaster = direct.totals;
        current.directRasterOwnerCount = direct.ownerCount;
        saturated = saturated || direct.saturated;
        m_directTotalsSaturated = direct.saturated;
    }
    else
    {
        current.directRaster = m_liveMutationEvidence.directRaster;
        current.directRasterOwnerCount =
            m_liveMutationEvidence.directRasterOwnerCount;
        saturated = saturated || m_directTotalsSaturated;
    }

    if (MutationEvidenceDecreased(current, m_lastObservedMutationEvidence))
    {
        AdvanceMutationEpoch();
    }
    current.completion.saturated = saturated;
    m_lastObservedMutationEvidence = current;
    m_liveMutationEvidence = current;
}

void SceneRendererEvidence::FreezeMutationEvidenceForPresentedFrame(
    RenderScene& scene, SceneRendererFrameDiagnostics& frameDiagnostics,
    SceneRendererToolDiagnosticsSnapshot& toolDiagnostics, bool sceneQualified)
{
    m_completedMutationEvidence = m_liveMutationEvidence;
    AccumulateRenderCounter(m_completedPresentationCount,
                  1,
                  m_completedPresentationCountSaturated);
    RenderMutationCompletionWatermark& completion =
        m_completedMutationEvidence.completion;
    completion.available = true;
    completion.saturated = completion.saturated ||
                           m_completedPresentationCountSaturated;
    completion.evidenceEpoch = m_mutationEvidenceEpoch;
    completion.completedPresentationCount = m_completedPresentationCount;
    completion.completedFrameSequence =
        scene.GetLastRenderedFrameSequence();
    completion.requiredSceneRevision =
        scene.GetAcceptedHeader().requiredSceneRevision;
    completion.appliedSceneRevision =
        scene.GetRetainedStats().appliedSceneRevision;

    RenderPresentedSceneReceipt presentedScene =
        scene.GetPendingPresentedSceneReceipt();
    // A physical Present still counts above. Only a qualified submission
    // may acknowledge the mutations needed by the next scene receipt.
    if (sceneQualified && presentedScene.IsStructurallyValid() &&
        presentedScene.completedPresentedFrameSequence ==
            completion.completedFrameSequence &&
        presentedScene.requiredSceneRevision ==
            completion.requiredSceneRevision &&
        presentedScene.appliedSceneRevision == completion.appliedSceneRevision &&
        scene.CommitPendingPresentedSceneReceipt(
            completion.completedFrameSequence))
    {
        presentedScene.available = true;
        m_completedMutationEvidence.presentedScene = presentedScene;
    }
    else
    {
        // Never relabel stale or incomplete accepted-frame evidence as a
        // completed presentation receipt.
        m_completedMutationEvidence.presentedScene = {};
    }

    // The mutation watermark is the only action evidence that may cross the
    // latest-only diagnostics transport. Publishing it after Present prevents
    // unsubmitted, failed, or merely recorded work from replacing it.
    frameDiagnostics.mutationEvidence = m_completedMutationEvidence;
    if (toolDiagnostics.frameDiagnosticsAvailable)
    {
        toolDiagnostics.frame.mutationEvidence = m_completedMutationEvidence;
    }
}

void SceneRendererEvidence::FreezePresentedMaterialBindingsForPresentedFrame(
    uint64 presentationSequence, bool submissionQualified,
    const RenderPassRecordResults* activeResults,
    const RenderPassRecordIdentity& activeIdentity,
    SceneRendererFrameDiagnostics& frameDiagnostics,
    SceneRendererToolDiagnosticsSnapshot& toolDiagnostics)
{
    ClearPresentedBindings();

    const RenderPassRecordResults* const results =
        submissionQualified &&
            frameDiagnostics.rendered &&
            frameDiagnostics.graphCompiled &&
            activeResults != nullptr &&
            activeResults->identity == activeIdentity &&
            activeIdentity.frameSequence == presentationSequence
        ? activeResults
        : nullptr;
    if (results == nullptr || results->successfulMaterialBindingsOverflow)
    {
        m_completedPresentedMaterialBindingsOverflow =
            results != nullptr && results->successfulMaterialBindingsOverflow;
    }
    else
    {
        m_completedPresentedMaterialBindings.reserve(
            results->successfulMaterialBindings.size());
        bool valid = true;
        for (const RenderRecordedMaterialBindingReceipt& receipt :
             results->successfulMaterialBindings)
        {
            if (!receipt.IsValid())
            {
                m_completedPresentedMaterialBindings.clear();
                valid = false;
                break;
            }
            m_completedPresentedMaterialBindings.push_back(
                {receipt.material,
                 receipt.contentRevision,
                 receipt.descriptorContentKey,
                 receipt.descriptorRevision,
                 receipt.textureEntries,
                 receipt.fallbackUsed,
                 activeIdentity.frameSequence,
                 presentationSequence,
                 receipt.parameterLayoutHash,
                 receipt.featureMask,
                 receipt.shadingModel,
                 receipt.blendMode,
                 receipt.surfacePathEligibility});
        }
        m_completedPresentedMaterialBindingsAvailable = valid;
    }

    if (results == nullptr || results->successfulSkinningPalettesOverflow)
    {
        m_completedPresentedSkinningPalettesOverflow =
            results != nullptr && results->successfulSkinningPalettesOverflow;
    }
    else
    {
        m_completedPresentedSkinningPalettes.reserve(
            results->successfulSkinningPalettes.size());
        bool valid = true;
        for (const RenderRecordedSkinningPaletteReceipt& receipt :
             results->successfulSkinningPalettes)
        {
            if (!receipt.IsValid())
            {
                m_completedPresentedSkinningPalettes.clear();
                valid = false;
                break;
            }
            m_completedPresentedSkinningPalettes.push_back(
                {receipt.metadata.providerComponentId,
                 receipt.metadata.sourceModelResourceId,
                 receipt.metadata.poseSequence,
                 receipt.metadata.paletteHash,
                 receipt.metadata.paletteCount,
                 receipt.lane,
                 activeIdentity.frameSequence,
                 presentationSequence});
        }
        m_completedPresentedSkinningPalettesAvailable = valid;
    }

    // This is a post-Present refinement.  No recorded or merely submitted
    // material binding may replace the prior completion-qualified receipt.
    ProjectPresentedBindings(frameDiagnostics);
    if (toolDiagnostics.frameDiagnosticsAvailable)
    {
        ProjectPresentedBindings(toolDiagnostics.frame);
    }
}
} // namespace RVX
