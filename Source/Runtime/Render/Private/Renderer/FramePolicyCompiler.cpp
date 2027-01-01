#include "Renderer/FramePolicyCompiler.h"

#include "Graph/RenderSetupRecorder.h"
#include "Passes/DirectDrawPacketBatchInternal.h"
#include "Render/Policy/RenderFramePlanCompiler.h"
#include "Renderer/FrameInstanceBatchCache.h"
#include "Renderer/SceneDrawPreparation.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <optional>
#include <utility>

namespace RVX
{
namespace
{
    void PopulatePlanMeasurement(RenderPolicyDiagnostics& diagnostics,
                                 const RenderViewDrawPlan& drawPlan)
    {
        RenderPolicyMeasurement& measurement = diagnostics.measurement;
        const RenderFrameExecutionPlan& plan = diagnostics.selectedPlan;
        measurement.frameSequence = plan.frameSequence;
        for (const RenderPassExecutionPlan& pass : plan.passes)
        {
            // These are pass-packet aggregates. Depth/Opaque can intentionally
            // represent the same source primitive in separate pass lanes.
            measurement.candidatePacketCount +=
                pass.partition.candidatePacketCount;
            measurement.drawGroupCount += pass.partition.drawGroupCount;
        }
        if (measurement.drawGroupCount != 0)
        {
            measurement.averageGroupOccupancy =
                static_cast<float64>(measurement.candidatePacketCount) /
                static_cast<float64>(measurement.drawGroupCount);
            measurement.averageGroupOccupancyAvailable = true;
        }
        // Cold compilation and static reissue both validate this exact draw plan.
        measurement.drawPlanHash = drawPlan.semanticHash;
        for (const RenderPassDrawPlan& pass : drawPlan.passes)
        {
            measurement.semanticPacketCount += pass.stats.semanticPacketCount;
            measurement.visiblePacketCount += pass.stats.visiblePacketCount;
            measurement.semanticPrimitiveCount +=
                pass.stats.candidatePrimitiveCount;
            measurement.visiblePrimitiveCount +=
                pass.stats.visiblePrimitiveCount;
            measurement.materialBindingCount +=
                pass.stats.materialBindingCount;
            measurement.uniqueMaterialCount += pass.stats.uniqueMaterialCount;
            measurement.semanticDrawGroupCount +=
                pass.stats.semanticDrawGroupCount;
        }
    }

    RenderPolicyReadiness ResolveGPUShaderReadiness(
        const GPUCullingExecutionDecision& decision)
    {
        switch (decision.fallbackReason)
        {
            case GPUCullingFallbackReason::ShaderFileMissing:
            case GPUCullingFallbackReason::ShaderCompilationFailed:
                return RenderPolicyReadiness::Unavailable;
            default:
                return RenderPolicyReadiness::Ready;
        }
    }

    RenderPolicyReadiness ResolveGPUBindingReadiness(
        const GPUCullingExecutionDecision& decision)
    {
        switch (decision.fallbackReason)
        {
            case GPUCullingFallbackReason::DescriptorSetLayoutCreationFailed:
            case GPUCullingFallbackReason::PipelineLayoutCreationFailed:
            case GPUCullingFallbackReason::DescriptorSetCreationFailed:
                return RenderPolicyReadiness::Unavailable;
            default:
                return RenderPolicyReadiness::Ready;
        }
    }

    RenderPolicyReadiness ResolveGPUResourceReadiness(
        const GPUCullingExecutionDecision& decision)
    {
        return decision.fallbackReason ==
                       GPUCullingFallbackReason::PipelineResourcesUnavailable
            ? RenderPolicyReadiness::Unavailable
            : RenderPolicyReadiness::Ready;
    }

    bool IsGPUImplementationAvailable(
        const GPUCullingExecutionDecision& decision)
    {
        return decision.fallbackReason != GPUCullingFallbackReason::DeviceMissing &&
               decision.fallbackReason !=
                   GPUCullingFallbackReason::ShaderBackendUnsupported;
    }

    RenderPassPolicyFacts MakeRenderPassPolicyFacts(
        RenderPassKind pass,
        FramePolicyPass renderPass,
        const MeshPassPacketStream& stream,
        const GPUCullingExecutionDecision& gpuExecution,
        bool gpuPassPipelineReady)
    {
        RenderPassPolicyFacts facts;
        facts.pass = pass;
        facts.requested = renderPass.requested;
        facts.supported = renderPass.supported;
        facts.directAllowed = facts.supported;
        facts.gpuDrivenAllowed = facts.supported &&
            (pass == RenderPassKind::Depth || pass == RenderPassKind::Opaque);
        facts.fixedCountIndirectAllowed = false;
        const RenderPolicyReadiness directReadiness = facts.supported
            ? RenderPolicyReadiness::Ready
            : RenderPolicyReadiness::Unavailable;
        facts.directShaderReadiness = directReadiness;
        facts.directPipelineReadiness = directReadiness;
        facts.directResourceReadiness = directReadiness;
        facts.gpuDrivenShaderReadiness =
            ResolveGPUShaderReadiness(gpuExecution);
        facts.gpuDrivenPipelineReadiness =
            gpuExecution.pipelineReady && gpuPassPipelineReady
            ? RenderPolicyReadiness::Ready
            : RenderPolicyReadiness::Unavailable;
        facts.gpuDrivenResourceReadiness =
            ResolveGPUResourceReadiness(gpuExecution);
        facts.inputPacketCount = stream.stats.inputPacketCount;
        facts.relevantPacketCount = stream.stats.relevantPacketCount;
        facts.candidatePacketCount = stream.stats.gpuCandidatePacketCount;
        facts.directPacketCount = stream.stats.directPacketCount;
        facts.skippedPacketCount = stream.stats.skippedPacketCount;
        facts.drawGroupCount = static_cast<uint32>(stream.groups.size());
        facts.workloadBeneficial = facts.candidatePacketCount != 0;
        return facts;
    }

    GPUDrivenPolicyReason ProjectLegacyPolicyReason(RenderPolicyReason reason)
    {
        switch (reason)
        {
            case RenderPolicyReason::None:
            case RenderPolicyReason::ForcedGPUDriven:
                return GPUDrivenPolicyReason::None;
            case RenderPolicyReason::InvalidRequest:
                return GPUDrivenPolicyReason::InvalidMode;
            case RenderPolicyReason::ForcedDirect:
                return GPUDrivenPolicyReason::ForcedDisabled;
            case RenderPolicyReason::BackendNotQualified:
                return GPUDrivenPolicyReason::BackendNotQualified;
            case RenderPolicyReason::QualificationInvalid:
                return GPUDrivenPolicyReason::QualificationInvalid;
            case RenderPolicyReason::PipelineUnavailable:
            case RenderPolicyReason::PipelinePending:
            case RenderPolicyReason::ShaderUnavailable:
            case RenderPolicyReason::ShaderPending:
            case RenderPolicyReason::BindingsUnavailable:
            case RenderPolicyReason::BindingsPending:
                return GPUDrivenPolicyReason::PipelineUnavailable;
            case RenderPolicyReason::CapabilityUnavailable:
                return GPUDrivenPolicyReason::IndirectDrawCountUnsupported;
            default:
                return GPUDrivenPolicyReason::PipelineUnavailable;
        }
    }

    // Compare the actual filtered order. Asset IDs and their order overrides
    // participate in group ordering and are absent from the packet signature.
    bool SameDirectPacket(const DirectDrawPacket& previous, const DirectDrawPacket& current) noexcept
    {
        RenderDrawPacketId expected = previous.packetId;
        expected.frameSequence = current.packetId.frameSequence;
        return expected == current.packetId &&
               previous.sourcePacketIndex == current.sourcePacketIndex &&
               previous.sourceOrdinal == current.sourceOrdinal &&
               previous.geometryAssetId == current.geometryAssetId &&
               previous.materialAssetId == current.materialAssetId &&
               previous.geometryRasterOrderKey == current.geometryRasterOrderKey &&
               previous.materialRasterOrderKey == current.materialRasterOrderKey &&
               previous.layout == current.layout && previous.packet == current.packet;
    }

    bool CompleteVisibility(const RenderVisibilityResult& a, const SceneMeshPassPreparation& streams)
    {
        const auto complete = [&a](RenderPassKind pass, size_t count)
        {
            const auto& facts = a.passes[static_cast<size_t>(pass)];
            return facts.pass == pass && facts.cpuVisibleBySourcePacket.size() == count &&
                   facts.sourcePacketKnown.size() == count &&
                   std::find(facts.sourcePacketKnown.begin(), facts.sourcePacketKnown.end(), 0) ==
                       facts.sourcePacketKnown.end();
        };
        return a.structurallyValid && complete(RenderPassKind::Depth, streams.depth.packets.size()) &&
               complete(RenderPassKind::Opaque, streams.opaque.packets.size()) &&
               complete(RenderPassKind::Transparent, streams.transparent.packets.size());
    }

    bool SameDirectBatchVisibility(const RenderVisibilityResult& a, const RenderVisibilityResult& b,
                                   const SceneMeshPassPreparation& streams, bool cameraOnly)
    {
        if (!a.structurallyValid || !b.structurallyValid ||
            a.evaluatedCullingMask != b.evaluatedCullingMask ||
            a.cpuVisibleObjectIndices != b.cpuVisibleObjectIndices ||
            a.coarseVisibleObjectIndices != b.coarseVisibleObjectIndices ||
            a.cpuVisibleObjectMask != b.cpuVisibleObjectMask ||
            a.coarseVisibleObjectMask != b.coarseVisibleObjectMask)
            return false;
        const auto& x = a.diagnostics;
        const auto& y = b.diagnostics;
        // A finalized forced-Direct view reports zero planned GPU packets.
        // A newly projected camera still reports all coarse raster candidates
        // until GPUDrivenFrameOwner applies this frame's plan. Accept only
        // that transition, with the actual masks and source lists checked below.
        if (x.gpuDeferredCandidateCount != y.gpuDeferredCandidateCount)
        {
            const auto depth = b.passes[static_cast<size_t>(RenderPassKind::Depth)].coarseCandidateIndices.size();
            const auto opaque = b.passes[static_cast<size_t>(RenderPassKind::Opaque)].coarseCandidateIndices.size();
            if (!cameraOnly || x.gpuDeferredCandidateCount != 0 ||
                depth != streams.depth.packets.size() || opaque != streams.opaque.packets.size() ||
                y.gpuDeferredCandidateCount != depth + opaque)
                return false;
        }
        if (x.sceneObjectCandidateCount != y.sceneObjectCandidateCount ||
            x.cpuVisibleObjectCount != y.cpuVisibleObjectCount ||
            x.passCandidateCount != y.passCandidateCount || x.invalidBoundsCount != y.invalidBoundsCount ||
            x.gpuReadbackPerformed != y.gpuReadbackPerformed ||
            x.occlusionRequested != y.occlusionRequested || x.occlusionAvailable != y.occlusionAvailable)
            return false;
        for (size_t i = 0; i < a.passes.size(); ++i)
        {
            const auto& left = a.passes[i];
            const auto& right = b.passes[i];
            if (left.pass != right.pass || left.coarseCandidateIndices != right.coarseCandidateIndices ||
                left.cpuVisibleBySourcePacket != right.cpuVisibleBySourcePacket ||
                left.sourcePacketKnown != right.sourcePacketKnown)
                return false;
        }
        // Equal truncated masks are not proof. Shadow has no camera mask.
        return CompleteVisibility(a, streams);
    }

    // Camera motion keeps frozen raster packets but updates their depths.
    // Transparent packets are freshly prepared and may change order.
    bool ReissueDirectPlan(RenderFrameExecutionPlan& plan,
                           const RenderPolicyResolution& resolution,
                           const SceneMeshPassPreparation& preparation,
                           const RenderViewDrawPlan& drawPlan,
                           const SceneMeshPassPreparation* previousView)
    {
        if (resolution.frameSequence <= 1 || plan.frameSequence != resolution.frameSequence - 1 ||
            resolution.viewPolicy.requestedMode != RenderGPUDrivenMode::ForceDisabled ||
            resolution.viewPolicy.selectedTier != GPUDrivenTier::Direct ||
            plan.viewOrdinal != resolution.viewOrdinal || plan.viewPolicy != resolution.viewPolicy ||
            plan.capabilities != resolution.capabilities || plan.qualification != resolution.qualification ||
            plan.passes.size() != resolution.canonicalPassDecisions.size() ||
            !ValidateRenderPolicyResolution(resolution))
            return false;

        const std::array streams{&preparation.depth, &preparation.opaque,
                                 &preparation.shadow, &preparation.transparent};
        if (plan.passes.size() != streams.size())
            return false;
        for (size_t i = 0; i < plan.passes.size(); ++i)
        {
            const auto& pass = plan.passes[i];
            const RenderPassPolicyDecision prior{
                pass.pass, pass.visibility, pass.preferredSubmission,
                pass.fallbackSubmission, pass.reason, pass.partition};
            if (prior != resolution.canonicalPassDecisions[i] || pass.gpuEligiblePackets.count != 0)
                return false;
            // Mirror CompilePass's source-ordered Direct and Skip lanes. A
            // disabled pass routes even otherwise relevant packets to Skip.
            const auto& stream = *streams[i];
            const MeshPassPacketStream* previous = nullptr;
            if (previousView)
            {
                const std::array oldStreams{&previousView->depth, &previousView->opaque,
                                            &previousView->shadow, &previousView->transparent};
                previous = oldStreams[i];
                if (previous->packets.size() != stream.packets.size() ||
                    (pass.pass == RenderPassKind::Transparent &&
                     (previous->stats.reasonCounts != stream.stats.reasonCounts ||
                      !ValidateMeshPassPacketStream(stream) || stream.stats.gpuCandidatePacketCount != 0)))
                    return false;
            }
            const bool allSkip = pass.directPackets.count == 0 &&
                                 pass.skippedPackets.count == stream.packets.size();
            if (!allSkip && pass.directPackets.count != stream.stats.relevantPacketCount)
                return false;
            uint64 direct = pass.directPackets.first;
            uint64 skipped = pass.skippedPackets.first;
            const uint64 directEnd = direct + pass.directPackets.count;
            const uint64 skippedEnd = skipped + pass.skippedPackets.count;
            if (directEnd > plan.packetReferences.size() || skippedEnd > plan.packetReferences.size())
                return false;
            for (uint32 index = 0; index < stream.packets.size(); ++index)
            {
                const auto& source = stream.packets[index];
                const bool skip = allSkip || source.disposition == MeshPassDisposition::Skip;
                auto& cursor = skip ? skipped : direct;
                if (cursor >= (skip ? skippedEnd : directEnd))
                    return false;
                auto& reference = plan.packetReferences[static_cast<size_t>(cursor++)];
                const auto signature = BuildRenderPreparedDrawPacketSignature(source);
                if (previous)
                {
                    const auto& old = previous->packets[index];
                    if (std::bit_cast<uint32>(reference.sourceSignature.viewDepth) !=
                        std::bit_cast<uint32>(old.viewDepth))
                        return false;
                    if (pass.pass == RenderPassKind::Transparent)
                    {
                        if (reference.sourceSignature != BuildRenderPreparedDrawPacketSignature(old) ||
                            reference.sourceOrdinal != old.sourceOrdinal)
                            return false;
                        reference.sourceSignature = signature;
                        reference.sourceOrdinal = source.sourceOrdinal;
                    }
                    else
                    {
                        if (old.geometryAssetId != source.geometryAssetId ||
                            old.materialAssetId != source.materialAssetId ||
                            old.geometryRasterOrderKey != source.geometryRasterOrderKey ||
                            old.materialRasterOrderKey != source.materialRasterOrderKey)
                            return false;
                        reference.sourceSignature.viewDepth = source.viewDepth;
                    }
                }
                if (reference.pass != pass.pass || source.packet.pass != pass.pass ||
                    reference.sourcePacketIndex != index || reference.sourceOrdinal != source.sourceOrdinal ||
                    reference.sourceSignature != signature ||
                    std::bit_cast<uint32>(reference.sourceSignature.viewDepth) !=
                        std::bit_cast<uint32>(source.viewDepth))
                    return false;
                reference.packetId = BuildRenderDrawPacketId(
                    resolution.frameSequence, resolution.viewOrdinal, pass.pass, index, source);
            }
            if (direct != directEnd || skipped != skippedEnd)
                return false;
        }
        plan.frameSequence = resolution.frameSequence;
        return ValidateRenderFrameExecutionPlanDrawParity(plan, drawPlan);
    }
} // namespace

void FrameInstanceBatchCache::Clear() noexcept
{
    m_priorDirect = {};
    m_partitionFrame = 0;
    m_plans = {};
    m_depth = {};
    m_opaque = {};
    m_shadow = {};
}

void FrameInstanceBatchCache::Prepare(
    const RenderFrameExecutionPlan& plan,
    const SceneMeshPassPreparation& preparation,
    const RenderVisibilityResult& visibility,
    RenderInstancingMode mode)
{
    m_partitionFrame = 0;
    // Ordinary callers always run the complete plan and stream checks.
    auto batches = BuildSceneDirectDrawPacketBatches(plan, preparation, visibility);
    const bool reuse = m_plans.structurallyValid && m_mode == mode && m_viewOrdinal == plan.viewOrdinal;
    m_plans.structurallyValid = false;
    const auto prepareLane = [&](Lane& prior, RenderInstanceBatchPlan& output,
                                 DirectDrawPacketBatchBuildResult& current,
                                 size_t passIndex, const char* reuseScope)
    {
        prior.fullOrder = {};
        if (!current.succeeded)
        {
            prior = {};
            output = {};
            return false;
        }

        // A successful materialization implies the complete canonical pass order.
        const auto& policy = plan.passes[passIndex];
        const auto& packets = current.batch.packets;
        const bool same = reuse && !packets.empty() &&
            prior.policy == policy && prior.direct.pass == current.batch.pass &&
            prior.direct.packets.size() == packets.size() &&
            std::equal(prior.direct.packets.begin(), prior.direct.packets.end(),
                       packets.begin(), SameDirectPacket);
        if (same)
        {
            const ScopedRenderSetupMeasurement measure(reuseScope);
            // Only this cache owns the editable plan. The order comparison proves
            // the member indices still address the same Direct packets.
            for (auto& batch : output.batches)
                for (auto& member : batch.members)
                    member.packetId = packets[member.directPacketIndex].packetId;
        }
        else
        {
            output = BuildRenderInstanceBatchPlan(current.batch, mode);
        }

        if (packets.empty() || !output.IsComplete())
        {
            prior = {};
        }
        else
        {
            prior.policy = policy;
            prior.direct = std::move(current.batch);
        }
        return output.IsComplete();
    };
    m_plans.depthValid = prepareLane(m_depth, m_plans.depth, batches.depth, 0, "Policy.ReuseDepthBatches");
    m_plans.opaqueValid = prepareLane(m_opaque, m_plans.opaque, batches.opaque, 1, "Policy.ReuseOpaqueBatches");
    m_plans.shadowValid = prepareLane(m_shadow, m_plans.shadow, batches.shadow, 2, "Policy.ReuseShadowBatches");
    m_plans.structurallyValid = m_plans.depthValid && m_plans.opaqueValid && m_plans.shadowValid;
    m_mode = mode;
    m_viewOrdinal = plan.viewOrdinal;
}

void FrameInstanceBatchCache::Lane::Project(
    const RenderFrameExecutionPlan& plan, const RenderPassExecutionPlan& pass,
    const MeshPassPacketStream& stream, const RenderVisibilityResult& visibility,
    RenderInstancingMode mode, RenderInstanceBatchPlan& output)
{
    policy = pass;
    direct.pass = pass.pass;
    const auto append = [&](const RenderDrawPacketReference& ref)
    {
        const auto& source = stream.packets[ref.sourcePacketIndex];
        direct.packets.push_back({source.packet, source.directLayout, source.geometryAssetId,
                                  source.materialAssetId, ref.sourcePacketIndex, ref.sourceOrdinal, ref.packetId,
                                  source.geometryRasterOrderKey, source.materialRasterOrderKey});
    };
    const auto refs = std::span(plan.packetReferences).subspan(pass.directPackets.first, pass.directPackets.count);
    if (fullOrder.pass != pass.pass)
    {
        direct.packets.clear();
        direct.packets.reserve(refs.size());
        for (const auto& ref : refs)
            append(ref);
        fullOrder = BuildRenderInstanceBatchPlan(direct, mode);
    }
    direct.packets.clear();
    visibleIndices.resize(refs.size());
    for (size_t i = 0; i < refs.size(); ++i)
    {
        const auto& ref = refs[i];
        visibleIndices[i] = RVX_INVALID_INDEX;
        if (!visibility.IsDirectPacketVisible(pass.pass, ref.sourcePacketIndex))
            continue;
        visibleIndices[i] = static_cast<uint32>(direct.packets.size());
        append(ref);
    }

    // Filtering preserves member order. A different first member can change
    // the canonical group order, including the asset-ID and packet tie breaks.
    size_t count = 0;
    uint32 nextInstance = 0;
    output.instancedBatchCount = 0;
    bool leaderChanged = false;
    for (const auto& group : fullOrder.batches)
    {
        RenderInstanceBatch* batch = nullptr;
        for (const auto& member : group.members)
        {
            const uint32 index = visibleIndices[member.directPacketIndex];
            if (index == RVX_INVALID_INDEX)
                continue;
            if (!batch)
            {
                leaderChanged |= &member != &group.members.front();
                if (count == output.batches.size())
                    output.batches.emplace_back();
                batch = &output.batches[count++];
                batch->key = group.key;
                batch->members.clear();
            }
            batch->members.push_back({direct.packets[index].packetId, index});
        }
        if (!batch)
            continue;
        batch->instanced = batch->members.size() > 1;
        batch->reason = group.instanced && !batch->instanced ? RenderInstanceBatchReason::Singleton : group.reason;
        batch->firstInstance = batch->instanced ? nextInstance : 0;
        if (batch->instanced)
        {
            ++output.instancedBatchCount;
            nextInstance += static_cast<uint32>(batch->members.size());
        }
    }
    output.batches.resize(count);
    output.executedPacketCount = output.submittedInstanceCount = static_cast<uint32>(direct.packets.size());
    output.submittedDrawCount = static_cast<uint32>(count);
    if (leaderChanged)
    {
        const auto key = [&](const RenderInstanceBatch& batch)
        {
            const auto& first = direct.packets[batch.members.front().directPacketIndex];
            return std::pair{MakeCanonicalRasterGroupOrderKey(batch.key, first.geometryAssetId, first.materialAssetId,
                                                              first.geometryRasterOrderKey, first.materialRasterOrderKey),
                             MakeCanonicalRasterPacketOrderKey(first.packet, first.sourceOrdinal, first.sourcePacketIndex)};
        };
        if (!std::is_sorted(output.batches.begin(), output.batches.end(),
                            [&](const auto& a, const auto& b) { return key(a) < key(b); }))
            output = BuildRenderInstanceBatchPlan(direct, mode);
    }
}

bool FrameInstanceBatchCache::ReissuePartitions(
    const RenderFrameExecutionPlan& plan, const RenderVisibilityResult& visibility,
    const SceneMeshPassPreparation* changedView)
{
    const auto refresh = [&](Lane& lane, RenderInstanceBatchPlan& output, size_t index)
    {
        const auto& policy = plan.passes[index];
        auto& packets = lane.direct.packets;
        if (output.pass != policy.pass || !output.IsComplete() ||
            output.executedPacketCount != packets.size() ||
            (!packets.empty() && (lane.policy != policy || lane.direct.pass != policy.pass)))
            return false;

        if (changedView && policy.pass != RenderPassKind::Shadow)
        {
            lane.Project(plan, policy, index == 0 ? changedView->depth : changedView->opaque,
                         visibility, m_mode, output);
            return true;
        }

        // ReissueDirectPlan already proved source order, signatures and range
        // coverage. Map each visible packet to its newly issued identity.
        size_t visible = 0;
        for (uint32 i = 0; i < policy.directPackets.count; ++i)
        {
            const auto& ref = plan.packetReferences[policy.directPackets.first + i];
            if (policy.pass != RenderPassKind::Shadow &&
                !visibility.IsDirectPacketVisible(policy.pass, ref.sourcePacketIndex))
                continue;
            if (visible == packets.size() || packets[visible].sourcePacketIndex != ref.sourcePacketIndex)
                return false;
            packets[visible++].packetId = ref.packetId;
        }
        if (visible != packets.size())
            return false;
        size_t members = 0;
        for (auto& batch : output.batches)
            for (auto& member : batch.members)
            {
                if (member.directPacketIndex >= packets.size())
                    return false;
                const auto& current = packets[member.directPacketIndex].packetId;
                if (member.packetId.frameSequence != m_partitionFrame ||
                    member.packetId.sourcePacketIndex != current.sourcePacketIndex)
                    return false;
                member.packetId = current;
                ++members;
            }
        return members == packets.size();
    };
    return refresh(m_depth, m_plans.depth, 0) && refresh(m_opaque, m_plans.opaque, 1) &&
           refresh(m_shadow, m_plans.shadow, 2);
}

struct DirectReissueAttempt
{
    RenderFrameExecutionPlan& plan;
    const SceneMeshPassPreparation* previousView = nullptr;
    bool succeeded = false;
};

static RenderPolicyDiagnostics CompilePolicy(
    const FramePolicyInput& frame,
    const SceneMeshPassPreparation& preparation,
    const RenderViewDrawPlan& drawPlan,
    DirectReissueAttempt* prior = nullptr)
{
    RenderPolicyDiagnostics diagnostics;
    diagnostics.requestAvailable = true;
    diagnostics.request = frame.request;

    RenderPolicyResolverInput input;
    input.request = frame.request;
    input.viewOrdinal = frame.viewOrdinal;
    input.capabilities = frame.capabilities;
    input.qualification = frame.qualification;
    input.passes = {
        MakeRenderPassPolicyFacts(RenderPassKind::Depth, frame.depth.pass,
            preparation.depth, frame.depth.execution, frame.depth.rasterPipelineReady),
        MakeRenderPassPolicyFacts(RenderPassKind::Opaque, frame.opaque.pass,
            preparation.opaque, frame.opaque.execution, frame.opaque.rasterPipelineReady),
        MakeRenderPassPolicyFacts(RenderPassKind::Shadow, frame.shadow,
            preparation.shadow, {}, false),
        MakeRenderPassPolicyFacts(RenderPassKind::Transparent, frame.transparent,
            preparation.transparent, {}, false),
    };

    struct GPUDrivenLaneFacts
    {
        const RenderPassPolicyFacts& passFacts;
        const FramePolicyLane& probe;
    };
    const std::array<GPUDrivenLaneFacts, 2> gpuDrivenLanes = {{
        {input.passes[0], frame.depth},
        {input.passes[1], frame.opaque},
    }};
    // A missing owner for one pass must not disable a usable sibling lane.
    const auto isRelevantTierOneLane = [](const GPUDrivenLaneFacts& lane)
    {
        return lane.passFacts.requested &&
               lane.passFacts.supported && lane.passFacts.gpuDrivenAllowed &&
               lane.passFacts.candidatePacketCount != 0;
    };
    const auto resolveAnyRelevantLane =
        [&gpuDrivenLanes, &isRelevantTierOneLane](auto&& resolver)
    {
        bool hasRelevantLane = false;
        bool hasPendingLane = false;
        for (const GPUDrivenLaneFacts& lane : gpuDrivenLanes)
        {
            if (!isRelevantTierOneLane(lane))
            {
                continue;
            }
            hasRelevantLane = true;
            const RenderPolicyReadiness readiness = lane.probe.ownerAvailable
                ? resolver(lane)
                : RenderPolicyReadiness::Unavailable;
            if (readiness == RenderPolicyReadiness::Ready)
            {
                return RenderPolicyReadiness::Ready;
            }
            hasPendingLane |= readiness == RenderPolicyReadiness::Pending;
        }
        return hasRelevantLane && hasPendingLane
            ? RenderPolicyReadiness::Pending
            : RenderPolicyReadiness::Unavailable;
    };
    const auto isTierOneImplementationAvailable =
        [&gpuDrivenLanes, &isRelevantTierOneLane]()
    {
        for (const GPUDrivenLaneFacts& lane : gpuDrivenLanes)
        {
            if (isRelevantTierOneLane(lane) && lane.probe.ownerAvailable &&
                IsGPUImplementationAvailable(lane.probe.execution))
            {
                return true;
            }
        }
        return false;
    };

    input.view.rendererAllowsGPUDriven = true;
    input.view.viewAllowsGPUDriven = true;
    input.view.implementationAvailable = isTierOneImplementationAvailable();
    input.view.requestedVisibility = frame.distanceCulling
        ? RenderVisibilityMode::GpuFrustumAndDistance
        : RenderVisibilityMode::GpuFrustum;
    input.view.visibilityShaderReadiness = resolveAnyRelevantLane(
        [](const GPUDrivenLaneFacts& lane)
        {
            return lane.passFacts.gpuDrivenShaderReadiness;
        });
    input.view.visibilityPipelineReadiness = resolveAnyRelevantLane(
        [](const GPUDrivenLaneFacts& lane)
        {
            return lane.passFacts.gpuDrivenPipelineReadiness;
        });
    input.view.sharedResourceReadiness = resolveAnyRelevantLane(
        [](const GPUDrivenLaneFacts& lane)
        {
            return lane.passFacts.gpuDrivenResourceReadiness;
        });
    input.view.requiredBindingReadiness = resolveAnyRelevantLane(
        [](const GPUDrivenLaneFacts& lane)
        {
            return ResolveGPUBindingReadiness(lane.probe.execution);
        });

    // A resident view needs every potential GPU lane to be ready.
    const auto isPotentialGPUSceneLane =
        [&isRelevantTierOneLane](const GPUDrivenLaneFacts& lane)
    {
        return isRelevantTierOneLane(lane) && lane.probe.ownerAvailable &&
               IsGPUImplementationAvailable(lane.probe.execution) &&
               lane.passFacts.gpuDrivenShaderReadiness ==
                   RenderPolicyReadiness::Ready &&
               lane.passFacts.gpuDrivenPipelineReadiness ==
                   RenderPolicyReadiness::Ready &&
               lane.passFacts.gpuDrivenResourceReadiness ==
                   RenderPolicyReadiness::Ready;
    };
    bool hasPotentialGPUSceneLane = false;
    bool allPotentialGPUSceneOwnersReady = true;
    bool allPotentialGPUSceneBindingsReady = true;
    for (const GPUDrivenLaneFacts& lane : gpuDrivenLanes)
    {
        if (!isPotentialGPUSceneLane(lane))
        {
            continue;
        }
        hasPotentialGPUSceneLane = true;
        allPotentialGPUSceneOwnersReady &= lane.probe.gpuSceneReady;
        allPotentialGPUSceneBindingsReady &=
            ResolveGPUBindingReadiness(lane.probe.execution) ==
                RenderPolicyReadiness::Ready;
    }
    const bool gpuSceneImplementationAvailable =
        hasPotentialGPUSceneLane && frame.gpuSceneAvailable;
    input.gpuResidentScene.requiredResidentVersion = frame.requiredResidentVersion;
    input.gpuResidentScene.implementationReadiness = gpuSceneImplementationAvailable
        ? RenderPolicyReadiness::Ready
        : RenderPolicyReadiness::Unavailable;
    input.gpuResidentScene.shaderReadiness =
        gpuSceneImplementationAvailable && allPotentialGPUSceneOwnersReady
        ? RenderPolicyReadiness::Ready
        : RenderPolicyReadiness::Unavailable;
    input.gpuResidentScene.pipelineReadiness =
        gpuSceneImplementationAvailable && frame.gpuSceneRasterReady
            ? RenderPolicyReadiness::Ready
            : RenderPolicyReadiness::Unavailable;
    input.gpuResidentScene.bindingReadiness =
        gpuSceneImplementationAvailable && allPotentialGPUSceneBindingsReady
        ? RenderPolicyReadiness::Ready
        : RenderPolicyReadiness::Unavailable;
    input.gpuResidentScene.resourceReadiness = frame.residentReadiness;

    diagnostics.measurement.frameSequence =
        input.request.frameSequence;
    std::optional<ScopedRenderSetupMeasurement> measurement;
    measurement.emplace("Policy.ResolveAndCompile");
    const auto planStart = std::chrono::steady_clock::now();
    const RenderPolicyResolution resolution = ResolveRenderPolicy(input);
    RenderFramePlanCompileResult compiled;
    if (prior)
    {
        const ScopedRenderSetupMeasurement attempt("Policy.TryReissueDirectPlan");
        if (ReissueDirectPlan(prior->plan, resolution, preparation, drawPlan, prior->previousView))
        {
            prior->succeeded = true;
            compiled.succeeded = true;
            compiled.reason = RenderPolicyReason::None;
            compiled.plan = std::move(prior->plan);
        }
    }
    if (!compiled.succeeded)
    {
        const ScopedRenderSetupMeasurement cold(
            prior ? "Policy.ReissueMissCompile" : "Policy.CompileFreshPlan");
        compiled = CompileRenderFrameExecutionPlan(resolution, preparation, drawPlan);
    }
    diagnostics.measurement.planCpuNanoseconds =
        static_cast<uint64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - planStart).count());
    diagnostics.measurement.planCpuTimingAvailable = true;
    if (compiled.succeeded)
    {
        diagnostics.planAvailable = true;
        diagnostics.selectedPlan = std::move(compiled.plan);
        const RenderFrameExecutionPlan& plan = diagnostics.selectedPlan;
        measurement.reset();
        diagnostics.executionReport.frameSequence =
            plan.frameSequence;
        diagnostics.executionReport.executedTier =
            plan.viewPolicy.selectedTier;
        diagnostics.executionReport.tierFallbackReason =
            RenderPolicyReason::None;
        diagnostics.executionReport.passes.reserve(plan.passes.size());
        for (const RenderPassExecutionPlan& passPlan : plan.passes)
        {
            RenderPassExecutionReport report;
            report.pass = passPlan.pass;
            report.executedVisibility = passPlan.visibility;
            report.gpuDrivenLane.packetRange = passPlan.gpuEligiblePackets;
            report.gpuDrivenLane.submission = passPlan.preferredSubmission;
            report.directLane.packetRange = passPlan.directPackets;
            report.directLane.submission = passPlan.fallbackSubmission;
            report.skippedPacketCount = passPlan.partition.skippedPacketCount;
            report.reason = passPlan.reason;
            diagnostics.executionReport.passes.push_back(report);
        }
        PopulatePlanMeasurement(diagnostics, drawPlan);
    }
    return diagnostics;
}

FramePolicyResult FramePolicyCompiler::Compile(
    const FramePolicyInput& frame,
    const SceneMeshPassPreparation& preparation,
    const RenderViewDrawPlan& drawPlan,
    const RenderVisibilityResult& visibility)
{
    FramePolicyResult result;
    result.diagnostics = CompilePolicy(frame, preparation, drawPlan);
    if (result.diagnostics.planAvailable)
    {
        const ScopedRenderSetupMeasurement measure("Policy.PrepareInstanceBatches");
        result.instanceBatches = BuildSceneRenderInstanceBatchPlans(
            result.diagnostics.selectedPlan, preparation, visibility, frame.instancingMode);
    }
    return result;
}

RenderPolicyDiagnostics FramePolicyCompiler::Compile(
    const FramePolicyInput& frame,
    const SceneMeshPassPreparation& preparation,
    const RenderViewDrawPlan& drawPlan,
    const RenderVisibilityResult& visibility,
    FrameInstanceBatchCache& cache)
{
    cache.m_priorDirect = {};
    auto diagnostics = CompilePolicy(frame, preparation, drawPlan);
    if (diagnostics.planAvailable)
    {
        const ScopedRenderSetupMeasurement measure("Policy.PrepareInstanceBatches");
        cache.Prepare(diagnostics.selectedPlan, preparation, visibility, frame.instancingMode);
    }
    else
    {
        cache.Clear();
    }
    return diagnostics;
}

RenderPolicyDiagnostics FramePolicyCompiler::Compile(
    const FramePolicyInput& frame, const PreparedSceneDraws& draws, FrameInstanceBatchCache& cache)
{
    auto prior = std::exchange(cache.m_priorDirect, {});
    const auto& preparation = draws.GetMeshPassPreparation();
    const bool cameraOnly = draws.reusedCameraIndependentPackets && prior.draws &&
        draws.GetImmutablePacketSource() &&
        draws.GetImmutablePacketSource() == prior.draws->GetImmutablePacketSource();
    const bool eligible = draws.hasPreparedVisibility &&
        draws.drawPlanBuildCode == RenderDrawPlanBuildCode::Built && prior.draws &&
        prior.draws->hasPreparedVisibility && prior.draws->drawPlanBuildCode == RenderDrawPlanBuildCode::Built &&
        prior.draws->drawPlan.frameSequence == prior.plan.frameSequence &&
        (cameraOnly || (draws.reusedStaticPreparation &&
                        &prior.draws->GetMeshPassPreparation() == &preparation)) &&
        cache.m_mode == frame.instancingMode && cache.m_plans.structurallyValid;
    DirectReissueAttempt attempt{prior.plan, cameraOnly ? &prior.draws->GetMeshPassPreparation() : nullptr};
    auto diagnostics = CompilePolicy(frame, preparation, draws.drawPlan, eligible ? &attempt : nullptr);
    if (!diagnostics.planAvailable)
    {
        cache.Clear();
        return diagnostics;
    }
    const ScopedRenderSetupMeasurement measure("Policy.PrepareInstanceBatches");
    const auto& plan = diagnostics.selectedPlan;
    bool reused = false;
    if (attempt.succeeded && cache.m_partitionFrame == plan.frameSequence - 1 &&
        cache.m_viewOrdinal == plan.viewOrdinal)
    {
        if (SameDirectBatchVisibility(prior.draws->visibility, draws.visibility, preparation, cameraOnly))
        {
            const ScopedRenderSetupMeasurement hit("Policy.ReissueInstanceBatches");
            reused = cache.ReissuePartitions(plan, draws.visibility);
        }
        else if (cameraOnly && CompleteVisibility(draws.visibility, preparation) &&
                 CompleteVisibility(prior.draws->visibility, *attempt.previousView))
        {
            const ScopedRenderSetupMeasurement rebuild("Policy.RebuildInstanceBatches");
            const ScopedRenderSetupMeasurement project("Policy.ProjectCameraBatches");
            reused = cache.ReissuePartitions(plan, draws.visibility, &preparation);
        }
    }
    if (!reused)
    {
        const ScopedRenderSetupMeasurement rebuild("Policy.RebuildInstanceBatches");
        // A mismatch may have been detected after an earlier lane refreshed.
        // Never publish or incrementally reuse a partially rewritten partition.
        if (attempt.succeeded)
            cache.Clear();
        cache.Prepare(plan, preparation, draws.visibility, frame.instancingMode);
    }
    cache.m_partitionFrame = cache.m_plans.structurallyValid ? plan.frameSequence : 0;
    return diagnostics;
}

GPUDrivenPolicyDecision FramePolicyCompiler::Project(
    const RenderPolicyDiagnostics& diagnostics) noexcept
{
    bool depthGPU = false;
    bool opaqueGPU = false;
    GPUDrivenPolicyDecision decision{};
    decision.requestedMode = diagnostics.request.gpuDrivenMode;

    if (diagnostics.planAvailable)
    {
        const RenderFrameExecutionPlan& plan =
            diagnostics.selectedPlan;
        for (const RenderPassExecutionPlan& pass : plan.passes)
        {
            const bool gpu = pass.partition.gpuDrivenPacketCount != 0;
            depthGPU |= pass.pass == RenderPassKind::Depth && gpu;
            opaqueGPU |= pass.pass == RenderPassKind::Opaque && gpu;
        }
        decision.reason =
            ProjectLegacyPolicyReason(plan.viewPolicy.reason);
        decision.qualificationLevel =
            plan.qualification.level;
        decision.qualificationRevision =
            plan.qualification.revision;
        decision.passedQualificationGateMask =
            plan.qualification.passedGateMask;
        decision.requiredQualificationGateMask =
            plan.qualification.requiredGateMask;
        decision.missingQualificationGateMask =
            plan.qualification.requiredGateMask &
            ~plan.qualification.passedGateMask;
        decision.backendQualified =
            plan.qualification.level ==
            GPUDrivenQualificationLevel::Qualified;
        decision.capabilitiesReady =
            plan.capabilities.supportsComputeVisibility &&
            plan.capabilities.supportsDescriptorResourceBindings &&
            plan.capabilities.indexedIndirectExecution.supportsCountBuffer;
        decision.pipelineReady = depthGPU || opaqueGPU;
    }

    decision.enabled = depthGPU || opaqueGPU;
    return decision;
}
} // namespace RVX
