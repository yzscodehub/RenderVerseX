#include "Passes/DirectDrawPacketBatchInternal.h"
#include "Render/Submission/RenderInstanceBatchPlan.h"
#include "Render/Visibility/RenderVisibility.h"
#include "Submission/RenderInstanceBatchPlanInternal.h"

#include <algorithm>
#include <tuple>
#include <unordered_map>

namespace RVX
{
namespace
{
    [[nodiscard]] bool HasFlag(RenderDrawFlags flags,
                               RenderDrawFlags flag) noexcept
    {
        return (static_cast<uint32>(flags) & static_cast<uint32>(flag)) != 0;
    }

    [[nodiscard]] RenderInstanceBatchKey MakeBatchKey(
        const DirectDrawPacket& direct) noexcept
    {
        return MakeRenderInstanceBatchKey(direct.packet, direct.layout);
    }

    [[nodiscard]] RenderInstanceBatchReason GetEligibilityReason(
        const DirectDrawPacket& direct) noexcept
    {
        const RenderDrawPacket& packet = direct.packet;
        if (packet.pass != RenderPassKind::Opaque &&
            packet.pass != RenderPassKind::Depth &&
            packet.pass != RenderPassKind::Shadow)
        {
            return packet.pass == RenderPassKind::Transparent
                ? RenderInstanceBatchReason::Transparent
                : RenderInstanceBatchReason::UnsupportedPass;
        }
        if (HasFlag(packet.flags, RenderDrawFlags::Transparent) ||
            packet.materialKey.materialMode == MaterialRenderMode::Transparent)
        {
            return RenderInstanceBatchReason::Transparent;
        }
        if (HasFlag(packet.flags, RenderDrawFlags::Skinned) ||
            packet.pipelineKey.skinned)
        {
            return RenderInstanceBatchReason::Skinned;
        }
        if (HasFlag(packet.flags, RenderDrawFlags::Masked) ||
            HasFlag(packet.flags, RenderDrawFlags::MissingMaterial) ||
            packet.pipelineKey.materialTransport ||
            packet.pipelineKey.materialVariant != MaterialPipelineVariant::Opaque ||
            packet.materialKey.materialMode != MaterialRenderMode::Opaque)
        {
            return RenderInstanceBatchReason::SpecialMaterial;
        }
        if (packet.arguments.indexCount == 0 ||
            packet.arguments.instanceCount != 1 ||
            packet.arguments.firstInstance != 0)
        {
            return RenderInstanceBatchReason::InvalidDrawArguments;
        }
        return RenderInstanceBatchReason::None;
    }

    [[nodiscard]] bool MemberLess(
        const RenderInstanceBatchMember& lhs,
        const RenderInstanceBatchMember& rhs,
        const DirectDrawPacketBatch& directBatch) noexcept
    {
        const DirectDrawPacket& lhsPacket =
            directBatch.packets[lhs.directPacketIndex];
        const DirectDrawPacket& rhsPacket =
            directBatch.packets[rhs.directPacketIndex];
        return MakeCanonicalRasterPacketOrderKey(
                   lhsPacket.packet,
                   lhsPacket.sourceOrdinal,
                   lhsPacket.sourcePacketIndex) <
               MakeCanonicalRasterPacketOrderKey(
                   rhsPacket.packet,
                   rhsPacket.sourceOrdinal,
                   rhsPacket.sourcePacketIndex);
    }
} // namespace

RenderInstanceBatchPlan BuildRenderInstanceBatchPlan(
    const DirectDrawPacketBatch& directBatch,
    RenderInstancingMode mode)
{
    RenderInstanceBatchPlan plan;
    plan.pass = directBatch.pass;
    plan.executedPacketCount = static_cast<uint32>(directBatch.packets.size());
    plan.submittedInstanceCount = plan.executedPacketCount;

    struct Candidate
    {
        RenderInstanceBatchKey key{};
        RenderInstanceBatchMember member{};
        RenderInstanceBatchReason reason = RenderInstanceBatchReason::None;
    };
    std::vector<Candidate> candidates;
    candidates.reserve(directBatch.packets.size());
    for (uint32 index = 0;
         index < static_cast<uint32>(directBatch.packets.size());
         ++index)
    {
        const DirectDrawPacket& direct = directBatch.packets[index];
        Candidate candidate;
        candidate.key = MakeBatchKey(direct);
        candidate.member = {direct.packetId, index};
        candidate.reason = mode == RenderInstancingMode::Disabled
            ? RenderInstanceBatchReason::ModeDisabled
            : GetEligibilityReason(direct);
        candidates.push_back(std::move(candidate));
    }

    const RenderDrawGroupKeyLess keyLess;
    std::sort(candidates.begin(), candidates.end(),
        [&keyLess, &directBatch](const Candidate& lhs, const Candidate& rhs)
        {
            if (keyLess(lhs.key, rhs.key))
            {
                return true;
            }
            if (keyLess(rhs.key, lhs.key))
            {
                return false;
            }
            if (lhs.reason != rhs.reason)
            {
                return static_cast<uint8>(lhs.reason) <
                       static_cast<uint8>(rhs.reason);
            }
            return MemberLess(lhs.member, rhs.member, directBatch);
        });

    for (const Candidate& candidate : candidates)
    {
        const bool eligible = candidate.reason == RenderInstanceBatchReason::None;
        if (eligible && !plan.batches.empty() &&
            plan.batches.back().reason == RenderInstanceBatchReason::None &&
            plan.batches.back().key == candidate.key)
        {
            plan.batches.back().members.push_back(candidate.member);
            continue;
        }

        RenderInstanceBatch batch;
        batch.key = candidate.key;
        batch.reason = candidate.reason;
        batch.members.push_back(candidate.member);
        plan.batches.push_back(std::move(batch));
    }

    std::sort(plan.batches.begin(), plan.batches.end(),
        [&directBatch](const RenderInstanceBatch& lhs,
                       const RenderInstanceBatch& rhs)
        {
            const DirectDrawPacket& lhsFirst =
                directBatch.packets[lhs.members.front().directPacketIndex];
            const DirectDrawPacket& rhsFirst =
                directBatch.packets[rhs.members.front().directPacketIndex];
            const CanonicalRasterGroupOrderKey lhsKey =
                MakeCanonicalRasterGroupOrderKey(
                    lhs.key,
                    lhsFirst.geometryAssetId,
                    lhsFirst.materialAssetId,
                    lhsFirst.geometryRasterOrderKey,
                    lhsFirst.materialRasterOrderKey);
            const CanonicalRasterGroupOrderKey rhsKey =
                MakeCanonicalRasterGroupOrderKey(
                    rhs.key,
                    rhsFirst.geometryAssetId,
                    rhsFirst.materialAssetId,
                    rhsFirst.geometryRasterOrderKey,
                    rhsFirst.materialRasterOrderKey);
            if (lhsKey != rhsKey)
            {
                return lhsKey < rhsKey;
            }
            return MakeCanonicalRasterPacketOrderKey(
                       lhsFirst.packet,
                       lhsFirst.sourceOrdinal,
                       lhsFirst.sourcePacketIndex) <
                   MakeCanonicalRasterPacketOrderKey(
                       rhsFirst.packet,
                       rhsFirst.sourceOrdinal,
                       rhsFirst.sourcePacketIndex);
        });

    uint32 nextInstance = 0;
    for (RenderInstanceBatch& batch : plan.batches)
    {
        std::sort(batch.members.begin(), batch.members.end(),
                  [&directBatch](const RenderInstanceBatchMember& lhs,
                                 const RenderInstanceBatchMember& rhs)
                  {
                      return MemberLess(lhs, rhs, directBatch);
                  });
        if (batch.reason == RenderInstanceBatchReason::None &&
            batch.members.size() > 1)
        {
            batch.instanced = true;
            batch.firstInstance = nextInstance;
            nextInstance += static_cast<uint32>(batch.members.size());
            ++plan.instancedBatchCount;
        }
        else if (batch.reason == RenderInstanceBatchReason::None)
        {
            batch.reason = RenderInstanceBatchReason::Singleton;
        }
    }
    plan.submittedDrawCount = static_cast<uint32>(plan.batches.size());
    return plan;
}

RenderInstanceBatchPlan BuildOrderedDeferredInstanceBatchPlan(
    const DirectDrawPacketBatch& directBatch, RenderInstancingMode mode)
{
    // Unlike the canonical full-view plan, this route must preserve the
    // original depth-tie order. Form runs in the visible projection itself.
    struct Run
    {
        RenderInstanceBatchKey key;
        RenderInstanceBatchReason reason;
        uint32 first;
        uint32 count = 1;
        bool selected = false;
    };
    RenderInstanceBatchPlan plan;
    plan.pass = directBatch.pass;
    plan.executedPacketCount = static_cast<uint32>(directBatch.packets.size());
    plan.submittedInstanceCount = plan.executedPacketCount;
    std::vector<Run> runs;
    runs.reserve(directBatch.packets.size());
    for (uint32 index = 0; index < plan.executedPacketCount; ++index)
    {
        const DirectDrawPacket& direct = directBatch.packets[index];
        const auto key = MakeBatchKey(direct);
        auto reason = GetEligibilityReason(direct);
        if (mode != RenderInstancingMode::Auto)
            reason = RenderInstanceBatchReason::ModeDisabled;
        else if (directBatch.pass != RenderPassKind::Opaque || key.pass != RenderPassKind::Opaque ||
                 !key.pipeline.materialPolicyValid || key.pipeline.materialTransport ||
                 key.pipeline.surfacePathEligibility != SurfacePathEligibility::DeferredOpaque)
            reason = RenderInstanceBatchReason::UnsupportedPass;

        if (reason == RenderInstanceBatchReason::None && !runs.empty() &&
            runs.back().reason == RenderInstanceBatchReason::None && runs.back().key == key)
            ++runs.back().count;
        else
            runs.push_back({key, reason, index});
    }

    // A resident stream owns one active segment per key. Choose the longest
    // run for that segment, breaking ties in favor of the first occurrence.
    // The map is never used to order draws.
    std::unordered_map<RenderInstanceBatchKey, size_t, RenderDrawGroupKeyHasher> longest;
    for (size_t i = 0; i < runs.size(); ++i)
    {
        Run& run = runs[i];
        if (run.count < 2)
            continue;
        auto [it, inserted] = longest.try_emplace(run.key, i);
        if (!inserted)
        {
            Run& earlier = runs[it->second];
            if (earlier.count >= run.count)
                continue;
            earlier.selected = false;
            it->second = i;
        }
        run.selected = true;
    }

    uint32 nextInstance = 0;
    plan.batches.reserve(runs.size());
    for (const Run& run : runs)
    {
        const uint32 drawSize = run.selected ? run.count : 1;
        for (uint32 start = run.first; start < run.first + run.count; start += drawSize)
        {
            auto& batch = plan.batches.emplace_back();
            batch.key = run.key;
            batch.instanced = run.selected;
            if (batch.instanced)
            {
                batch.firstInstance = nextInstance;
                nextInstance += drawSize;
                ++plan.instancedBatchCount;
            }
            else
            {
                batch.reason = run.reason == RenderInstanceBatchReason::None
                    ? RenderInstanceBatchReason::Singleton : run.reason;
            }
            batch.members.reserve(drawSize);
            for (uint32 index = start; index < start + drawSize; ++index)
                batch.members.push_back({directBatch.packets[index].packetId, index});
        }
    }
    plan.submittedDrawCount = static_cast<uint32>(plan.batches.size());
    return plan;
}

SceneRenderInstanceBatchPlans BuildSceneRenderInstanceBatchPlans(
    const RenderFrameExecutionPlan& framePlan,
    const SceneMeshPassPreparation& preparation,
    const RenderVisibilityResult& visibility,
    RenderInstancingMode mode)
{
    SceneRenderInstanceBatchPlans plans;
    const auto [depth, opaque, shadow] =
        BuildSceneDirectDrawPacketBatches(framePlan, preparation, visibility);
    if (depth.succeeded)
    {
        plans.depth = BuildRenderInstanceBatchPlan(depth.batch, mode);
        plans.depthValid = plans.depth.IsComplete();
    }
    if (opaque.succeeded)
    {
        plans.opaque = BuildRenderInstanceBatchPlan(opaque.batch, mode);
        plans.opaqueValid = plans.opaque.IsComplete();
    }
    if (shadow.succeeded)
    {
        plans.shadow = BuildRenderInstanceBatchPlan(shadow.batch, mode);
        plans.shadowValid = plans.shadow.IsComplete();
    }
    plans.structurallyValid = plans.depthValid && plans.opaqueValid &&
                              plans.shadowValid;
    return plans;
}
} // namespace RVX
