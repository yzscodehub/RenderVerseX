#include "Resources/RenderRetirementQueue.h"

#include "Core/Assert.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <type_traits>

namespace RVX
{
    namespace
    {
        constexpr uint8 DomainIndex(GPUQueueDomain domain)
        {
            return static_cast<uint8>(domain);
        }

        bool IsSatisfied(GPUCompletionStatus status)
        {
            return status == GPUCompletionStatus::Completed ||
                   status == GPUCompletionStatus::CompatibilityWaitIdle;
        }
    } // namespace

    RenderRetirementQueue::~RenderRetirementQueue()
    {
        RVX_ASSERT_MSG(m_entries.empty(),
                       "Render retirement queue requires explicit teardown");
    }

    bool RenderRetirementQueue::Initialize(RenderSubmissionTracker* tracker)
    {
        if (!tracker || !m_entries.empty() ||
            tracker->GetTopology().completionMode == RHIQueueCompletionMode::None ||
            tracker->GetTopology().activeDomainCount == 0)
        {
            return false;
        }

        if (m_renderThreadGuard.BindCurrentThread() != RenderThreadGuardCode::Owner)
        {
            return false;
        }

        if (m_tracker && m_tracker != tracker)
        {
            return false;
        }

        m_tracker = tracker;
        return true;
    }

    bool RenderRetirementQueue::Enqueue(RenderRetirementEntry&& entry)
    {
        // AppendEntries only consumes ownership after successful admission.
        if (!m_tracker || !IsOnRenderThread())
        {
            return false;
        }
        return AppendEntries({&entry, 1});
    }

    bool RenderRetirementQueue::EnqueueBatch(
        std::vector<RenderRetirementEntry> entries)
    {
        if (!m_tracker || !IsOnRenderThread())
        {
            return false;
        }

        return AppendEntries(entries);
    }

    bool RenderRetirementQueue::AppendEntries(std::span<RenderRetirementEntry> entries)
    {
        static_assert(std::is_nothrow_move_constructible_v<RenderRetirementEntry>);
        size_t retainedCount = 0;
        for (RenderRetirementEntry& entry : entries)
        {
            if (!entry.object)
            {
                return false;
            }
            GPUCompletionToken normalized;
            if (!MergeGPUCompletionToken(normalized, entry.completion))
            {
                return false;
            }
            entry.completion = normalized;
            if (entry.completion.count != 0)
            {
                ++retainedCount;
            }
        }

        const size_t limit = m_entries.max_size();
        if (retainedCount > limit - m_entries.size())
        {
            return false;
        }
        const size_t required = m_entries.size() + retainedCount;
        const size_t capacity = m_entries.capacity();
        if (required > capacity)
        {
            // Single-entry callers also use this path. Leave room for the
            // next append without sacrificing all-or-nothing batch admission.
            const size_t growth = std::min(capacity / 2, limit - capacity);
            try
            {
                m_entries.reserve(std::max(required, capacity + growth));
            }
            catch (...)
            {
                return false;
            }
        }

        for (RenderRetirementEntry& entry : entries)
        {
            if (entry.completion.count == 0)
            {
                entry.object.Reset();
                entry.deviceLease.reset();
                continue;
            }
            // Capacity was reserved above and RenderRetirementEntry is
            // noexcept-movable, so this append cannot leave a partial batch.
            m_entries.push_back(std::move(entry));
        }
        return true;
    }

    GPUCompletionStatus RenderRetirementQueue::Poll()
    {
        if (!m_tracker || !IsOnRenderThread())
        {
            return GPUCompletionStatus::Lost;
        }

        bool pending = false;
        bool lost = false;
        bool usedCompatibility = false;
        static_assert(std::is_nothrow_move_assignable_v<RenderRetirementEntry>);
        auto retained = m_entries.begin();
        for (auto entry = m_entries.begin(); entry != m_entries.end(); ++entry)
        {
            GPUCompletionStatus status = m_tracker->Query(entry->completion);
            if (status == GPUCompletionStatus::Pending &&
                m_tracker->GetTopology().completionMode ==
                    RHIQueueCompletionMode::CompatibilityWaitIdle)
            {
                status = m_tracker->Wait(entry->completion);
            }

            if (IsSatisfied(status))
            {
                usedCompatibility |=
                    status == GPUCompletionStatus::CompatibilityWaitIdle;
                // Release in query order, before inspecting the next token.
                entry->object.Reset();
                entry->deviceLease.reset();
                continue;
            }

            lost |= status == GPUCompletionStatus::Lost;
            pending |= status != GPUCompletionStatus::Lost;
            if (retained != entry)
            {
                *retained = std::move(*entry);
            }
            ++retained;
        }
        m_entries.erase(retained, m_entries.end());

        if (lost)
        {
            return GPUCompletionStatus::Lost;
        }
        if (pending)
        {
            return GPUCompletionStatus::Pending;
        }
        return usedCompatibility
            ? GPUCompletionStatus::CompatibilityWaitIdle
            : GPUCompletionStatus::Completed;
    }

    GPUCompletionStatus RenderRetirementQueue::ForceDeviceLostTeardown()
    {
        if (!m_tracker || !IsOnRenderThread())
        {
            return GPUCompletionStatus::Lost;
        }

        // Device loss bypasses normal polling. Drop each RHI reference before
        // the final shared lease can return that payload's device capacity.
        for (auto& entry : m_entries)
        {
            entry.object.Reset();
            entry.deviceLease.reset();
        }
        m_entries.clear();
        return GPUCompletionStatus::Lost;
    }

    RenderRetirementDiagnostics RenderRetirementQueue::GetDiagnostics() const
    {
        RenderRetirementDiagnostics diagnostics;
        if (!m_tracker || !IsOnRenderThread())
        {
            return diagnostics;
        }

        diagnostics.entryCount = static_cast<uint32>(std::min<std::size_t>(
            m_entries.size(), std::numeric_limits<uint32>::max()));
        for (const RenderRetirementEntry& entry : m_entries)
        {
            diagnostics.estimatedBytes =
                entry.estimatedBytes >
                    std::numeric_limits<uint64>::max() - diagnostics.estimatedBytes
                ? std::numeric_limits<uint64>::max()
                : diagnostics.estimatedBytes + entry.estimatedBytes;

            for (uint8 i = 0; i < entry.completion.count; ++i)
            {
                const GPUCompletionPoint point = entry.completion.points[i];
                const GPUCompletionStatus status = m_tracker->Query(point);
                if (status == GPUCompletionStatus::Completed ||
                    status == GPUCompletionStatus::CompatibilityWaitIdle)
                {
                    continue;
                }
                const uint8 domain = DomainIndex(point.domain);
                uint64& oldest = diagnostics.oldestPendingCompletionValues[domain];
                if (oldest == 0 || point.value < oldest)
                {
                    oldest = point.value;
                }
            }
        }
        return diagnostics;
    }

    bool RenderRetirementQueue::IsOnRenderThread() const
    {
        return m_renderThreadGuard.QueryCurrentThread() ==
               RenderThreadGuardCode::Owner;
    }
} // namespace RVX
