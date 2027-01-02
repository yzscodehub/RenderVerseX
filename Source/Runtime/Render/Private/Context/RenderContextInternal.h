#pragma once

/** @file RenderContextInternal.h @brief Render-private context composition access */

#include "Render/Context/RenderContext.h"

namespace RVX
{
    class RenderSubmissionTracker;

    struct RenderContextInternalAccess
    {
        // A submitted resize and a successfully presented clear are separate
        // boundaries. A successor may return to this same native extent.
        static void RecordResizeClear(RenderContext& context, bool pending) noexcept
        {
            context.m_deferredResize = pending ? context.m_surface : HAL::NativeSurfaceDesc{};
        }

        static RenderSubmissionTracker* GetSubmissionTracker(
            RenderContext& context)
        {
            return context.m_frameSynchronizer.m_submissionTracker.get();
        }

        static void PollCompletedFrameGraphExecutions(RenderContext& context) noexcept
        {
            context.PollCompletedFrameGraphExecutions();
        }
    };
} // namespace RVX
