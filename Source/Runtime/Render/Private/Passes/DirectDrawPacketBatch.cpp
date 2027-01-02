#include "Passes/DirectDrawPacketBatchInternal.h"
#include "Render/Passes/DirectDrawPacketBatch.h"
#include "Render/Policy/RenderFramePlanCompiler.h"
#include "Render/Visibility/RenderVisibility.h"

#include <array>
#include <cstdint>
#include <utility>

namespace RVX
{
namespace
{
    constexpr std::array<RenderPassKind, 4> kCanonicalPassOrder = {
        RenderPassKind::Depth,
        RenderPassKind::Opaque,
        RenderPassKind::Shadow,
        RenderPassKind::Transparent,
    };

    [[nodiscard]] bool IsValidDirectLayout(
        const RenderSubmissionLayout& layout) noexcept
    {
        const uint32 streams = static_cast<uint32>(layout.vertexStreams);
        const uint32 instanceIndex = static_cast<uint32>(
            MeshPassVertexStreams::InstanceIndex);
        const uint32 position = static_cast<uint32>(
            MeshPassVertexStreams::Position);
        return layout.primitiveDataBinding ==
               PrimitiveDataBinding::PerDrawConstants &&
               (streams & instanceIndex) == 0 &&
               (streams & position) != 0;
    }

    [[nodiscard]] bool IsCanonicalPass(RenderPassKind pass) noexcept
    {
        for (RenderPassKind canonical : kCanonicalPassOrder)
        {
            if (canonical == pass)
            {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] const RenderPassExecutionPlan* FindPassPlan(
        const RenderFrameExecutionPlan& plan,
        RenderPassKind pass) noexcept
    {
        for (const RenderPassExecutionPlan& candidate : plan.passes)
        {
            if (candidate.pass == pass)
            {
                return &candidate;
            }
        }
        return nullptr;
    }

    [[nodiscard]] bool IsCanonicalPlan(
        const RenderFrameExecutionPlan& plan) noexcept
    {
        if (plan.passes.size() != kCanonicalPassOrder.size())
        {
            return false;
        }
        for (size_t index = 0; index < kCanonicalPassOrder.size(); ++index)
        {
            if (plan.passes[index].pass != kCanonicalPassOrder[index])
            {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool IsRangeInBounds(
        DrawPacketRange range,
        size_t size) noexcept
    {
        return static_cast<uint64>(range.first) + range.count <= size;
    }

    // Only after ValidateRenderFrameExecutionPlan in this call. It checks
    // every packet ID against its signature and frame, and establishes exact
    // source-index coverage across all three ranges. Bind that signature to
    // the current stream without building another ID, signature or bitmap.
    [[nodiscard]] bool MatchesValidatedReference(
        const RenderDrawPacketReference& reference,
        const MeshPassProcessorResult& source) noexcept
    {
        // Decomposition also makes added signature fields a compile error.
        const auto& [disposition, reason, packet, groupKey, directLayout,
                     sourceOrdinal, viewDepth, classificationIndex] = reference.sourceSignature;
        return disposition == source.disposition && reason == source.reason &&
               packet == source.packet && groupKey == source.groupKey &&
               directLayout == source.directLayout &&
               sourceOrdinal == source.sourceOrdinal && viewDepth == source.viewDepth &&
               classificationIndex == source.classificationIndex;
    }

    enum class PacketPlanShape : uint8
    {
        Invalid = 0,
        Hybrid,
        GPUWithDirectSkipped,
        AllDirect,
        AllSkip,
    };

    [[nodiscard]] PacketPlanShape ClassifyPacketPlanShape(
        const RenderPassExecutionPlan& passPlan,
        const MeshPassPacketStream& stream) noexcept
    {
        const uint32 candidates = stream.stats.gpuCandidatePacketCount;
        const uint32 direct = stream.stats.directPacketCount;
        const uint32 skipped = stream.stats.skippedPacketCount;
        const RenderPacketPartitionSummary& partition = passPlan.partition;
        if (candidates != 0 &&
            partition.gpuDrivenPacketCount == candidates &&
            partition.directPacketCount == direct &&
            partition.skippedPacketCount == skipped)
        {
            return PacketPlanShape::Hybrid;
        }
        if (candidates != 0 &&
            partition.gpuDrivenPacketCount == candidates &&
            partition.directPacketCount == 0 &&
            partition.skippedPacketCount == skipped + direct)
        {
            return PacketPlanShape::GPUWithDirectSkipped;
        }
        if (partition.gpuDrivenPacketCount == 0 &&
            partition.directPacketCount == candidates + direct &&
            partition.skippedPacketCount == skipped)
        {
            return PacketPlanShape::AllDirect;
        }
        if (partition.gpuDrivenPacketCount == 0 &&
            partition.directPacketCount == 0 &&
            partition.skippedPacketCount == partition.inputPacketCount)
        {
            return PacketPlanShape::AllSkip;
        }
        return PacketPlanShape::Invalid;
    }
} // namespace

static DirectDrawPacketBatchBuildResult MaterializeDirectStream(
    const RenderFrameExecutionPlan& plan,
    RenderPassKind pass,
    const MeshPassPacketStream& stream,
    const RenderVisibilityResult* visibility)
{
    DirectDrawPacketBatchBuildResult result;
    const RenderPassExecutionPlan* passPlan = FindPassPlan(plan, pass);
    const PacketPlanShape shape = passPlan != nullptr
        ? ClassifyPacketPlanShape(*passPlan, stream)
        : PacketPlanShape::Invalid;
    const uint32 directCount = passPlan != nullptr ? passPlan->directPackets.count : 0u;

    if (passPlan == nullptr || shape == PacketPlanShape::Invalid ||
        !ValidateMeshPassPacketStream(stream) ||
        (visibility != nullptr && !visibility->structurallyValid) ||
        passPlan->directPackets.count != passPlan->partition.directPacketCount ||
        !IsRangeInBounds(passPlan->directPackets,
                         plan.packetReferences.size()) ||
        !IsRangeInBounds(passPlan->gpuEligiblePackets,
                         plan.packetReferences.size()) ||
        !IsRangeInBounds(passPlan->skippedPackets,
                         plan.packetReferences.size()) ||
        stream.packets.size() != stream.stats.inputPacketCount ||
        passPlan->partition.inputPacketCount != stream.stats.inputPacketCount ||
        passPlan->partition.relevantPacketCount !=
            stream.stats.relevantPacketCount ||
        passPlan->partition.candidatePacketCount !=
            stream.stats.gpuCandidatePacketCount ||
        !stream.stats.HasCompleteRelevantOutcome() ||
        !stream.stats.HasExactlyOneReasonPerRejectedPacket() ||
        stream.stats.relevantPacketCount + stream.stats.skippedPacketCount !=
            stream.stats.inputPacketCount)
    {
        return result;
    }

    DirectDrawPacketBatch batch;
    batch.pass = pass;
    batch.packets.reserve(directCount);
    const bool allowGPUCandidatesInDirectLane =
        shape == PacketPlanShape::AllDirect;
    for (uint32 offset = 0; offset < passPlan->directPackets.count; ++offset)
    {
        const uint64 referenceIndex =
            static_cast<uint64>(passPlan->directPackets.first) + offset;
        const RenderDrawPacketReference& reference =
            plan.packetReferences[static_cast<size_t>(referenceIndex)];
        if (reference.pass != pass ||
            reference.sourcePacketIndex >= stream.packets.size())
        {
            return result;
        }

        const MeshPassProcessorResult& source =
            stream.packets[reference.sourcePacketIndex];
        if ((source.disposition != MeshPassDisposition::Direct &&
             !(allowGPUCandidatesInDirectLane &&
               source.disposition == MeshPassDisposition::GPUCandidate)) ||
            !MatchesValidatedReference(reference, source) ||
            !IsValidDirectLayout(source.directLayout) ||
            (visibility != nullptr &&
             !visibility->HasDirectPacketSource(pass,
                                                reference.sourcePacketIndex)) ||
            (source.disposition == MeshPassDisposition::Direct &&
             source.groupKey.layout != source.directLayout))
        {
            return result;
        }

        if (visibility == nullptr ||
            visibility->IsDirectPacketVisible(pass, reference.sourcePacketIndex))
        {
            batch.packets.push_back(DirectDrawPacket{
                source.packet,
                source.directLayout,
                source.geometryAssetId,
                source.materialAssetId,
                reference.sourcePacketIndex,
                reference.sourceOrdinal,
                reference.packetId,
                source.geometryRasterOrderKey,
                source.materialRasterOrderKey,
            });
        }
    }

    for (uint32 offset = 0; offset < passPlan->gpuEligiblePackets.count; ++offset)
    {
        if (offset >= stream.sortedGPUCandidatePacketIndices.size())
        {
            return result;
        }
        const RenderDrawPacketReference& reference =
            plan.packetReferences[static_cast<size_t>(
                static_cast<uint64>(passPlan->gpuEligiblePackets.first) + offset)];
        const uint32 sourceIndex = reference.sourcePacketIndex;
        if (sourceIndex != stream.sortedGPUCandidatePacketIndices[offset] ||
            sourceIndex >= stream.packets.size() ||
            stream.packets[sourceIndex].disposition !=
                MeshPassDisposition::GPUCandidate ||
            !MatchesValidatedReference(reference, stream.packets[sourceIndex]))
        {
            return result;
        }
    }

    for (uint32 offset = 0; offset < passPlan->skippedPackets.count; ++offset)
    {
        const RenderDrawPacketReference& reference =
            plan.packetReferences[static_cast<size_t>(
                static_cast<uint64>(passPlan->skippedPackets.first) + offset)];
        const uint32 sourceIndex = reference.sourcePacketIndex;
        if (reference.pass != pass || sourceIndex >= stream.packets.size())
        {
            return result;
        }
        const auto& source = stream.packets[sourceIndex];
        if ((shape == PacketPlanShape::AllSkip
                 ? false
                 : (source.disposition != MeshPassDisposition::Skip &&
                    !(shape == PacketPlanShape::GPUWithDirectSkipped &&
                      source.disposition == MeshPassDisposition::Direct))) ||
            !MatchesValidatedReference(reference, source))
        {
            return result;
        }
    }

    result.succeeded = true;
    result.reason = RenderPolicyReason::None;
    result.batch = std::move(batch);
    return result;
}

DirectDrawPacketBatchBuildResult BuildDirectDrawPacketBatch(
    const RenderFrameExecutionPlan& plan,
    RenderPassKind pass,
    const MeshPassPacketStream& stream,
    const RenderVisibilityResult* visibility)
{
    if (!IsCanonicalPass(pass) || !IsCanonicalPlan(plan) ||
        !ValidateRenderFrameExecutionPlan(plan))
    {
        return {};
    }
    return MaterializeDirectStream(plan, pass, stream, visibility);
}

SceneDirectDrawPacketBatches BuildSceneDirectDrawPacketBatches(
    const RenderFrameExecutionPlan& plan,
    const SceneMeshPassPreparation& preparation,
    const RenderVisibilityResult& visibility)
{
    if (!IsCanonicalPlan(plan) || !ValidateRenderFrameExecutionPlan(plan))
    {
        return {};
    }
    // Camera visibility does not constrain shadow casters. A bad stream
    // invalidates only its own batch, just as in the single-pass entry point.
    return {
        MaterializeDirectStream(plan, RenderPassKind::Depth, preparation.depth, &visibility),
        MaterializeDirectStream(plan, RenderPassKind::Opaque, preparation.opaque, &visibility),
        MaterializeDirectStream(plan, RenderPassKind::Shadow, preparation.shadow, nullptr),
    };
}

bool ValidatePlannedGPUDrivenPacketRange(
    const RenderFrameExecutionPlan& plan,
    RenderPassKind pass,
    const MeshPassPacketStream& stream)
{
    if (!IsCanonicalPass(pass) || !IsCanonicalPlan(plan) ||
        !ValidateRenderFrameExecutionPlan(plan) ||
        !ValidateMeshPassPacketStream(stream))
    {
        return false;
    }

    const RenderPassExecutionPlan* passPlan = FindPassPlan(plan, pass);
    const PacketPlanShape shape = passPlan != nullptr
        ? ClassifyPacketPlanShape(*passPlan, stream)
        : PacketPlanShape::Invalid;
    if (passPlan == nullptr ||
        (shape != PacketPlanShape::Hybrid &&
         shape != PacketPlanShape::GPUWithDirectSkipped) ||
        passPlan->preferredSubmission == RenderSubmissionMode::Direct ||
        passPlan->visibility == RenderVisibilityMode::Cpu ||
        passPlan->partition.inputPacketCount != stream.stats.inputPacketCount ||
        passPlan->partition.relevantPacketCount !=
            stream.stats.relevantPacketCount ||
        passPlan->partition.candidatePacketCount !=
            stream.stats.gpuCandidatePacketCount ||
        passPlan->partition.drawGroupCount != stream.groups.size() ||
        passPlan->gpuEligiblePackets.count !=
            stream.sortedGPUCandidatePacketIndices.size() ||
        passPlan->gpuEligiblePackets.count !=
            passPlan->partition.gpuDrivenPacketCount ||
        passPlan->directPackets.count != passPlan->partition.directPacketCount ||
        passPlan->skippedPackets.count != passPlan->partition.skippedPacketCount ||
        !IsRangeInBounds(passPlan->gpuEligiblePackets,
                         plan.packetReferences.size()) ||
        !IsRangeInBounds(passPlan->directPackets,
                         plan.packetReferences.size()) ||
        !IsRangeInBounds(passPlan->skippedPackets,
                         plan.packetReferences.size()))
    {
        return false;
    }

    for (uint32 offset = 0; offset < passPlan->gpuEligiblePackets.count; ++offset)
    {
        const uint32 sourceIndex =
            stream.sortedGPUCandidatePacketIndices[offset];
        const RenderDrawPacketReference& reference =
            plan.packetReferences[static_cast<size_t>(
                static_cast<uint64>(passPlan->gpuEligiblePackets.first) + offset)];
        if (reference.sourcePacketIndex != sourceIndex ||
            !MatchesValidatedReference(reference, stream.packets[sourceIndex]))
        {
            return false;
        }
    }

    for (uint32 offset = 0; offset < passPlan->directPackets.count; ++offset)
    {
        const RenderDrawPacketReference& reference =
            plan.packetReferences[static_cast<size_t>(
                static_cast<uint64>(passPlan->directPackets.first) + offset)];
        const uint32 sourceIndex = reference.sourcePacketIndex;
        if (sourceIndex >= stream.packets.size() ||
            stream.packets[sourceIndex].disposition !=
                MeshPassDisposition::Direct ||
            !MatchesValidatedReference(reference, stream.packets[sourceIndex]))
        {
            return false;
        }
    }

    for (uint32 offset = 0; offset < passPlan->skippedPackets.count; ++offset)
    {
        const RenderDrawPacketReference& reference =
            plan.packetReferences[
                static_cast<size_t>(passPlan->skippedPackets.first) + offset];
        const uint32 sourceIndex = reference.sourcePacketIndex;
        if (reference.pass != pass ||
            sourceIndex >= stream.packets.size() ||
            (stream.packets[sourceIndex].disposition != MeshPassDisposition::Skip &&
             !(shape == PacketPlanShape::GPUWithDirectSkipped &&
               stream.packets[sourceIndex].disposition ==
                   MeshPassDisposition::Direct)) ||
            !MatchesValidatedReference(reference, stream.packets[sourceIndex]))
        {
            return false;
        }
    }

    return true;
}

} // namespace RVX
