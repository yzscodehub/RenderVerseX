#pragma once

#include "RenderContracts/RenderFrameTypes.h"

namespace RVX::DiffuseGICompletion
{
    // Poll can retire multiple submitted frames. A failure remains visible
    // until Shutdown, even when there is no following Record to detect it.
    inline void Accept(RenderDiffuseGIStats& latest, const RenderDiffuseGIStats& value) noexcept
    {
        if (latest.invalidSamples != 0)
            return;
        if (value.invalidSamples != 0 || value.failureMask != 0)
        {
            latest = value;
            if (latest.invalidSamples == 0)
                latest.invalidSamples = 1;
            latest.pointBounce.reset();
        }
        else if (value.completed && value.frameSequence > latest.frameSequence)
        {
            latest = value;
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
            return;
        }
        if (matchedSequence && completed.completed && completed.historyCommitted &&
            completed.frameSequence == matchedSequence && completed.historyFrameSequence == matchedSequence)
        {
            requested = true;
            published = completed;
        }
    }

    inline void MatchPresentation(
        RenderDiffuseGIStats& stats, bool requested, uint64 presented) noexcept
    {
        if (stats.pointBounce &&
            (!requested || !presented || !stats.completed || stats.invalidSamples ||
             stats.failureMask || !stats.historyCommitted || stats.frameSequence != presented ||
             stats.historyFrameSequence != presented || stats.pointBounce->frameSequence != presented))
        {
            stats.pointBounce.reset();
        }
    }
}
