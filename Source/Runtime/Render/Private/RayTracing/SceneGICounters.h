#pragma once

#include "RayTracing/SceneGILights.h"
#include "RenderContracts/RenderFrameTypes.h"

namespace RVX::SceneGICounters
{
    inline constexpr uint32 RVX_INVALID_READBACK = 0x100000u;

    // A and B are all physical segments of the diffuse and reflected
    // lobes, including their own visibility connections. The shader counts
    // B independently as the per-sample change in rayCount. Both lobes
    // individually fit UInt32. If A+B wraps, raw = B - (2^32 - A) < B.
    // The same proof applies to the partition into paths and shadows.
    // After both checks pass, the hit and transmission totals cannot have
    // wrapped either, because they are subsets of the true ray count.
    [[nodiscard]] inline constexpr bool RepresentableLitTotals(
        uint32 width, uint32 height, uint32 spp, uint32 limit,
        uint32 rays, uint32 reflected, uint32 shadows) noexcept
    {
        if (limit != 64u || SceneGILights::TransportSegmentLimit(width, height, spp, true) != limit)
            return false;

        const uint64 maximum = uint64{width} * height * spp * limit * 2u;
        return maximum <= 0xffffffffull && reflected <= maximum && shadows <= maximum &&
               rays >= reflected && rays >= shadows &&
               rays - reflected <= maximum && rays - shadows <= maximum;
    }

    // A direction launches at most one visibility connection. Both its path
    // and the connection can cross multiple transmissive layers. Reflected
    // rays include their own shadow rays, so the two are not disjoint.
    [[nodiscard]] inline bool Consistent(const RenderSceneGIStats& work, uint32 rays, uint32 hits,
                                         uint32 reflected, uint32 spp, uint32 limit,
                                         uint32 transmissionSegments = 0) noexcept
    {
        if (!spp || spp > 8u || limit < 32u || limit > 64u || work.shadowTruncated ||
            hits > rays || transmissionSegments > hits || reflected > rays || (!work.litReflections && reflected) ||
            work.shadowRays > rays || work.shadowVisible > work.shadowRays ||
            work.shadowVisible > work.lightEvaluations || work.shadowVisible > rays - hits ||
            (!work.directionalCount && !work.pointCount && !work.spotCount && work.lightEvaluations))
            return false;

        if (work.sampling &&
            (work.litReflections || !work.sampling->Matches(work.receivers, work.sampling->flags) ||
             spp != work.sampling->samples || limit != work.sampling->segmentLimit))
            return false;
        const uint64 diffuse = work.sampling ? work.sampling->DirectionCount() : uint64{work.receivers} * spp;
        const auto* screen = work.sampling && work.sampling->screen ? &*work.sampling->screen : nullptr;
        const auto* gather = work.sampling && work.sampling->gather ? &*work.sampling->gather : nullptr;
        if (gather && (limit != SceneGILights::SegmentLimit(gather->width, gather->height, spp, false) ||
                       !work.sampling->MatchesPhysicalRays(rays, work.shadowRays)))
            return false;
        const uint64 hardwarePath = rays - work.shadowRays;
        const uint64 shadowHits = work.shadowRays - work.shadowVisible;
        if (work.sampling && work.sampling->radianceCache &&
            !work.sampling->radianceCache->MatchesPhysicalRays(diffuse, rays, hits, work.shadowRays,
                                                               work.shadowVisible, transmissionSegments, limit))
            return false;
        // Shading-only eligibility excludes both visibility and transmission.
        // A transmissive visibility hit can contribute to both excluded counts.
        if (work.sampling && work.sampling->surfaceCache)
        {
            const uint64 eligible = work.sampling->surfaceCache->eligible;
            if (eligible + shadowHits > hits || eligible + transmissionSegments > hits)
                return false;
        }
        // A material mismatch may be a miss or a glass layer. Every other
        // comparison required an opaque hardware first hit. Shadow hits and
        // transmission may overlap each other, so check both separately.
        const uint64 confirmed = screen ? uint64{screen->matched} + screen->differentPosition +
            screen->differentNormal + screen->differentTransport : 0u;
        if (shadowHits + confirmed > hits || transmissionSegments + confirmed > hits ||
            (screen && (screen->eligibleSlots > work.materials || screen->hardwareFirst > hardwarePath)) ||
            ((screen || gather) && work.shadowRays > uint64{work.lightEvaluations} + transmissionSegments))
            return false;

        // Reusing an opaque hit replaces just the first segment. It consumes
        // one path slot and may evaluate light, without inflating GPU counts.
        const uint64 reused = screen ? screen->reused : 0u;
        const uint64 logicalRays = uint64{rays} + reused;
        const uint64 logicalHits = uint64{hits} + reused;
        if (uint64{transmissionSegments} + work.lightEvaluations > logicalHits)
            return false;
        // A rejected reflection direction emits no ray.
        const uint64 directions = diffuse + (reflected < diffuse ? reflected : diffuse);
        const uint64 pathRays = hardwarePath + reused;
        // Every reflected direction needs a path segment, even when it
        // also connects to a light through the maximum number of layers.
        const uint64 minReflections = (uint64{reflected} + 2u * limit - 1u) / (2u * limit);
        // Only a visibility miss increments visible. Every other miss ends a
        // transport direction, including a failed exit from solid glass.
        return diffuse <= logicalRays - reflected && logicalRays - reflected <= 2u * limit * diffuse &&
               reflected <= 2u * limit * diffuse &&
               // Visibility segments are included in their parent lobe.
               reflected <= limit * diffuse + work.shadowRays &&
               logicalRays - reflected <= limit * diffuse + work.shadowRays &&
               diffuse + minReflections <= pathRays && pathRays <= limit * directions &&
               rays - hits - work.shadowVisible <= directions &&
               work.lightEvaluations <= directions && shadowHits + work.lightEvaluations <= logicalHits &&
               work.shadowRays <= uint64{work.lightEvaluations} * limit;
    }

    // Only gather carries the original dimensions. For older readbacks
    // require at least one possible budget without guessing a camera or SPP.
    [[nodiscard]] inline bool ConsistentCompletion(const RenderDiffuseGIStats& stats) noexcept
    {
        if (!stats.sceneGI)
            return false;
        const auto& work = *stats.sceneGI;
        if (work.sampling)
        {
            const auto& sampling = *work.sampling;
            return (!sampling.surfaceCache || sampling.surfaceCache->MatchesFrame(stats.frameSequence)) &&
                   (!sampling.radianceCache || sampling.radianceCache->MatchesFrame(stats.frameSequence)) &&
                   (!sampling.adaptive || sampling.adaptive->MatchesFrame(stats.frameSequence)) &&
                   sampling.segmentLimit <= SceneGILights::SegmentLimit(
                       work.receivers, 1u, sampling.samples, work.litReflections) &&
                   Consistent(work, stats.rays, stats.hits, stats.reflectedRays,
                              sampling.samples, sampling.segmentLimit, stats.transmissionSegments);
        }
        for (uint32 spp = 1; spp <= 8u; ++spp)
        {
            // The actual pixel count cannot be smaller than the receiver count.
            const uint32 limit = SceneGILights::TransportSegmentLimit(
                work.receivers, 1u, spp, work.litReflections);
            if (work.litReflections &&
                !RepresentableLitTotals(work.receivers, 1u, spp, limit, stats.rays,
                                        stats.reflectedRays, work.shadowRays))
                continue;
            if (Consistent(work, stats.rays, stats.hits, stats.reflectedRays, spp, limit,
                           stats.transmissionSegments))
                return true;
        }
        return false;
    }
}
