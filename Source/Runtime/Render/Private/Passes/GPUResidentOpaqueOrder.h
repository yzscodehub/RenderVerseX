#pragma once

#include "Render/GPUDriven/GPUCulling.h"
#include "Render/Passes/MeshPassProcessor.h"
#include "Render/Submission/OpaqueRasterSubmission.h"

#include <span>
#include <utility>
#include <vector>

namespace RVX
{
    enum class GPUResidentOpaqueOrder : uint8
    {
        Invalid,
        MixedLanes,
        ReversedMembers,
        InterleavedGroups,
        AlreadyOrdered,
        Reordered,
    };

    /**
     * Called after ValidatePlannedGPUDrivenPacketRange. Physical culling groups
     * and their dense input order remain immutable. Stable GPU compaction can
     * remove any subset of members without changing a proven source order.
     */
    template<class Draw>
    [[nodiscard]] GPUResidentOpaqueOrder OrderGPUResidentOpaqueDraws(
        const MeshPassPacketStream& stream,
        std::span<const GPUCullingDrawGroup> groups,
        OpaqueRasterSurfaceRoute route,
        bool hasDirectLane,
        std::vector<Draw>& draws)
    {
        using Order = GPUResidentOpaqueOrder;
        if ((route != OpaqueRasterSurfaceRoute::AllOpaque &&
             route != OpaqueRasterSurfaceRoute::DeferredOpaque &&
             route != OpaqueRasterSurfaceRoute::ForwardSpecialOpaque) ||
            groups.size() != stream.groups.size() || draws.size() > groups.size())
            return Order::Invalid;

        const auto& sources = stream.sortedGPUCandidatePacketIndices;
        std::vector<uint32> drawBySource(stream.packets.size(), RVX_INVALID_INDEX);
        uint32 current = 0;
        size_t cursor = 0;
        bool reversed = false;
        for (size_t i = 0; i < groups.size(); ++i)
        {
            const auto& range = stream.groups[i];
            const auto& group = groups[i];
            if (range.first != cursor || !range.count || range.count > sources.size() - cursor ||
                range.key != group.batchKey || range.key.pass != RenderPassKind::Opaque ||
                group.maxDrawCount != range.count || group.visibleInstanceOffset != range.first ||
                group.commandOffset != i || group.countBufferOffset != (i + 1) * sizeof(uint32) ||
                group.pipelineVariant != range.key.pipeline.materialVariant ||
                group.mesh != range.key.geometry.mesh || group.indexCount != range.key.indexCount ||
                group.firstIndex != range.key.firstIndex || group.vertexOffset != range.key.vertexOffset)
                return Order::Invalid;
            cursor += range.count;
            const auto eligibility = range.key.pipeline.surfacePathEligibility;
            if (eligibility != SurfacePathEligibility::DeferredOpaque &&
                eligibility != SurfacePathEligibility::ForwardSpecialOpaque)
                return Order::Invalid;
            if ((route == OpaqueRasterSurfaceRoute::DeferredOpaque &&
                 eligibility != SurfacePathEligibility::DeferredOpaque) ||
                (route == OpaqueRasterSurfaceRoute::ForwardSpecialOpaque &&
                 eligibility != SurfacePathEligibility::ForwardSpecialOpaque))
                continue;
            if (current >= draws.size() || draws[current].groupIndex != i)
                return Order::Invalid;

            for (size_t position = range.first; position < cursor; ++position)
            {
                const uint32 source = sources[position];
                if (source >= stream.packets.size() || drawBySource[source] != RVX_INVALID_INDEX ||
                    stream.packets[source].groupKey != range.key ||
                    (position == range.first && group.material != stream.packets[source].packet.materialKey.material))
                    return Order::Invalid;
                if (position != range.first && source < sources[position - 1])
                    reversed = true;
                drawBySource[source] = current;
            }
            ++current;
        }
        if (cursor != sources.size() || current != draws.size())
            return Order::Invalid;
        if (hasDirectLane)
            return Order::MixedLanes;
        if (reversed)
            return Order::ReversedMembers;

        // A repeated run (A,B,A) cannot be represented by one call per group.
        // Finish proving a bijection before moving any retained draw bindings.
        std::vector<uint32> destination(draws.size(), RVX_INVALID_INDEX);
        uint32 previous = RVX_INVALID_INDEX;
        uint32 next = 0;
        for (uint32 draw : drawBySource)
        {
            if (draw == RVX_INVALID_INDEX || draw == previous)
                continue;
            if (destination[draw] != RVX_INVALID_INDEX)
                return Order::InterleavedGroups;
            destination[draw] = next++;
            previous = draw;
        }
        if (next != draws.size())
            return Order::Invalid;

        Order result = Order::AlreadyOrdered;
        for (size_t i = 0; i < draws.size(); ++i)
        {
            while (destination[i] != i)
            {
                const uint32 target = destination[i];
                std::swap(draws[i], draws[target]);
                std::swap(destination[i], destination[target]);
                result = Order::Reordered;
            }
        }
        return result;
    }
} // namespace RVX
