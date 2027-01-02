#pragma once

#include "RayTracing/SceneGICounters.h"
#include "Render/RayTracing/SceneGIRequirements.h"
#include "RenderContracts/RenderFrameTypes.h"

namespace RVX::DiffuseGICompletion
{
    // Readback is decoded before history promotion is projected. A scene
    // with no lights or no reflective lobes can still have real GI receivers.
    [[nodiscard]] inline bool HasSceneWork(const RenderDiffuseGIStats& stats) noexcept
    {
        if (!stats.sceneGI || !stats.completed || !stats.frameSequence ||
            stats.invalidSamples || stats.failureMask || stats.pointBounce || stats.pointLightsEnabled)
            return false;

        const auto& work = *stats.sceneGI;
        if (!stats.rays && (!work.sampling || !work.sampling->screen ||
            !work.sampling->screen->reused || work.sampling->screen->reused != work.sampling->screen->attempted))
            return false;
        return work.lightContentKey && work.receivers && work.materials &&
               work.directionalCount <= 1 && work.pointCount <= 256 && work.spotCount <= 128 &&
               work.indexBuffers && work.indexBuffers <= RVX_SCENE_GI_TABLE_CAPACITY &&
               work.normalBuffers && work.normalBuffers <= RVX_SCENE_GI_TABLE_CAPACITY &&
               work.textures <= RVX_SCENE_GI_TABLE_CAPACITY &&
               work.uvBuffers <= RVX_SCENE_GI_TABLE_CAPACITY &&
               work.tangentBuffers <= RVX_SCENE_GI_TABLE_CAPACITY &&
               SceneGICounters::ConsistentCompletion(stats);
    }

    // A draw-list candidate can produce no receiver fragments, for example
    // after alpha testing. Such a presentation is neither a cache source nor
    // a transport failure. Still verify the entire compact dispatch header.
    [[nodiscard]] inline bool EmptySurfaceFrame(const RenderDiffuseGIStats& stats) noexcept
    {
        if (!stats.sceneGI || !stats.completed || !stats.frameSequence || stats.rays ||
            stats.invalidSamples || stats.failureMask || stats.pointBounce || stats.pointLightsEnabled)
            return false;
        const auto& work = *stats.sceneGI;
        if (work.receivers || !work.sampling)
            return false;
        const auto& sampling = *work.sampling;
        if (sampling.surfaceCache.has_value() + sampling.radianceCache.has_value() + sampling.adaptive.has_value() != 1 ||
            (sampling.adaptive && !sampling.adaptive->MatchesFrame(stats.frameSequence)) ||
            (sampling.surfaceCache && !sampling.surfaceCache->MatchesFrame(stats.frameSequence)) ||
            (sampling.radianceCache && !sampling.radianceCache->MatchesFrame(stats.frameSequence)))
            return false;
        return SceneGICounters::Consistent(work, stats.rays, stats.hits, stats.reflectedRays,
                                          sampling.samples, sampling.segmentLimit, stats.transmissionSegments);
    }

    inline void ClearPointLights(RenderDiffuseGIStats& stats) noexcept
    {
        stats.pointLightsEnabled = false;
        stats.pointLightCount = 0;
        stats.pointLightRays = 0;
        stats.pointLightVisible = 0;
        stats.pointLightTruncated = 0;
    }

    // Poll can retire multiple submitted frames. A failure remains visible
    // until Shutdown, even when there is no following Record to detect it.
    inline void Accept(RenderDiffuseGIStats& latest, const RenderDiffuseGIStats& value) noexcept
    {
        if (latest.invalidSamples != 0)
            return;
        const bool truncated = value.sceneGI && value.sceneGI->shadowTruncated != 0;
        if (value.invalidSamples != 0 || value.failureMask != 0 || truncated)
        {
            latest = value;
            if (truncated)
                latest.failureMask |= SceneGICounters::RVX_INVALID_READBACK;
            if (latest.invalidSamples == 0)
                latest.invalidSamples = 1;
            latest.pointBounce.reset();
            latest.sceneGI.reset();
            ClearPointLights(latest);
        }
        else if (value.completed && value.frameSequence > latest.frameSequence)
        {
            latest = value;
            if (latest.sceneGI && !HasSceneWork(latest))
                latest.sceneGI.reset();
        }
    }

    inline void Lost(RenderDiffuseGIStats& latest, uint64 sequence) noexcept
    {
        constexpr uint32 RVX_GI_DEVICE_LOST = 0x40000u;
        RenderDiffuseGIStats failure;
        failure.frameSequence = sequence;
        failure.failureMask = RVX_GI_DEVICE_LOST;
        Accept(latest, failure);
    }

    inline void Project(RenderDiffuseGIStats& published, bool& requested,
                        const RenderDiffuseGIStats& completed, uint64 matchedSequence) noexcept
    {
        // Transport errors belong to the session. They can arrive after the
        // last presentation or without one. Never assign them a newer frame.
        if (completed.invalidSamples || completed.failureMask)
        {
            published = completed;
            published.pointBounce.reset();
            published.sceneGI.reset();
            ClearPointLights(published);
            return;
        }
        if (matchedSequence && completed.completed && completed.historyCommitted &&
            completed.frameSequence == matchedSequence && completed.historyFrameSequence == matchedSequence)
        {
            requested = true;
            published = completed;
            if (published.sceneGI && !HasSceneWork(published))
                published.sceneGI.reset();
        }
        else
        {
            // Never retain a scene-specific claim across an unrelated pump.
            published.sceneGI.reset();
        }
    }

    inline void MatchPresentation(
        RenderDiffuseGIStats& stats, bool requested, uint64 presented, bool lightsRequested = false,
        bool sceneRequested = false, bool litReflections = false) noexcept
    {
        const bool matches = presented && stats.completed && !stats.invalidSamples && !stats.failureMask &&
            stats.historyCommitted && stats.frameSequence == presented && stats.historyFrameSequence == presented;
        if (stats.sceneGI && (!sceneRequested || requested || lightsRequested || !matches ||
            !HasSceneWork(stats) || stats.sceneGI->litReflections != litReflections))
            stats.sceneGI.reset();
        if (!lightsRequested || !matches)
            ClearPointLights(stats);
        if (stats.pointBounce && (!requested || !matches || stats.pointBounce->frameSequence != presented))
        {
            stats.pointBounce.reset();
        }
    }
}
