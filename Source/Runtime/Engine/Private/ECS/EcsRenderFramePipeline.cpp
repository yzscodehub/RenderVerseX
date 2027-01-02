/**
 * @file EcsRenderFramePipeline.cpp
 * @brief Engine-owned pure ECS frame publication implementation.
 */

#include "EcsRenderFramePipeline.h"

#include "Engine/FramePublicationGate.h"
#include "Render/RenderSubsystem.h"

#include <algorithm>
#include <utility>

namespace RVX
{
bool EcsRenderFrameTransportCandidate::IsStructurallyValid() const noexcept
{
    return candidateIdentity.IsValid() && sourceSceneRuntimeId.IsValid() &&
           sourceSnapshotRevision != 0 && targetRenderSceneRevision != 0 &&
           frameSequence != 0 && frameV5 != nullptr &&
           frameV5->GetHeader().sequence == frameSequence &&
           frameV5->GetHeader().requiredSceneRevision == targetRenderSceneRevision &&
           (sceneUpdate == nullptr ||
            (sceneUpdate->IsStructurallyValid() &&
             sceneUpdate->targetSceneRevision == targetRenderSceneRevision));
}

EcsRenderSubsystemFrameTransport::EcsRenderSubsystemFrameTransport(
    RenderSubsystem& render) noexcept
    : m_render(render)
{
}

EcsSceneRenderPublicationProgress
EcsRenderSubsystemFrameTransport::ReadCompletedProgress() const noexcept
{
    // Acquire separately on each poll. Copying every material, texture
    // receipt and GPU probe just to read two progress counters is avoidable.
    const auto diagnostics = m_render.AcquireDiagnosticsSnapshot();
    return ResolveCompletedProgress(m_render.GetLastRuntimeResult(), diagnostics.get());
}

bool EcsRenderSubsystemFrameTransport::IsDeviceLostTeardown(
    const RenderShutdownResult& result) noexcept
{
    return result.code == RenderShutdownCode::DeviceLost &&
           result.resultClass == RenderResultClass::RuntimeFatal &&
           result.lifecycle == RenderLifecycleState::Failed &&
           result.terminalCause == RenderTerminalCause::DeviceLost &&
           result.teardownMode == RenderTeardownMode::DeviceLostTeardown;
}

EcsSceneRenderPublicationProgress EcsRenderSubsystemFrameTransport::ResolveCompletedProgress(
    const RenderRuntimeResult& runtime, const RenderDiagnosticsSnapshot* diagnostics) noexcept
{
    const auto* failure = diagnostics && diagnostics->lastFailure.available
        ? &diagnostics->lastFailure : nullptr;
    // Native idle can discover device loss during teardown of an earlier
    // fatal frame. Observe that typed result alongside the original failure.
    // The owner must still stop and join Render before accepting drain proof.
    return {
        .appliedRenderSceneRevision =
            diagnostics && diagnostics->sceneValues.available ? diagnostics->sceneValues.appliedSceneRevision : 0,
        .presentedFrameSequence = diagnostics ? diagnostics->lastPresentedFrameSequence : 0,
        .gpuCompletedSceneRevision = diagnostics ? diagnostics->gpuCompletedSceneRevision : 0,
        .deviceLost = runtime.code == RenderRuntimeCode::DeviceLost ||
            (failure &&
             (failure->runtime.code == RenderRuntimeCode::DeviceLost || IsDeviceLostTeardown(failure->shutdown))),
    };
}

EcsRenderFrameTransportDisposition EcsRenderSubsystemFrameTransport::ResolveDisposition(
    const RenderFramePublishResult& result) noexcept
{
    if (!result.viewDiscardedForSurface &&
        (result.code == RenderFramePublishCode::Accepted ||
         result.code == RenderFramePublishCode::ReplacedOlder))
    {
        return EcsRenderFrameTransportDisposition::Accepted;
    }
    return result.sceneUpdateAccepted
        ? EcsRenderFrameTransportDisposition::SceneUpdateAcceptedWithoutFrame
        : EcsRenderFrameTransportDisposition::NotAccepted;
}

EcsRenderFrameTransportReceipt EcsRenderSubsystemFrameTransport::TryPublish(
    EcsRenderFrameTransportCandidate candidate) noexcept
{
    EcsRenderFrameTransportReceipt receipt;
    receipt.candidateIdentity = candidate.candidateIdentity;
    receipt.sourceSceneRuntimeId = candidate.sourceSceneRuntimeId;
    receipt.sourceSnapshotRevision = candidate.sourceSnapshotRevision;
    receipt.targetRenderSceneRevision = candidate.targetRenderSceneRevision;
    receipt.frameSequence = candidate.frameSequence;

    if (!candidate.IsStructurallyValid())
    {
        receipt.completedProgress = ReadCompletedProgress();
        return receipt;
    }

    const RenderFramePublishResult result = m_render.TryPublishFrameSet(
        std::move(candidate.sceneUpdate), std::move(candidate.frameV5));
    receipt.disposition = ResolveDisposition(result);
    if (receipt.disposition == EcsRenderFrameTransportDisposition::Accepted)
    {
        receipt.sceneCheckpointRequested = result.sceneCheckpointRequested;
    }
    receipt.completedProgress = ReadCompletedProgress();
    return receipt;
}

EcsRenderFramePipeline::EcsRenderFramePipeline(
    IEcsRenderFrameTransport& transport) noexcept
    : m_transport(transport),
      m_proofGateway(m_extractor)
{
}

EcsRenderFramePipeline::~EcsRenderFramePipeline() = default;

bool EcsRenderFramePipeline::IsProgressMonotonic(
    EcsSceneRenderPublicationProgress previous,
    EcsSceneRenderPublicationProgress next) noexcept
{
    if (previous.deviceLost)
    {
        return next.deviceLost;
    }
    return next.deviceLost ||
        (next.appliedRenderSceneRevision >= previous.appliedRenderSceneRevision &&
         next.presentedFrameSequence >= previous.presentedFrameSequence &&
         next.gpuCompletedSceneRevision >= previous.gpuCompletedSceneRevision);
}

bool EcsRenderFramePipeline::Matches(
    const EcsRenderFrameTransportReceipt& receipt,
    const EcsRenderFrameTransportCandidate& candidate) noexcept
{
    return receipt.candidateIdentity == candidate.candidateIdentity &&
           receipt.sourceSceneRuntimeId == candidate.sourceSceneRuntimeId &&
           receipt.sourceSnapshotRevision == candidate.sourceSnapshotRevision &&
           receipt.targetRenderSceneRevision == candidate.targetRenderSceneRevision &&
           receipt.frameSequence == candidate.frameSequence;
}

EcsFramePublicationDisposition EcsRenderFramePipeline::ToPublicationDisposition(
    EcsRenderFrameTransportDisposition disposition) noexcept
{
    switch (disposition)
    {
        case EcsRenderFrameTransportDisposition::Accepted:
            return EcsFramePublicationDisposition::Accepted;
        case EcsRenderFrameTransportDisposition::SceneUpdateAcceptedWithoutFrame:
            return EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame;
        case EcsRenderFrameTransportDisposition::NotAccepted:
        default: return EcsFramePublicationDisposition::NotAccepted;
    }
}

EcsRenderFramePipelineResult EcsRenderFramePipeline::Publish(
    const SceneECS::FrozenSceneSnapshot& snapshot,
    const EcsFrameExtractionInput& input,
    IFramePublicationGate* gate)
{
    EcsRenderFramePipelineResult result;
    EcsFrozenSceneBridgeOutput source;
    source.renderProxies.primitives.swap(m_primitiveScratch);
    if (!m_bridge.Build(snapshot, source, &result.bridge))
    {
        result.code = EcsRenderFramePipelineCode::BridgeFailed;
        return result;
    }
    if (source.sceneRuntimeId != snapshot.sceneRuntimeId ||
        source.snapshotRevision != snapshot.revision ||
        !source.sceneRuntimeId.IsValid() || source.snapshotRevision == 0)
    {
        result.code = EcsRenderFramePipelineCode::BridgeFailed;
        return result;
    }

    EcsFrameExtractionResult extraction = m_extractor.Extract(input, source);
    result.extractionCode = extraction.code;
    if (!extraction.IsComplete())
    {
        result.code = EcsRenderFramePipelineCode::ExtractionFailed;
        return result;
    }
    const bool frameOnly = extraction.IsFrameOnly();
    result.completedExtractionDiagnostics = extraction.diagnostics;
    if (!m_proofGateway.ObserveExtractionCandidate(source, extraction))
    {
        // Transport never received ownership. Explicitly terminalize the
        // extractor candidate as dropped so a rejected proof observation
        // cannot poison every later frame with a permanently pending value.
        static_cast<void>(m_extractor.ResolveLastPublication(
            EcsFramePublicationDisposition::NotAccepted));
        result.code = EcsRenderFramePipelineCode::CandidateObservationRejected;
        return result;
    }

    // Only the bridge sees this storage again. Keep it bounded even after a
    // large hidden scene, and never pin variable-sized skinning palettes.
    auto& primitives = source.renderProxies.primitives;
    constexpr size_t MaxScratchBytes = 4u * 1024u * 1024u;
    constexpr size_t MaxPrimitiveBytes = sizeof(RenderPrimitiveProxy) +
        SceneECS::MaterialSlots::MaxSlotCount * (sizeof(AssetId) + sizeof(RenderMaterialMode));
    if (!primitives.empty() && primitives.capacity() <= MaxScratchBytes / MaxPrimitiveBytes &&
        std::all_of(primitives.begin(), primitives.end(), [](const RenderPrimitiveProxy& proxy)
        {
            return proxy.skinningMatrices.capacity() == 0 &&
                   proxy.materialAssetIds.capacity() <= SceneECS::MaterialSlots::MaxSlotCount &&
                   proxy.materialModes.capacity() <= SceneECS::MaterialSlots::MaxSlotCount;
        }))
    {
        m_primitiveScratch.swap(primitives);
    }

    EcsRenderFrameTransportCandidate candidate;
    candidate.candidateIdentity = extraction.candidateIdentity;
    candidate.sourceSceneRuntimeId = extraction.sourceSceneRuntimeId;
    candidate.sourceSnapshotRevision = extraction.sourceSnapshotRevision;
    // Extractor completeness makes a null scene update an explicitly
    // qualified frame-only candidate; all other candidates retain the exact
    // Scene update/revision pairing checked by the transport candidate.
    candidate.targetRenderSceneRevision = extraction.targetRenderSceneRevision;
    candidate.frameSequence = extraction.frameV5->GetHeader().sequence;
    candidate.sceneUpdate = std::move(extraction.sceneUpdate);
    candidate.frameV5 = std::move(extraction.frameV5);

    const EcsRenderFrameTransportCandidate receiptExpected{
        .candidateIdentity = candidate.candidateIdentity,
        .sourceSceneRuntimeId = candidate.sourceSceneRuntimeId,
        .sourceSnapshotRevision = candidate.sourceSnapshotRevision,
        .targetRenderSceneRevision = candidate.targetRenderSceneRevision,
        .frameSequence = candidate.frameSequence,
    };
    // No transport lock is held while the host waits. On rejection, close
    // both pending observations with the last trusted progress and no transfer.
    const EcsRenderFrameTransportReceipt transportReceipt =
        gate == nullptr || gate->BeforePublish(candidate.frameSequence)
        ? m_transport.TryPublish(std::move(candidate))
        : EcsRenderFrameTransportReceipt{
              .disposition = EcsRenderFrameTransportDisposition::NotAccepted,
              .candidateIdentity = candidate.candidateIdentity,
              .sourceSceneRuntimeId = candidate.sourceSceneRuntimeId,
              .sourceSnapshotRevision = candidate.sourceSnapshotRevision,
              .targetRenderSceneRevision = candidate.targetRenderSceneRevision,
              .frameSequence = candidate.frameSequence,
              .completedProgress = m_completedProgress,
          };
    const bool receiptMatches = Matches(transportReceipt, receiptExpected);
    const bool legalDisposition =
        !frameOnly || transportReceipt.disposition !=
                          EcsRenderFrameTransportDisposition::
                              SceneUpdateAcceptedWithoutFrame;
    const bool progressMonotonic = IsProgressMonotonic(
        m_completedProgress, transportReceipt.completedProgress);

    // A malformed receipt or a regressing progress report cannot be allowed to
    // establish an ECS baseline. Resolve the candidate as dropped using the
    // last trusted completed progress so both extractor and proof gateway are
    // left with no unresolved candidate.
    const EcsFramePublicationDisposition disposition =
        receiptMatches && legalDisposition && progressMonotonic
            ? ToPublicationDisposition(transportReceipt.disposition)
            : EcsFramePublicationDisposition::NotAccepted;
    const EcsSceneRenderPublicationProgress trustedProgress =
        progressMonotonic ? transportReceipt.completedProgress : m_completedProgress;
    const EcsRenderSceneRetirementResolution retirementResolution =
        m_extractor.ResolveLastPublication(
            disposition, transportReceipt.sceneCheckpointRequested);
    const bool proofResolved = m_proofGateway.ResolveObservedCandidate(
        disposition, retirementResolution, trustedProgress);

    EcsRenderFramePublicationReceipt publication;
    publication.candidateIdentity = receiptExpected.candidateIdentity;
    publication.sourceSceneRuntimeId = receiptExpected.sourceSceneRuntimeId;
    publication.frozenSourceSnapshotRevision =
        receiptExpected.sourceSnapshotRevision;
    publication.targetRenderSceneRevision =
        receiptExpected.targetRenderSceneRevision;
    publication.carryingFrameSequence = receiptExpected.frameSequence;
    publication.disposition = disposition;
    publication.completedProgress = trustedProgress;
    publication.transportProgressWasMonotonic = progressMonotonic;
    result.publication = publication;

    if (!proofResolved)
    {
        result.code = EcsRenderFramePipelineCode::ProofResolutionRejected;
        return result;
    }
    if (!receiptMatches)
    {
        result.code = EcsRenderFramePipelineCode::TransportReceiptMismatch;
        return result;
    }
    if (!progressMonotonic)
    {
        result.code = EcsRenderFramePipelineCode::NonMonotonicTransportProgress;
        return result;
    }

    m_completedProgress = transportReceipt.completedProgress;
    switch (disposition)
    {
        case EcsFramePublicationDisposition::Accepted:
            result.code = EcsRenderFramePipelineCode::Published;
            break;
        case EcsFramePublicationDisposition::SceneUpdateAcceptedWithoutFrame:
            result.code =
                EcsRenderFramePipelineCode::SceneUpdatePublishedWithoutFrame;
            break;
        case EcsFramePublicationDisposition::NotAccepted:
        default:
            result.code = EcsRenderFramePipelineCode::TransportNotAccepted;
            break;
    }
    return result;
}

bool EcsRenderFramePipeline::ObserveCompletedProgress(
    EcsSceneRenderPublicationProgress progress)
{
    if (!IsProgressMonotonic(m_completedProgress, progress) ||
        !m_proofGateway.ObservePublicationProgress(progress))
    {
        return false;
    }
    m_completedProgress = progress;
    return true;
}

std::optional<
    ResourceSceneAdapters::EcsSceneAssetMinimumResidentPresentationReceipt>
EcsRenderFramePipeline::BuildMinimumResidentPresentationReceipt(
    ECS::SceneRuntimeId sceneRuntimeId,
    ECS::EntityHandle rootEntity,
    std::span<const ResourceSceneAdapters::EcsSceneAssetRenderableVisibilityVersion>
        renderableVisibilityVersions) const
{
    return m_proofGateway.BuildMinimumResidentPresentationReceipt(
        sceneRuntimeId, rootEntity, renderableVisibilityVersions);
}

std::optional<ResourceSceneAdapters::EcsEnvironmentPresentationReceipt>
EcsRenderFramePipeline::BuildEnvironmentPresentationReceipt(
    ECS::SceneRuntimeId sceneRuntimeId,
    ECS::EntityHandle skyboxEntity,
    uint64 skyboxWriteVersion) const
{
    return m_proofGateway.BuildEnvironmentPresentationReceipt(
        sceneRuntimeId, skyboxEntity, skyboxWriteVersion);
}
} // namespace RVX
