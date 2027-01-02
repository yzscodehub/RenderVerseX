#include "Renderer/GPUDrivenFrameOwner.h"

#include "Context/RenderContextInternal.h"
#include "Core/Assert.h"
#include "Core/Log.h"
#include "GPUScene/GPUSceneUpdate.h"
#include "GPUScene/GPUSceneUploader.h"
#include "Render/Context/RenderContext.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/PipelineCache.h"
#include "Render/Renderer/RenderScene.h"
#include "Renderer/SceneDrawPreparation.h"
#include "Resources/RenderResourceRegistry.h"
#include "Resources/RenderResourceResolver.h"
#include "Resources/RenderSubmissionResourceBatch.h"

#include <algorithm>
#include <array>
#include <optional>
#include <utility>

namespace RVX
{
namespace
{
    [[nodiscard]] uint64 MixGPUCullingQualificationIdentity(
        uint64 seed, uint64 value) noexcept
    {
        value += 0x9E3779B97F4A7C15ull;
        value = (value ^ (value >> 30u)) * 0xBF58476D1CE4E5B9ull;
        value = (value ^ (value >> 27u)) * 0x94D049BB133111EBull;
        value ^= value >> 31u;
        seed ^= value + 0x9E3779B97F4A7C15ull + (seed << 6u) +
            (seed >> 2u);
        return seed;
    }

    [[nodiscard]] uint64 HashGPUCullingQualificationPacketReference(
        const RenderDrawPacketReference& reference) noexcept
    {
        const RenderDrawPacketId& id = reference.packetId;
        uint64 hash = 0xCBF29CE484222325ull;
        hash = MixGPUCullingQualificationIdentity(hash, id.frameSequence);
        hash = MixGPUCullingQualificationIdentity(hash, id.viewOrdinal);
        hash = MixGPUCullingQualificationIdentity(
            hash, static_cast<uint32>(id.pass));
        hash = MixGPUCullingQualificationIdentity(hash, id.objectId);
        hash = MixGPUCullingQualificationIdentity(hash, id.primitiveData);
        hash = MixGPUCullingQualificationIdentity(hash, id.mesh.slot);
        hash = MixGPUCullingQualificationIdentity(hash, id.mesh.generation);
        hash = MixGPUCullingQualificationIdentity(
            hash, id.logicalSubmeshIndex);
        hash = MixGPUCullingQualificationIdentity(
            hash, id.geometrySubmeshIndex);
        hash = MixGPUCullingQualificationIdentity(hash, id.sourcePacketIndex);
        return MixGPUCullingQualificationIdentity(hash, id.sourceOrdinal);
    }

    [[nodiscard]] uint32 GetGPUSceneCullingCandidatePassMask(
        RenderPassKind pass) noexcept
    {
        switch (pass)
        {
            case RenderPassKind::Depth:
                return static_cast<uint32>(GPUScenePassMask::Depth);
            case RenderPassKind::Opaque:
                return static_cast<uint32>(GPUScenePassMask::Opaque);
            case RenderPassKind::None:
            case RenderPassKind::Shadow:
            case RenderPassKind::Transparent:
            default:
                return 0;
        }
    }
} // namespace

void GPUDrivenFrameOwner::InitializeLanes(RenderContext& context, IShaderProgramProvider* programs,
                                         uint32 frameSlotCount)
{
    // Candidate extraction is shared, but Depth and Opaque own independent
    // instance/group/indirect/count streams. This keeps their policy and
    // failure domains independent until a later GPU-scene compaction stage.
    GPUCullingConfig gpuCullingConfig;
    gpuCullingConfig.enableOcclusionCulling = false;
    gpuCullingConfig.enableDistanceCulling = false;
    m_depthGPUCulling = std::make_unique<GPUCulling>(
        programs);
    m_depthGPUCulling->Initialize(
        context.GetDevice(), gpuCullingConfig,
        frameSlotCount);
    m_opaqueGPUCulling = std::make_unique<GPUCulling>(
        programs);
    m_opaqueGPUCulling->Initialize(
        context.GetDevice(), gpuCullingConfig,
        frameSlotCount);
}

void GPUDrivenFrameOwner::ShutdownLanes()
{
    if (m_depthGPUCulling)
    {
        m_depthGPUCulling->Shutdown();
        m_depthGPUCulling.reset();
    }
    if (m_opaqueGPUCulling)
    {
        m_opaqueGPUCulling->Shutdown();
        m_opaqueGPUCulling.reset();
    }
}

void GPUDrivenFrameOwner::AdoptPlannedTier(const RenderFrameExecutionPlan* framePlan) noexcept
{
    m_confirmedGPUDrivenTier = framePlan
        ? framePlan->viewPolicy.selectedTier
        : GPUDrivenTier::Direct;
}

bool GPUDrivenFrameOwner::RetainSubmissionResources(RenderSubmissionResourceBatch& batch)
{
    return (!m_depthGPUCulling || m_depthGPUCulling->RetainSubmissionResources(batch)) &&
           (!m_opaqueGPUCulling || m_opaqueGPUCulling->RetainSubmissionResources(batch)) &&
           (!m_depthGPUCullingRecordedState || m_depthGPUCullingRecordedState->RetainSubmissionResources(batch)) &&
           (!m_opaqueGPUCullingRecordedState || m_opaqueGPUCullingRecordedState->RetainSubmissionResources(batch));
}

void GPUDrivenFrameOwner::BeginVisibilityPreparation(
    RenderContext* context, const PreparedSceneDraws& prepared,
    const RenderFrameExecutionPlan* framePlan, const GPUDrivenPolicyDecision& policy,
    bool enabled)
{
    m_depthGPUCullingFramePrepared = false;
    m_opaqueGPUCullingFramePrepared = false;
    m_gpuDrivenTier1PreparationFailed = false;
    m_gpuDrivenFrameFailure = false;
    m_gpuDrivenFrameFailureStage = GPUDrivenFrameFailureStage::None;
    // These values are diagnostics for this render attempt, not the last
    // prepared GPU lane. Reset both owners before policy, packet, or lane
    // preflight can return so GPU-to-Direct and lane-count transitions cannot
    // leak a prior frame's upload bytes into the completed-frame report.
    if (m_depthGPUCulling)
    {
        m_depthGPUCulling->ResetFrameUploadDiagnostics();
    }
    if (m_opaqueGPUCulling)
    {
        m_opaqueGPUCulling->ResetFrameUploadDiagnostics();
    }
    // An explicitly armed capture must drain when its source slot is reused
    // even if a later policy selects Direct rendering.  This is intentionally
    // outside GPU-driven preparation; normal frames have no accepted capture
    // and therefore perform no qualification map or copy work here.
    const bool depthQualificationPending = m_depthGPUCulling &&
        m_depthGPUCulling->GetGPUSceneQualificationDiagnostics()
            .submissionAccepted;
    const bool opaqueQualificationPending = m_opaqueGPUCulling &&
        m_opaqueGPUCulling->GetGPUSceneQualificationDiagnostics()
            .submissionAccepted;
    if ((depthQualificationPending || opaqueQualificationPending) &&
        context != nullptr)
    {
        const uint32 frameSlot = context->GetFrameIndex();
        const bool depthSlotSelected = !depthQualificationPending ||
            m_depthGPUCulling->SetFrameSlot(frameSlot);
        const bool opaqueSlotSelected = !opaqueQualificationPending ||
            m_opaqueGPUCulling->SetFrameSlot(frameSlot);
        if (depthSlotSelected && opaqueSlotSelected)
        {
            if (RenderSubmissionTracker* tracker =
                    RenderContextInternalAccess::GetSubmissionTracker(
                        *context))
            {
                if (depthQualificationPending)
                {
                    static_cast<void>(
                        m_depthGPUCulling->CompleteGPUSceneQualificationCapture(
                            frameSlot, *tracker));
                }
                if (opaqueQualificationPending)
                {
                    static_cast<void>(
                        m_opaqueGPUCulling->CompleteGPUSceneQualificationCapture(
                            frameSlot, *tracker));
                }
            }
        }
    }
    m_gpuDrivenCullingStats = {};
    m_gpuDrivenCullingStats.policyDecisionAvailable = true;
    m_gpuDrivenCullingStats.policyDecision = policy;
    m_gpuDrivenCullingStats.enabled = enabled;
    m_gpuDrivenCullingStats.opaqueMeshPassProcessorStats =
        prepared.GetMeshPassPreparation().opaque.stats;
    m_gpuDrivenCullingStats.visibilityCandidateCount =
        prepared.visibility.diagnostics.sceneObjectCandidateCount;
    m_gpuDrivenCullingStats.cpuVisibleCandidateCount =
        prepared.visibility.diagnostics.cpuVisibleObjectCount;
    m_gpuDrivenCullingStats.passVisibilityCandidateCount =
        prepared.visibility.diagnostics.passCandidateCount;
    m_gpuDrivenCullingStats.invalidVisibilityBoundsCount =
        prepared.visibility.diagnostics.invalidBoundsCount;
    m_gpuDrivenCullingStats.gpuDeferredVisibilityCandidateCount =
        prepared.visibility.diagnostics.gpuDeferredCandidateCount;
    m_gpuDrivenCullingStats.gpuVisibilityReadbackPerformed =
        prepared.visibility.diagnostics.gpuReadbackPerformed;
    m_gpuDrivenCullingStats.occlusionRequestedButUnavailable =
        (m_depthGPUCulling && m_depthGPUCulling->WasOcclusionRequested() &&
         !m_depthGPUCulling->IsOcclusionAvailable()) ||
        (m_opaqueGPUCulling && m_opaqueGPUCulling->WasOcclusionRequested() &&
         !m_opaqueGPUCulling->IsOcclusionAvailable());
    m_gpuDrivenCullingStats.gpuPlannedVisibilityCandidateCount = 0;
    if (framePlan)
    {
        for (const RenderPassExecutionPlan& passPlan :
             framePlan->passes)
        {
            if (passPlan.pass == RenderPassKind::Depth ||
                passPlan.pass == RenderPassKind::Opaque)
            {
                m_gpuDrivenCullingStats.gpuPlannedVisibilityCandidateCount +=
                    passPlan.gpuEligiblePackets.count;
            }
            if (passPlan.pass == RenderPassKind::Opaque)
            {
                for (uint32 offset = 0;
                     offset < passPlan.gpuEligiblePackets.count;
                     ++offset)
                {
                    const RenderDrawPacketReference& reference =
                        framePlan->packetReferences[
                            static_cast<size_t>(
                                passPlan.gpuEligiblePackets.first + offset)];
                    if (prepared.visibility.IsDirectPacketVisible(
                            RenderPassKind::Opaque,
                            reference.sourcePacketIndex))
                    {
                        ++m_gpuDrivenCullingStats
                              .cpuReferenceVisibleCullableDrawItemCount;
                    }
                    else
                    {
                        ++m_gpuDrivenCullingStats
                              .cpuReferenceCulledDrawItemCount;
                    }
                }
            }
        }
    }
    m_gpuDrivenCullingStats.gpuDeferredVisibilityCandidateCount =
        m_gpuDrivenCullingStats.gpuPlannedVisibilityCandidateCount;
}

void GPUDrivenFrameOwner::CompleteVisibilityMeasurement(
    const PreparedSceneDraws& prepared, const RenderFrameExecutionPlan* framePlan)
{
    m_gpuDrivenCullingStats.inputOpaqueDrawItemCount =
        static_cast<uint32>(prepared.coarseOpaqueDrawItems.size());
    m_gpuDrivenCullingStats.inputMaskedDrawItemCount =
        static_cast<uint32>(prepared.coarseMaskedDrawItems.size());
    m_gpuDrivenCullingStats.outputOpaqueDrawItemCount =
        static_cast<uint32>(prepared.opaqueDrawItems.size());
    m_gpuDrivenCullingStats.outputMaskedDrawItemCount =
        static_cast<uint32>(prepared.maskedDrawItems.size());
    if (framePlan)
    {
        for (const RenderPassExecutionPlan& passPlan :
             framePlan->passes)
        {
            if (passPlan.pass != RenderPassKind::Opaque)
            {
                continue;
            }
            for (uint32 offset = 0;
                 offset < passPlan.gpuEligiblePackets.count;
                 ++offset)
            {
                const size_t referenceIndex = static_cast<size_t>(
                    passPlan.gpuEligiblePackets.first + offset);
                if (referenceIndex >=
                    framePlan->packetReferences.size())
                {
                    ++m_gpuDrivenCullingStats.skippedMissingGpuDataCount;
                    break;
                }
                const uint32 sourcePacketIndex =
                    framePlan
                        ->packetReferences[referenceIndex]
                        .sourcePacketIndex;
                if (sourcePacketIndex >= prepared.GetMeshPassPreparation().opaque.packets.size())
                {
                    ++m_gpuDrivenCullingStats.skippedMissingGpuDataCount;
                    break;
                }
                const MaterialPipelineVariant variant =
                    prepared.GetMeshPassPreparation().opaque.packets[sourcePacketIndex]
                        .packet.pipelineKey.materialVariant;
                if (variant == MaterialPipelineVariant::Masked)
                {
                    ++m_gpuDrivenCullingStats.cullableMaskedDrawItemCount;
                }
                else
                {
                    ++m_gpuDrivenCullingStats.cullableOpaqueDrawItemCount;
                }
            }
            break;
        }
    }
    const GPUCulling* diagnosticGPUCulling = nullptr;
    if (framePlan)
    {
        for (const RenderPassExecutionPlan& passPlan :
             framePlan->passes)
        {
            if (passPlan.gpuEligiblePackets.count == 0)
            {
                continue;
            }
            if (passPlan.pass == RenderPassKind::Opaque && m_opaqueGPUCulling)
            {
                diagnosticGPUCulling = m_opaqueGPUCulling.get();
            }
            else if (passPlan.pass == RenderPassKind::Depth &&
                     m_depthGPUCulling && diagnosticGPUCulling == nullptr)
            {
                diagnosticGPUCulling = m_depthGPUCulling.get();
            }
        }
    }
    if (diagnosticGPUCulling)
    {
        m_gpuDrivenCullingStats.executionDecisionAvailable = true;
        m_gpuDrivenCullingStats.executionDecision =
            diagnosticGPUCulling->GetExecutionDecision();
    }
}

void GPUDrivenFrameOwner::PrepareGPUDrivenGraphCullInputs(
    const PreparedSceneDraws& prepared, const RenderScene& scene,
    RenderContext* context, RenderResourceRegistry* resources,
    GPUSceneUpdate* sceneUpdate, const ViewData& view, bool enabled,
    RenderPolicyDiagnostics& diagnostics)
{
    if (!enabled ||
        (!m_depthGPUCulling && !m_opaqueGPUCulling) ||
        resources == nullptr)
    {
        return;
    }

    m_gpuDrivenCullingStats.graphInputDrawItemCount = 0;
    const RenderFrameExecutionPlan* framePlan =
        view.renderFrameExecutionPlan;
    if (framePlan == nullptr || !prepared.visibility.structurallyValid)
    {
        return;
    }
    const bool buildGPUSceneCandidates =
        framePlan->viewPolicy.selectedTier == GPUDrivenTier::GPUResidentScene;
    const uint64 requiredResidentVersion =
        framePlan->viewPolicy.requiredResidentVersion;

    // RenderContext::BeginFrame has already waited this slot's previous
    // submission before RenderAcceptedFrame reaches SceneRenderer. Select the
    // matching per-flight CPU-written inputs before either owner uploads data.
    const uint32 frameSlot = context != nullptr
        ? context->GetFrameIndex()
        : 0u;
    if ((m_depthGPUCulling && !m_depthGPUCulling->SetFrameSlot(frameSlot)) ||
        (m_opaqueGPUCulling && !m_opaqueGPUCulling->SetFrameSlot(frameSlot)))
    {
        ++m_gpuDrivenCullingStats.skippedMissingGpuDataCount;
        m_gpuDrivenTier1PreparationFailed = true;
        MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::Tier1FrameSlot);
        return;
    }
    // RenderContext::BeginFrame waited this exact slot before this method is
    // reached. Query the tracker anyway so a stale, foreign, or lost token
    // cannot turn an explicitly armed capture into a host mapping.
    if (RenderSubmissionTracker* tracker = context
            ? RenderContextInternalAccess::GetSubmissionTracker(*context)
            : nullptr)
    {
        if (m_depthGPUCulling)
        {
            static_cast<void>(m_depthGPUCulling->CompleteGPUSceneQualificationCapture(
                frameSlot, *tracker));
        }
        if (m_opaqueGPUCulling)
        {
            static_cast<void>(m_opaqueGPUCulling->CompleteGPUSceneQualificationCapture(
                frameSlot, *tracker));
        }
    }

    const auto preparePass =
        [this, &prepared, &scene, resources, sceneUpdate, &diagnostics, framePlan,
         buildGPUSceneCandidates, requiredResidentVersion](RenderPassKind pass,
                          const MeshPassPacketStream& stream,
                          GPUCulling* owner,
                          bool& outPrepared)
    {
        outPrepared = false;
        if (owner == nullptr)
        {
            return;
        }

        const RenderPassExecutionPlan* passPlan = nullptr;
        for (const RenderPassExecutionPlan& candidatePlan : framePlan->passes)
        {
            if (candidatePlan.pass == pass)
            {
                passPlan = &candidatePlan;
                break;
            }
        }
        if (passPlan == nullptr || passPlan->gpuEligiblePackets.count == 0)
        {
            return;
        }
        if (!ValidatePlannedGPUDrivenPacketRange(*framePlan, pass, stream) ||
            passPlan->gpuEligiblePackets.count > owner->GetConfig().maxInstances)
        {
            ++m_gpuDrivenCullingStats.skippedMissingGpuDataCount;
            MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::Tier1PacketRange);
            return;
        }

        // The post-fence capture must start from the immutable execution plan,
        // before this owner starts building its mutable active-row stream.
        // Record every terminal partition so Direct/Skip work cannot be
        // mistaken for an owner/candidate omission.
        if (owner->IsGPUSceneQualificationCaptureArmed())
        {
            GPUCullingQualificationInputPlan inputPlan;
            inputPlan.expectedPacketCount =
                passPlan->partition.inputPacketCount;
            inputPlan.expectedGPUInputPacketCount =
                passPlan->gpuEligiblePackets.count;
            inputPlan.directPacketCount = passPlan->directPackets.count;
            inputPlan.skippedPacketCount = passPlan->skippedPackets.count;
            inputPlan.planPacketIdentityHash = 0xCBF29CE484222325ull;
            const std::array<DrawPacketRange, 3> ranges = {
                passPlan->gpuEligiblePackets,
                passPlan->directPackets,
                passPlan->skippedPackets};
            std::vector<bool> seenPacketIndices(
                inputPlan.expectedPacketCount, false);
            uint64 terminalPacketCount = 0;
            bool planCoverageValid = inputPlan.expectedPacketCount != 0;
            for (uint32 rangeIndex = 0; rangeIndex < ranges.size() &&
                 planCoverageValid; ++rangeIndex)
            {
                const DrawPacketRange range = ranges[rangeIndex];
                const uint64 rangeEnd =
                    static_cast<uint64>(range.first) + range.count;
                if (rangeEnd > framePlan->packetReferences.size())
                {
                    planCoverageValid = false;
                    break;
                }
                terminalPacketCount += range.count;
                for (uint64 referenceIndex = range.first;
                     referenceIndex < rangeEnd; ++referenceIndex)
                {
                    const RenderDrawPacketReference& reference =
                        framePlan->packetReferences[
                            static_cast<size_t>(referenceIndex)];
                    if (reference.pass != pass ||
                        reference.sourcePacketIndex >= seenPacketIndices.size() ||
                        seenPacketIndices[reference.sourcePacketIndex] ||
                        reference.sourcePacketIndex >= stream.packets.size())
                    {
                        planCoverageValid = false;
                        break;
                    }
                    seenPacketIndices[reference.sourcePacketIndex] = true;
                    const uint64 identityHash =
                        HashGPUCullingQualificationPacketReference(reference);
                    if (identityHash == 0)
                    {
                        planCoverageValid = false;
                        break;
                    }
                    inputPlan.planPacketIdentityHash =
                        MixGPUCullingQualificationIdentity(
                            inputPlan.planPacketIdentityHash, identityHash);
                    if (rangeIndex == 0)
                    {
                        inputPlan.expectedGPUInputIdentityHashes.push_back(
                            identityHash);
                        // Direct visibility is an independent canonical
                        // source.  Retain its GPU-eligible subset before the
                        // mutable owner/candidate stream is collected, then
                        // require the post-fence GPU visibility result to
                        // include it.  GPU-conservative extras remain
                        // diagnostic-only.
                        if (prepared.visibility.IsDirectPacketVisible(
                                pass, reference.sourcePacketIndex))
                        {
                            inputPlan.expectedDirectVisibleIdentityHashes
                                .push_back(identityHash);
                        }
                    }
                }
            }
            inputPlan.exactlyOncePartitioned = planCoverageValid &&
                terminalPacketCount == inputPlan.expectedPacketCount &&
                std::all_of(seenPacketIndices.begin(), seenPacketIndices.end(),
                            [](bool seen) { return seen; }) &&
                passPlan->identityAccounting.IsExactlyOnce();
            // Qualification is observational only.  A malformed accounting
            // record is retained as fail-closed evidence by the owner, but it
            // must not remove a draw packet or alter this frame's renderer
            // execution.
            static_cast<void>(
                owner->BeginGPUSceneQualificationInputCoverage(inputPlan));
        }

        // Complete structural preflight occurs before the per-pass owner is
        // reset. A malformed Depth plan therefore cannot touch Opaque state,
        // and vice versa.
        for (uint32 offset = 0;
             offset < passPlan->gpuEligiblePackets.count;
             ++offset)
        {
            const uint32 sourcePacketIndex =
                stream.sortedGPUCandidatePacketIndices[offset];
            const RenderDrawPacketReference& reference =
                framePlan->packetReferences[static_cast<size_t>(
                    passPlan->gpuEligiblePackets.first + offset)];
            const RenderVisibilityCandidate* visibilityCandidate =
                prepared.candidates.Find(pass, sourcePacketIndex);
            if (reference.sourcePacketIndex != sourcePacketIndex ||
                visibilityCandidate == nullptr ||
                !visibilityCandidate->objectVisible ||
                !visibilityCandidate->drawable ||
                visibilityCandidate->objectIndex >= scene.GetObjectCount() ||
                sourcePacketIndex >= stream.packets.size() ||
                stream.packets[sourcePacketIndex].packet.arguments.indexCount == 0)
            {
                ++m_gpuDrivenCullingStats.skippedMissingGpuDataCount;
                MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::Tier1PacketRange);
                return;
            }
        }

        owner->BeginFrame(
            scene.GetAcceptedHeader().requiredSceneRevision,
            scene.GetGPUSceneChangedObjectIds(),
            scene.GetGPUSceneRemovedObjectIds(),
            scene.IsFullGPUSceneMutation());
        bool gpuSceneCandidateStreamValid = buildGPUSceneCandidates &&
            requiredResidentVersion != 0 && sceneUpdate != nullptr &&
            owner->IsGPUSceneExecutionReady();
        uint32 plannedOffset = 0;
        for (const RenderDrawGroupRange& group : stream.groups)
        {
            const RenderDrawGroupKey& key = group.key;
            if (group.count == 0 ||
                group.first >= stream.sortedGPUCandidatePacketIndices.size() ||
                group.count > stream.sortedGPUCandidatePacketIndices.size() -
                    group.first)
            {
                ++m_gpuDrivenCullingStats.skippedMissingGpuDataCount;
                owner->EndFrame();
                MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::Tier1DrawGroup);
                return;
            }
            const uint32 leaderSourcePacketIndex =
                stream.sortedGPUCandidatePacketIndices[group.first];
            if (leaderSourcePacketIndex >= stream.packets.size())
            {
                ++m_gpuDrivenCullingStats.skippedMissingGpuDataCount;
                owner->EndFrame();
                MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::Tier1DrawGroup);
                return;
            }
            const RenderDrawPacket& leaderPacket =
                stream.packets[leaderSourcePacketIndex].packet;
            const uint64 meshId =
                (static_cast<uint64>(key.geometry.mesh.slot) << 32U) |
                key.geometry.mesh.generation;
            const uint64 materialId =
                (static_cast<uint64>(leaderPacket.materialKey.material.slot) << 32U) |
                leaderPacket.materialKey.material.generation;
            const uint32 groupIndex = owner->BeginDrawGroup(
                meshId,
                materialId,
                key.pipeline.materialVariant,
                key.geometry.mesh,
                leaderPacket.materialKey.material,
                key);
            if (groupIndex == RVX_INVALID_INDEX)
            {
                ++m_gpuDrivenCullingStats.skippedMissingGpuDataCount;
                owner->EndFrame();
                MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::Tier1DrawGroup);
                return;
            }

            for (uint32 offset = 0; offset < group.count; ++offset)
            {
                const uint32 sourcePacketIndex =
                    stream.sortedGPUCandidatePacketIndices[group.first + offset];
                const size_t qualificationReferenceIndex = static_cast<size_t>(
                    passPlan->gpuEligiblePackets.first + plannedOffset);
                if (qualificationReferenceIndex >=
                    framePlan->packetReferences.size())
                {
                    ++m_gpuDrivenCullingStats.skippedMissingGpuDataCount;
                    owner->EndDrawGroup();
                    owner->EndFrame();
                    MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::Tier1PacketRange);
                    return;
                }
                const MeshPassProcessorResult& result =
                    stream.packets[sourcePacketIndex];
                const RenderVisibilityCandidate* visibilityCandidate =
                    prepared.candidates.Find(pass, sourcePacketIndex);
                GPUIndexedDrawDesc drawDesc;
                drawDesc.indexCount = result.packet.arguments.indexCount;
                drawDesc.firstIndex = result.packet.arguments.firstIndex;
                drawDesc.vertexOffset = result.packet.arguments.vertexOffset;
                const uint32 rasterInstanceIndex = visibilityCandidate != nullptr
                    ? owner->AddVisibilityCandidateInstance(
                          scene,
                          *visibilityCandidate,
                          result.packet,
                          drawDesc,
                          resources)
                    : RVX_INVALID_INDEX;
                if (rasterInstanceIndex == RVX_INVALID_INDEX)
                {
                    ++m_gpuDrivenCullingStats.skippedMissingGpuDataCount;
                    owner->EndDrawGroup();
                    owner->EndFrame();
                    MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::Tier1Instance);
                    return;
                }

                // GPU-scene candidates are an optional companion stream. A
                // failed exact lookup must not disturb the authoritative Tier
                // 1 instance stream, and no ordinal-based reconstruction is
                // permitted after that failure.
                bool ownerCandidateMapped = !buildGPUSceneCandidates;
                if (gpuSceneCandidateStreamValid)
                {
                    const std::optional<GPUSceneAcceptedDrawLookup> acceptedDraw =
                        sceneUpdate->ResolveAcceptedDraw(
                            scene, *visibilityCandidate, result.packet);
                    const uint32 requiredPassMask =
                        GetGPUSceneCullingCandidatePassMask(pass);
                    const std::vector<GPUCullingDrawGroup>& drawGroups =
                        owner->GetDrawGroups();
                    if (!acceptedDraw || !acceptedDraw->IsValid() ||
                        acceptedDraw->committedVersion != requiredResidentVersion ||
                        requiredPassMask == 0 || groupIndex >= drawGroups.size())
                    {
                        owner->InvalidateGPUSceneCandidates();
                        gpuSceneCandidateStreamValid = false;
                    }
                    else
                    {
                        GPUSceneCullingCandidate gpuSceneCandidate;
                        gpuSceneCandidate.primitiveSlot = acceptedDraw->primitive.slot;
                        gpuSceneCandidate.primitiveGeneration =
                            acceptedDraw->primitive.generation;
                        gpuSceneCandidate.drawSlot = acceptedDraw->draw.slot;
                        gpuSceneCandidate.drawGeneration = acceptedDraw->draw.generation;
                        gpuSceneCandidate.objectIdLow =
                            static_cast<uint32>(result.packet.objectId);
                        gpuSceneCandidate.objectIdHigh = static_cast<uint32>(
                            result.packet.objectId >> 32U);
                        gpuSceneCandidate.requiredPassMask = requiredPassMask;
                        gpuSceneCandidate.drawGroupIndex = groupIndex;
                        gpuSceneCandidate.drawGroupVisibleOffset =
                            drawGroups[groupIndex].visibleInstanceOffset;
                        gpuSceneCandidate.rasterInstanceIndex = rasterInstanceIndex;
                        gpuSceneCandidate.materialParameterSlot =
                            result.packet.materialKey.material.slot;
                        if (!owner->AddGPUSceneCandidate(
                                gpuSceneCandidate,
                                requiredResidentVersion))
                        {
                            owner->InvalidateGPUSceneCandidates();
                            gpuSceneCandidateStreamValid = false;
                        }
                        else
                        {
                            ownerCandidateMapped = true;
                        }
                    }
                }
                if (owner->IsGPUSceneQualificationCaptureArmed() &&
                    ownerCandidateMapped)
                {
                    // As above, collection evidence is never permitted to
                    // change rendering behavior.  Failure remains visible in
                    // the qualification diagnostics and report.
                    static_cast<void>(
                        owner->ObserveGPUSceneQualificationInputIdentity(
                            HashGPUCullingQualificationPacketReference(
                                framePlan->packetReferences[qualificationReferenceIndex])));
                }
                ++plannedOffset;
            }
            owner->EndDrawGroup();
        }

        if (plannedOffset != passPlan->gpuEligiblePackets.count ||
            owner->GetInstanceCount() != passPlan->gpuEligiblePackets.count)
        {
            ++m_gpuDrivenCullingStats.skippedMissingGpuDataCount;
            owner->EndFrame();
            MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::Tier1FinalCount);
            return;
        }
        owner->EndFrame();
        outPrepared = true;
        m_gpuDrivenCullingStats.graphInputDrawItemCount +=
            owner->GetInstanceCount();
    };

    preparePass(RenderPassKind::Depth,
                prepared.GetMeshPassPreparation().depth,
                m_depthGPUCulling.get(),
                m_depthGPUCullingFramePrepared);
    preparePass(RenderPassKind::Opaque,
                prepared.GetMeshPassPreparation().opaque,
                m_opaqueGPUCulling.get(),
                m_opaqueGPUCullingFramePrepared);
}

void GPUDrivenFrameOwner::ConfirmGPUDrivenActualTier(
    const RenderFrameExecutionPlan* framePlan, GPUSceneUploader* uploader,
    RenderPolicyDiagnostics& diagnostics)
{
    AdoptPlannedTier(framePlan);
    if (framePlan == nullptr)
    {
        return;
    }

    RenderFrameExecutionReport& report =
        diagnostics.executionReport;
    report.executedTier = m_confirmedGPUDrivenTier;
    report.tierFallbackReason = RenderPolicyReason::None;
    const auto laneIsPlanned = [framePlan](RenderPassKind pass)
    {
        for (const RenderPassExecutionPlan& passPlan : framePlan->passes)
        {
            if (passPlan.pass == pass)
            {
                return passPlan.gpuEligiblePackets.count != 0;
            }
        }
        return false;
    };
    const bool depthTier1Complete = !laneIsPlanned(RenderPassKind::Depth) ||
        (m_depthGPUCullingFramePrepared && m_depthGPUCulling != nullptr &&
         m_depthGPUCulling->GetInstanceCount() != 0);
    const bool opaqueTier1Complete = !laneIsPlanned(RenderPassKind::Opaque) ||
        (m_opaqueGPUCullingFramePrepared && m_opaqueGPUCulling != nullptr &&
         m_opaqueGPUCulling->GetInstanceCount() != 0);
    if (m_gpuDrivenTier1PreparationFailed || !depthTier1Complete ||
        !opaqueTier1Complete)
    {
        MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::TierConfirmationMissingTier1);
        return;
    }
    if (m_confirmedGPUDrivenTier != GPUDrivenTier::GPUResidentScene)
    {
        return;
    }

    const uint64 requiredResidentVersion =
        framePlan->viewPolicy.requiredResidentVersion;
    const bool depthCompanionComplete = !laneIsPlanned(RenderPassKind::Depth) ||
        (requiredResidentVersion != 0 && m_depthGPUCulling != nullptr &&
         m_depthGPUCulling->HasCompleteGPUSceneCandidates(
             requiredResidentVersion));
    const bool opaqueCompanionComplete = !laneIsPlanned(RenderPassKind::Opaque) ||
        (requiredResidentVersion != 0 && m_opaqueGPUCulling != nullptr &&
         m_opaqueGPUCulling->HasCompleteGPUSceneCandidates(
             requiredResidentVersion));
    if (depthCompanionComplete && opaqueCompanionComplete)
    {
        // Readiness is an observation only.  The graph lease is acquired
        // later, after all Tier 2 preflight checks have succeeded.
        const GPUSceneResidentReadiness readiness =
            uploader
                ? uploader->QueryExactVersionReadiness(
                      requiredResidentVersion)
                : GPUSceneResidentReadiness{};
        if (readiness.IsReady())
        {
            diagnostics.gpuSceneResidentVersion =
                readiness.residentVersion;
        }
        return;
    }
    if (framePlan->viewPolicy.immediateFallbackTier !=
        GPUDrivenTier::IndirectGrouped)
    {
        MarkGPUDrivenFrameFailure(diagnostics, (depthCompanionComplete && opaqueCompanionComplete)
                ? GPUDrivenFrameFailureStage::TierConfirmationResidentNotReady
                : GPUDrivenFrameFailureStage::TierConfirmationNoFallback);
        return;
    }
    m_confirmedGPUDrivenTier = GPUDrivenTier::IndirectGrouped;
    report.executedTier = m_confirmedGPUDrivenTier;
    report.tierFallbackReason = RenderPolicyReason::PlannedFallback;
}

void GPUDrivenFrameOwner::AddGPUDrivenCullingPass(
    const RenderPassRecordIdentity& recordIdentity, RenderGraph* graph,
    GPUSceneUploader* uploader, PipelineCache* pipelines,
    RenderSubmissionResourceBatch* submissionBatch, RenderContext* context,
    const ViewData& view, bool enabled, RenderPolicyDiagnostics& diagnostics)
{
    m_depthGPUCullingGraphHandles = {};
    m_opaqueGPUCullingGraphHandles = {};
    m_depthGPUCullingRecordedState.reset();
    m_opaqueGPUCullingRecordedState.reset();
    m_gpuDrivenTierExecutionTestProbe = {};
    m_gpuSceneCullingCommandRecordingFailed = false;
    m_gpuSceneRasterCommandRecordingFailed =
        std::make_shared<std::atomic_bool>(false);

    if (!graph || !enabled || !recordIdentity.IsValid())
    {
        return;
    }
    if (m_gpuDrivenFrameFailure)
    {
        return;
    }
    const RenderFrameExecutionPlan* const frozenPlan =
        view.renderFrameExecutionPlan;
    if (frozenPlan == nullptr)
    {
        MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::TierConfirmationMissingTier1);
        return;
    }

    struct GPUDrivenCullPassData
    {
        RGBufferHandle constants;
        RGBufferHandle instances;
        RGBufferHandle gpuSceneCandidates;
        RGBufferHandle instanceIndices;
        RGBufferHandle visibility;
        RGBufferHandle visibleInstances;
        RGBufferHandle indirectDraws;
        RGBufferHandle drawCount;
        std::array<RGBufferHandle, GPU_SCENE_RESIDENT_TABLE_COUNT> gpuSceneTables;
        bool usesGPUScene = false;
    };

    GPUQueueDomain graphicsDomain = GPUQueueDomain::Graphics;
    IRHIDevice* device = context ? context->GetDevice() : nullptr;
    const RHIQueueTopology queueTopology = device
        ? device->GetCapabilities().queueTopology
        : RHIQueueTopology{};
    TryGetGPUQueueDomain(
        queueTopology,
        RHICommandQueueType::Graphics,
        graphicsDomain);
    // SceneRenderer currently submits RenderGraph through Execute(graphicsCtx),
    // so compute shader execution still belongs to the graphics physical domain.
    const GPUQueueDomain computeExecutionDomain = graphicsDomain;
    const Mat4 cullViewMatrix = view.viewMatrix;
    const Mat4 cullProjectionMatrix = view.projectionMatrix;
    SceneGPUDrivenCullingStats* const cullingStatsSink =
        &m_gpuDrivenCullingStats;
    bool* const gpuSceneCullingFailureSink =
        &m_gpuSceneCullingCommandRecordingFailed;

    const bool requestedGPUSceneTier =
        frozenPlan->viewPolicy.selectedTier == GPUDrivenTier::GPUResidentScene;
    const bool useGPUSceneTier = requestedGPUSceneTier &&
        m_confirmedGPUDrivenTier == GPUDrivenTier::GPUResidentScene;
    if (requestedGPUSceneTier && !useGPUSceneTier &&
        m_confirmedGPUDrivenTier != GPUDrivenTier::IndirectGrouped)
    {
        MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::TierConfirmationNoFallback);
        return;
    }
    const auto laneIsPlanned = [frozenPlan](RenderPassKind pass)
    {
        for (const RenderPassExecutionPlan& passPlan : frozenPlan->passes)
        {
            if (passPlan.pass == pass)
            {
                return passPlan.gpuEligiblePackets.count != 0;
            }
        }
        return false;
    };
    const bool depthLanePlanned = laneIsPlanned(RenderPassKind::Depth);
    const bool opaqueLanePlanned = laneIsPlanned(RenderPassKind::Opaque);
    struct GPUScenePassPreflight
    {
        GPUCulling* owner = nullptr;
        std::shared_ptr<GPUCullingRecordedState> recordedState;
        std::shared_ptr<const GPUSceneRasterBindingSnapshot> binding;
        uint64 leaseVersion = 0;
    };
    std::optional<GPUSceneResidentGraphLease> gpuSceneLease;
    const uint64 requiredResidentVersion =
        frozenPlan->viewPolicy.requiredResidentVersion;
    const auto canUseGPUSceneLease = [requiredResidentVersion](
        const GPUCulling* owner, bool framePrepared)
    {
        return framePrepared && owner != nullptr &&
               owner->GetInstanceCount() != 0 &&
               owner->IsGPUSceneExecutionReady() &&
               owner->HasCompleteGPUSceneCandidates(requiredResidentVersion);
    };
    GPUScenePassPreflight depthGPUScenePreflight;
    GPUScenePassPreflight opaqueGPUScenePreflight;
    if (useGPUSceneTier)
    {
        if (!uploader || !pipelines || !submissionBatch ||
            requiredResidentVersion == 0 ||
            (depthLanePlanned && !canUseGPUSceneLease(
                m_depthGPUCulling.get(), m_depthGPUCullingFramePrepared)) ||
            (opaqueLanePlanned && !canUseGPUSceneLease(
                m_opaqueGPUCulling.get(), m_opaqueGPUCullingFramePrepared)))
        {
            MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::TierConfirmationResidentNotReady);
            return;
        }
        if (m_gpuDrivenGraphFailureInjection ==
            GPUDrivenGraphFailureInjection::Acquire)
        {
            MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::GPUSceneLeaseAcquire);
            return;
        }
        ++m_gpuDrivenTierExecutionTestProbe.gpuSceneLeaseAcquireAttempts;
        gpuSceneLease = uploader->AcquireCurrentGraphLease(
            *graph, submissionBatch, requiredResidentVersion);
        if (!gpuSceneLease)
        {
            MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::GPUSceneLeaseAcquire);
            return;
        }
        diagnostics.gpuSceneLeaseVersion =
            gpuSceneLease->version;
        // Acquisition is the authoritative exact-version observation for
        // this frame.  Do not retain either value across CompileRenderFramePlan.
        diagnostics.gpuSceneResidentVersion =
            gpuSceneLease->version;
        const GPUCullingRecordingIdentity cullingIdentity{
            recordIdentity.graphIdentity,
            recordIdentity.graphRecordingGeneration,
            recordIdentity.frameSequence,
            recordIdentity.viewOrdinal,
            recordIdentity.recordEpoch};
        GPUDrivenFrameFailureStage preflightFailureStage =
            GPUDrivenFrameFailureStage::GPUSceneLeaseSeal;
        const auto preflightGPUScenePass =
            [this,
             pipelines, submissionBatch,
             &gpuSceneLease,
             &cullingIdentity,
             &preflightFailureStage](GPUCulling* owner,
                                      GPUScenePassPreflight& out)
        {
            if (owner == nullptr || !gpuSceneLease)
            {
                preflightFailureStage =
                    GPUDrivenFrameFailureStage::GPUSceneLeaseAcquire;
                return false;
            }
            if (m_gpuDrivenGraphFailureInjection ==
                GPUDrivenGraphFailureInjection::Seal)
            {
                preflightFailureStage =
                    GPUDrivenFrameFailureStage::GPUSceneLeaseSeal;
                return false;
            }
            ++m_gpuDrivenTierExecutionTestProbe.gpuSceneSealAttempts;
            owner->PublishGPUSceneQualificationRequiredLane(
                GPUDrivenTier::GPUResidentScene);
            std::shared_ptr<GPUCullingRecordedState> recordedState =
                owner->SealForGPUSceneGraph(cullingIdentity, *gpuSceneLease);
            if (!recordedState || !recordedState->IsValid())
            {
                preflightFailureStage =
                    GPUDrivenFrameFailureStage::GPUSceneLeaseSeal;
                return false;
            }
            const GPUSceneRasterResourceSnapshot rasterResources =
                recordedState->GetGPUSceneRasterResourceSnapshot();
            ObjectConstants objectConstants{};
            objectConstants.world = Mat4Identity();
            objectConstants.normalMatrix = Mat4Identity();
            objectConstants.previousWorldViewProjection = Mat4Identity();
            objectConstants.objectVelocityParams = Vec4(0.0f);
            objectConstants.skinningParams = Vec4(0.0f);
            GPUSceneRasterBindingSnapshot binding;
            if (m_gpuDrivenGraphFailureInjection ==
                    GPUDrivenGraphFailureInjection::Binding ||
                !rasterResources.IsValid() ||
                rasterResources.GetLeaseVersion() != gpuSceneLease->version ||
                !pipelines->CreateGPUSceneRasterBindingSnapshot(
                    rasterResources, objectConstants, binding) ||
                !binding.IsReadyForBinding() ||
                binding.leaseVersion != gpuSceneLease->version ||
                binding.candidateBuffer.Get() != rasterResources.GetCandidates() ||
                binding.primitiveBuffer.Get() != rasterResources.GetPrimitives() ||
                binding.transformBuffer.Get() != rasterResources.GetTransforms())
            {
                preflightFailureStage =
                    GPUDrivenFrameFailureStage::GPUSceneRasterBinding;
                return false;
            }
            std::shared_ptr<const GPUSceneRasterBindingSnapshot> retainedBinding =
                std::make_shared<GPUSceneRasterBindingSnapshot>(std::move(binding));
            if (!retainedBinding->RetainSubmissionResources(*submissionBatch))
            {
                preflightFailureStage =
                    GPUDrivenFrameFailureStage::GPUSceneRasterBinding;
                return false;
            }
            out.owner = owner;
            out.recordedState = std::move(recordedState);
            out.binding = std::move(retainedBinding);
            out.leaseVersion = gpuSceneLease->version;
            return true;
        };
        if ((depthLanePlanned && !preflightGPUScenePass(
                 m_depthGPUCulling.get(), depthGPUScenePreflight)) ||
            (opaqueLanePlanned && !preflightGPUScenePass(
                 m_opaqueGPUCulling.get(), opaqueGPUScenePreflight)))
        {
            RVX_VERIFY(uploader->CancelCurrentGraphLease(),
                       "SceneRenderer: failed to cancel GPU-scene preflight lease");
            MarkGPUDrivenFrameFailure(diagnostics, preflightFailureStage);
            return;
        }
    }

    const auto addPass =
        [this,
         graph, &diagnostics,
         graphicsDomain,
         computeExecutionDomain,
         cullViewMatrix,
         cullProjectionMatrix,
         cullingStatsSink,
         gpuSceneCullingFailureSink,
         recordIdentity,
         &gpuSceneLease](
            const char* name,
            GPUCulling* owner,
            bool framePrepared,
            const GPUScenePassPreflight* gpuScenePreflight,
            GPUCullingGraphHandles& outHandles,
            std::shared_ptr<GPUCullingRecordedState>& outRecordedState,
            bool& outGPUSceneRegistered) -> bool
    {
        outGPUSceneRegistered = false;
        if (!framePrepared || owner == nullptr ||
            owner->GetInstanceCount() == 0)
        {
            return false;
        }

        const bool usesGPUScene = gpuScenePreflight != nullptr;
        if (owner == m_depthGPUCulling.get())
        {
            m_gpuDrivenTierExecutionTestProbe.depthActualTier = usesGPUScene
                ? GPUDrivenTier::GPUResidentScene
                : GPUDrivenTier::IndirectGrouped;
            m_gpuDrivenTierExecutionTestProbe.depthGPUSceneLeaseVersion =
                usesGPUScene ? gpuScenePreflight->leaseVersion : 0;
        }
        else if (owner == m_opaqueGPUCulling.get())
        {
            m_gpuDrivenTierExecutionTestProbe.opaqueActualTier = usesGPUScene
                ? GPUDrivenTier::GPUResidentScene
                : GPUDrivenTier::IndirectGrouped;
            m_gpuDrivenTierExecutionTestProbe.opaqueGPUSceneLeaseVersion =
                usesGPUScene ? gpuScenePreflight->leaseVersion : 0;
        }
        std::shared_ptr<GPUCullingRecordedState> recordedState;
        std::shared_ptr<const GPUSceneRasterBindingSnapshot> gpuSceneBinding;
        uint64 gpuSceneLeaseVersion = 0;
        if (usesGPUScene)
        {
            if (!gpuSceneLease || gpuScenePreflight->owner != owner ||
                !gpuScenePreflight->recordedState ||
                !gpuScenePreflight->binding)
            {
                MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::GPUSceneLeaseSeal);
                return false;
            }
            recordedState = gpuScenePreflight->recordedState;
            gpuSceneBinding = gpuScenePreflight->binding;
            gpuSceneLeaseVersion = gpuScenePreflight->leaseVersion;
        }
        else
        {
            const GPUCullingRecordingIdentity cullingIdentity{
                recordIdentity.graphIdentity,
                recordIdentity.graphRecordingGeneration,
                recordIdentity.frameSequence,
                recordIdentity.viewOrdinal,
                recordIdentity.recordEpoch};
            ++m_gpuDrivenTierExecutionTestProbe.tierOneSealAttempts;
            owner->PublishGPUSceneQualificationRequiredLane(
                GPUDrivenTier::IndirectGrouped);
            recordedState = owner->SealForGraph(cullingIdentity);
        }
        if (!recordedState || !recordedState->IsValid())
        {
            RVX_RENDER_WARN("SceneRenderer: failed to seal {} GPU culling inputs", name);
            MarkGPUDrivenFrameFailure(diagnostics, usesGPUScene
                    ? GPUDrivenFrameFailureStage::GPUSceneLeaseSeal
                    : GPUDrivenFrameFailureStage::Tier1Seal);
            return false;
        }

        const GPUCulling& recordedCulling = recordedState->GetCulling();
        if (!usesGPUScene &&
            recordedCulling.GetExecutionDecision().mode !=
                GPUCullingExecutionMode::GpuCompute)
        {
            // Graph records a slim GPU-only seal. A normal Tier 1 CPU
            // fallback would need the deliberately unsealed dense payload,
            // so reject the lane before any graph mutation instead.
            RVX_RENDER_WARN(
                "SceneRenderer: {} GPU culling lost compute execution before graph registration",
                name);
            MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::Tier1Seal);
            return false;
        }

        RHIBuffer* constantsBuffer = recordedCulling.GetCullingConstantsBuffer();
        RHIBuffer* instanceBuffer = usesGPUScene
            ? nullptr
            : recordedCulling.GetInstanceBuffer();
        RHIBuffer* gpuSceneCandidateBuffer = usesGPUScene
            ? recordedCulling.GetGPUSceneCandidateBuffer()
            : nullptr;
        RHIBuffer* instanceIndexBuffer = recordedCulling.GetInstanceIndexBuffer();
        RHIBuffer* visibilityBuffer = recordedCulling.GetVisibilityBuffer();
        RHIBuffer* visibleInstanceBuffer = recordedCulling.GetVisibleInstanceBuffer();
        RHIBuffer* indirectDrawBuffer = recordedCulling.GetIndirectBuffer();
        RHIBuffer* drawCountBuffer = recordedCulling.GetDrawCountBuffer();
        if (!constantsBuffer || !instanceIndexBuffer ||
            !visibilityBuffer || !visibleInstanceBuffer ||
            !indirectDrawBuffer || !drawCountBuffer ||
            (!usesGPUScene && !instanceBuffer) ||
            (usesGPUScene && !gpuSceneCandidateBuffer))
        {
            MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::PassRegistration);
            return false;
        }

        const GPUCullingAccessSnapshots& accessSnapshots =
            recordedState->GetAccessSnapshots();
        GPUDrivenCullPassData handles;
        handles.constants = graph->ImportBuffer(
            RHIBufferRef(constantsBuffer), accessSnapshots.constants);
        if (usesGPUScene)
        {
            handles.gpuSceneCandidates = graph->ImportBuffer(
                RHIBufferRef(gpuSceneCandidateBuffer), accessSnapshots.gpuSceneCandidates);
            handles.gpuSceneTables = gpuSceneLease->handles;
            handles.usesGPUScene = true;
        }
        else
        {
            handles.instances = graph->ImportBuffer(
                RHIBufferRef(instanceBuffer), accessSnapshots.instances);
        }
        handles.instanceIndices = graph->ImportBuffer(
            RHIBufferRef(instanceIndexBuffer), accessSnapshots.instanceIndices);
        handles.visibility = graph->ImportBuffer(
            RHIBufferRef(visibilityBuffer), accessSnapshots.visibility);
        handles.visibleInstances = graph->ImportBuffer(
            RHIBufferRef(visibleInstanceBuffer), accessSnapshots.visibleInstances);
        handles.indirectDraws = graph->ImportBuffer(
            RHIBufferRef(indirectDrawBuffer), accessSnapshots.indirectDraws);
        handles.drawCount = graph->ImportBuffer(
            RHIBufferRef(drawCountBuffer), accessSnapshots.drawCount);

        graph->SetExportAccess(
            handles.constants,
            MakeRHIAccessSnapshot(RHIResourceState::ConstantBuffer,
                                  RHIShaderStage::Compute,
                                  computeExecutionDomain));
        if (!usesGPUScene)
        {
            graph->SetExportAccess(
                handles.instances,
                MakeRHIAccessSnapshot(RHIResourceState::ShaderResource,
                                      RHIShaderStage::AllGraphics,
                                      graphicsDomain));
        }
        if (usesGPUScene)
        {
            graph->SetExportAccess(
                handles.gpuSceneCandidates,
                MakeRHIAccessSnapshot(RHIResourceState::ShaderResource,
                                      RHIShaderStage::Vertex,
                                      graphicsDomain));
        }
        graph->SetExportAccess(
            handles.instanceIndices,
            MakeRHIAccessSnapshot(RHIResourceState::ShaderResource,
                                  RHIShaderStage::Compute,
                                  computeExecutionDomain));
        graph->SetExportAccess(
            handles.visibility,
            MakeRHIAccessSnapshot(RHIResourceState::UnorderedAccess,
                                  RHIShaderStage::Compute,
                                  computeExecutionDomain));
        graph->SetExportAccess(
            handles.visibleInstances,
            MakeRHIAccessSnapshot(RHIResourceState::VertexBuffer,
                                  RHIShaderStage::Vertex,
                                  graphicsDomain));
        graph->SetExportAccess(
            handles.indirectDraws,
            MakeRHIAccessSnapshot(RHIResourceState::IndirectArgument,
                                  RHIShaderStage::None,
                                  graphicsDomain));
        graph->SetExportAccess(
            handles.drawCount,
            MakeRHIAccessSnapshot(RHIResourceState::IndirectArgument,
                                  RHIShaderStage::None,
                                  graphicsDomain));
        outHandles = {};
        outHandles.constants = handles.constants;
        outHandles.instances = handles.instances;
        outHandles.gpuSceneCandidates = handles.gpuSceneCandidates;
        if (usesGPUScene)
        {
            constexpr uint32 primitiveTableIndex =
                static_cast<uint32>(GPUSceneResidentTable::Primitives);
            constexpr uint32 transformTableIndex =
                static_cast<uint32>(GPUSceneResidentTable::Transforms);
            outHandles.gpuScenePrimitives = handles.gpuSceneTables[primitiveTableIndex];
            outHandles.gpuSceneTransforms = handles.gpuSceneTables[transformTableIndex];
            outHandles.gpuSceneRasterBinding = std::move(gpuSceneBinding);
            outHandles.gpuSceneLeaseVersion = gpuSceneLeaseVersion;
            outHandles.gpuSceneRasterEnabled = true;
        }
        outHandles.instanceIndices = handles.instanceIndices;
        outHandles.visibility = handles.visibility;
        outHandles.visibleInstances = handles.visibleInstances;
        outHandles.indirectDraws = handles.indirectDraws;
        outHandles.drawCount = handles.drawCount;
        outRecordedState = recordedState;
        outGPUSceneRegistered = usesGPUScene;

        if (usesGPUScene &&
            m_gpuDrivenGraphFailureInjection ==
                GPUDrivenGraphFailureInjection::PassRegistration)
        {
            MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::PassRegistration);
            return false;
        }
        ++m_gpuDrivenTierExecutionTestProbe.graphPassRegistrationAttempts;
        graph->AddPass<GPUDrivenCullPassData>(
            name,
            RenderGraphPassType::Compute,
            [handles, computeExecutionDomain](RenderGraphBuilder& builder,
                                               GPUDrivenCullPassData& data)
            {
                data = handles;
                data.constants = builder.Read(
                    data.constants,
                    MakeRHIAccessSnapshot(RHIResourceState::ConstantBuffer,
                                          RHIShaderStage::Compute,
                                          computeExecutionDomain));
                if (data.usesGPUScene)
                {
                    data.gpuSceneCandidates = builder.Read(
                        data.gpuSceneCandidates,
                        MakeRHIAccessSnapshot(RHIResourceState::ShaderResource,
                                              RHIShaderStage::Compute,
                                              computeExecutionDomain));
                    for (uint32 tableIndex = 0;
                         tableIndex < GPU_SCENE_RESIDENT_TABLE_COUNT;
                         ++tableIndex)
                    {
                        data.gpuSceneTables[tableIndex] = builder.Read(
                            data.gpuSceneTables[tableIndex],
                            MakeRHIAccessSnapshot(
                                RHIResourceState::ShaderResource,
                                RHIShaderStage::Compute,
                                computeExecutionDomain));
                    }
                }
                else
                {
                    data.instances = builder.Read(
                        data.instances,
                        MakeRHIAccessSnapshot(RHIResourceState::ShaderResource,
                                              RHIShaderStage::Compute,
                                              computeExecutionDomain));
                }
                data.instanceIndices = builder.Read(
                    data.instanceIndices,
                    MakeRHIAccessSnapshot(RHIResourceState::ShaderResource,
                                          RHIShaderStage::Compute,
                                          computeExecutionDomain));
                const RHIAccessSnapshot unorderedAccess = MakeRHIAccessSnapshot(
                    RHIResourceState::UnorderedAccess,
                    RHIShaderStage::Compute,
                    computeExecutionDomain);
                data.visibility = builder.Write(data.visibility, unorderedAccess);
                data.visibleInstances = builder.Write(
                    data.visibleInstances, unorderedAccess);
                data.indirectDraws = builder.Write(data.indirectDraws, unorderedAccess);
                data.drawCount = builder.Write(data.drawCount, unorderedAccess);
            },
            [recordedState,
             cullViewMatrix,
             cullProjectionMatrix,
             cullingStatsSink,
             gpuSceneCullingFailureSink,
             name,
             usesGPUScene](const GPUDrivenCullPassData&, RHICommandContext& ctx)
            {
                if (usesGPUScene)
                {
                    if (!recordedState->CullGPUScene(
                            ctx, cullViewMatrix, cullProjectionMatrix))
                    {
                        *gpuSceneCullingFailureSink = true;
                        RVX_RENDER_ERROR(
                            "SceneRenderer: {} GPU-scene culling command recording failed",
                            name);
                    }
                }
                else
                {
                    recordedState->Cull(ctx, cullViewMatrix, cullProjectionMatrix);
                }
                cullingStatsSink->graphPassRecorded = true;
                cullingStatsSink->executionDecisionAvailable = true;
                cullingStatsSink->executionDecision =
                    recordedState->GetCulling().GetExecutionDecision();
                cullingStatsSink->gpuExecutionRecorded =
                    cullingStatsSink->gpuExecutionRecorded ||
                    recordedState->GetCulling().WasGpuExecutionUsedLastCull();
                cullingStatsSink->fallbackUsed =
                    cullingStatsSink->fallbackUsed ||
                    recordedState->GetCulling().WasCpuFallbackUsedLastCull();
            });
        return true;
    };

    bool depthGPUSceneRegistered = false;
    const bool depthAdded = addPass("GPUDrivenDepthCull",
                                    m_depthGPUCulling.get(),
                                    m_depthGPUCullingFramePrepared,
                                    useGPUSceneTier && depthLanePlanned
                                        ? &depthGPUScenePreflight
                                        : nullptr,
                                    m_depthGPUCullingGraphHandles,
                                    m_depthGPUCullingRecordedState,
                                    depthGPUSceneRegistered);
    bool opaqueGPUSceneRegistered = false;
    const bool opaqueAdded = addPass("GPUDrivenOpaqueCull",
                                     m_opaqueGPUCulling.get(),
                                     m_opaqueGPUCullingFramePrepared,
                                     useGPUSceneTier && opaqueLanePlanned
                                         ? &opaqueGPUScenePreflight
                                         : nullptr,
                                     m_opaqueGPUCullingGraphHandles,
                                     m_opaqueGPUCullingRecordedState,
                                     opaqueGPUSceneRegistered);
    if ((depthLanePlanned && !depthAdded) ||
        (opaqueLanePlanned && !opaqueAdded))
    {
        if (gpuSceneLease && !depthAdded && !opaqueAdded &&
            uploader)
        {
            RVX_VERIFY(uploader->CancelCurrentGraphLease(),
                       "SceneRenderer: failed to cancel GPU-scene lease after pass registration failure");
        }
        MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::PassRegistration);
        return;
    }
    m_gpuDrivenCullingStats.graphPassAdded = depthAdded || opaqueAdded;
    m_gpuDrivenCullingStats.gpuCullingGraphPassCount =
        (depthAdded ? 1u : 0u) + (opaqueAdded ? 1u : 0u);
}

void GPUDrivenFrameOwner::PopulateRecordInputs(RenderPassRecordContext& passRecordContext) const
{
    const std::shared_ptr<std::atomic_bool> gpuSceneRasterRecordingFailure =
        m_gpuSceneRasterCommandRecordingFailed;
    const auto makeGPUDrivenInputs =
        [&passRecordContext,
         gpuSceneRasterRecordingFailure](
            const std::shared_ptr<GPUCullingRecordedState>& recordedState,
            const GPUCullingGraphHandles& handles)
    {
        RenderPassGPUDrivenInputs inputs;
        inputs.identity = passRecordContext.identity;
        inputs.recordedState = handles.IsValid() ? recordedState : nullptr;
        inputs.instances = handles.instances;
        inputs.gpuSceneCandidates = handles.gpuSceneCandidates;
        inputs.gpuScenePrimitives = handles.gpuScenePrimitives;
        inputs.gpuSceneTransforms = handles.gpuSceneTransforms;
        // GPU culling produces the compacted raster-instance indirection
        // stream. Graphics passes consume that stream directly at IA slot 6;
        // the identity stream remains a Direct-instancing owner resource.
        inputs.instanceIndices = handles.visibleInstances;
        inputs.indirectDraws = handles.indirectDraws;
        inputs.drawCount = handles.drawCount;
        inputs.gpuSceneRasterBinding = handles.gpuSceneRasterBinding;
        inputs.gpuSceneRecordingFailure =
            handles.gpuSceneRasterEnabled ? gpuSceneRasterRecordingFailure : nullptr;
        inputs.gpuSceneLeaseVersion = handles.gpuSceneLeaseVersion;
        inputs.gpuSceneRasterEnabled = handles.gpuSceneRasterEnabled;
        return inputs;
    };
    passRecordContext.depthGPUDriven = makeGPUDrivenInputs(
        m_depthGPUCullingRecordedState, m_depthGPUCullingGraphHandles);
    passRecordContext.opaqueGPUDriven = makeGPUDrivenInputs(
        m_opaqueGPUCullingRecordedState, m_opaqueGPUCullingGraphHandles);
}

void GPUDrivenFrameOwner::CommitGPUDrivenAccessSnapshots(
    RenderGraph* graph, RenderPolicyDiagnostics& diagnostics)
{
    if (!graph)
    {
        return;
    }
    const auto commit = [this, graph, &diagnostics](GPUCulling* owner,
                               const std::shared_ptr<GPUCullingRecordedState>& recordedState,
                               const GPUCullingGraphHandles& handles)
    {
        if (!recordedState || !handles.IsValid())
        {
            return;
        }
        GPUCullingAccessSnapshots snapshots;
        snapshots.constants = graph->GetRealizedAccess(handles.constants);
        snapshots.instances = handles.instances.IsValid()
            ? graph->GetRealizedAccess(handles.instances)
            : recordedState->GetAccessSnapshots().instances;
        snapshots.gpuSceneCandidates = handles.gpuSceneCandidates.IsValid()
            ? graph->GetRealizedAccess(handles.gpuSceneCandidates)
            : recordedState->GetAccessSnapshots().gpuSceneCandidates;
        snapshots.instanceIndices = graph->GetRealizedAccess(handles.instanceIndices);
        snapshots.visibility = graph->GetRealizedAccess(handles.visibility);
        snapshots.visibleInstances = graph->GetRealizedAccess(handles.visibleInstances);
        snapshots.indirectDraws = graph->GetRealizedAccess(handles.indirectDraws);
        snapshots.drawCount = graph->GetRealizedAccess(handles.drawCount);
        recordedState->CommitAccessSnapshots(snapshots);
        if (owner == nullptr ||
            !owner->CommitFrameSlotAccessSnapshots(
                recordedState->GetSourceFrameSlot(), snapshots))
        {
            RVX_RENDER_ERROR(
                "SceneRenderer: failed to publish GPU-culling access to source frame slot {}",
                recordedState->GetSourceFrameSlot());
            MarkGPUDrivenFrameFailure(diagnostics, GPUDrivenFrameFailureStage::AccessSnapshotCommit);
        }
    };
    commit(m_depthGPUCulling.get(),
           m_depthGPUCullingRecordedState,
           m_depthGPUCullingGraphHandles);
    commit(m_opaqueGPUCulling.get(),
           m_opaqueGPUCullingRecordedState,
           m_opaqueGPUCullingGraphHandles);
}

void GPUDrivenFrameOwner::MarkGPUDrivenFrameFailure(
    RenderPolicyDiagnostics& diagnostics, GPUDrivenFrameFailureStage stage) noexcept
{
    if (stage == GPUDrivenFrameFailureStage::None)
    {
        return;
    }
    if (m_gpuDrivenFrameFailureStage == GPUDrivenFrameFailureStage::None)
    {
        m_gpuDrivenFrameFailureStage = stage;
    }
    m_gpuDrivenFrameFailure = true;
    m_gpuDrivenTierExecutionTestProbe.frameFailed = true;
    if (!diagnostics.planAvailable)
    {
        return;
    }
    RenderFrameExecutionReport& report =
        diagnostics.executionReport;
    report.status = RenderExecutionStatus::Failed;
    for (RenderPassExecutionReport& passReport : report.passes)
    {
        passReport.status = RenderExecutionStatus::Failed;
        passReport.reason = RenderPolicyReason::UnexpectedRecordingFailure;
    }
}
} // namespace RVX
