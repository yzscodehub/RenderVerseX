#pragma once

/** @file SceneRevisionTracker.h @brief Tells which scene revisions the GPU has caught up with */

#include "Resources/RenderSubmissionTracker.h"

#include <deque>

namespace RVX
{
    /**
     * @brief Finds the newest scene revision whose earlier GPU work has finished.
     *
     * Work recorded after a revision was applied reads that revision. Only the
     * submissions made before can still use what the revision removed.
     */
    class SceneRevisionTracker
    {
    public:
        /** @brief Note the applied revision, then return the newest one the GPU is done with. */
        [[nodiscard]] uint64 Update(uint64 appliedRevision, const RenderSubmissionTracker& submissions)
        {
            if (appliedRevision > m_applied)
            {
                const GPUCompletionToken submitted = submissions.CaptureLastSubmittedToken();
                if (!m_inFlight.empty() && m_inFlight.back().submitted == submitted)
                    m_inFlight.back().revision = appliedRevision;
                else
                    m_inFlight.push_back({appliedRevision, submitted});
                m_applied = appliedRevision;
            }
            while (!m_inFlight.empty())
            {
                const GPUCompletionStatus status = submissions.Query(m_inFlight.front().submitted);
                if (status != GPUCompletionStatus::Completed && status != GPUCompletionStatus::CompatibilityWaitIdle)
                    break;
                m_completed = m_inFlight.front().revision;
                m_inFlight.pop_front();
            }
            return m_completed;
        }

        [[nodiscard]] uint64 GetCompleted() const noexcept { return m_completed; }
        [[nodiscard]] bool HasPending() const noexcept { return !m_inFlight.empty(); }

    private:
        struct Entry
        {
            uint64 revision = 0;
            GPUCompletionToken submitted;
        };

        /** Oldest first. */
        std::deque<Entry> m_inFlight;
        uint64 m_applied = 0;
        uint64 m_completed = 0;
    };
} // namespace RVX
