#pragma once

#include "Resources/RenderSubmissionTracker.h"
#include "RHI/RHIBuffer.h"
#include "RHI/RHIDevice.h"

#include <array>
#include <mutex>
#include <string>
#include <utility>

namespace RVX
{
    // Render-owner cache for write-once, graph-retained upload snapshots.
    // One cache belongs to one device. The caller initializes all shader-visible
    // bytes on every acquisition, including after a size-compatible pool hit.
    class RecordingUploadCache final : public NonMovable
    {
    public:
        void Reset() noexcept
        {
            std::lock_guard lock(m_mutex);
            for (auto& entry : m_entries)
                entry = {};
            m_count = 0;
            m_bytes = 0;
            m_tracker = nullptr;
        }

        void SetTracker(RenderSubmissionTracker* tracker) noexcept
        {
            std::lock_guard lock(m_mutex);
            if (tracker == m_tracker)
                return;
            // A replacement timeline can issue the same values. Never query
            // the old tracker or recycle its outstanding storage on the new one.
            for (uint32 i = 0; i < m_count; ++i)
                if (m_entries[i].state != State::Free)
                    m_entries[i].state = State::Unusable;
            m_tracker = tracker;
        }

        void Poll() noexcept
        {
            std::lock_guard lock(m_mutex);
            if (!m_tracker)
                return;
            for (uint32 i = 0; i < m_count; ++i)
            {
                auto& entry = m_entries[i];
                if (entry.state != State::InFlight)
                    continue;
                const auto status = m_tracker->Query(entry.completion);
                if (status == GPUCompletionStatus::Lost)
                    entry.state = State::Unusable;
                else if (status == GPUCompletionStatus::Completed ||
                         status == GPUCompletionStatus::CompatibilityWaitIdle)
                    entry.state = State::Free;
            }
        }

        [[nodiscard]] RHIBufferRef Acquire(IRHIDevice& device, const RHIBufferDesc& desc)
        {
            std::lock_guard lock(m_mutex);
            if (!m_tracker || desc.memoryType != RHIMemoryType::Upload ||
                !desc.debugName || desc.size == 0 || desc.size > MaxBytes)
                return device.CreateBuffer(desc);

            const auto issued = m_tracker->GetLastSubmittedValue(GPUQueueDomain::Graphics);
            Entry* replace = nullptr;
            for (uint32 i = 0; i < m_count; ++i)
            {
                auto& entry = m_entries[i];
                // Completion is necessary but not sufficient: another frozen
                // snapshot can outlive its GPU work and must remain immutable.
                if (entry.state != State::Free || entry.buffer->GetRefCount() != 1)
                    continue;
                if (entry.buffer->GetSize() == desc.size &&
                    entry.buffer->GetUsage() == desc.usage &&
                    entry.buffer->GetStride() == desc.stride && entry.name == desc.debugName)
                {
                    entry.state = State::Recording;
                    entry.previousSubmission = issued;
                    return entry.buffer;
                }
                if (!replace && entry.name == desc.debugName &&
                    m_bytes - entry.buffer->GetSize() <= MaxBytes - desc.size)
                    replace = &entry;
            }
            auto buffer = device.CreateBuffer(desc);
            if (!buffer)
                return {};
            // Varying cluster list sizes should replace idle storage rather
            // than fill the pool with obsolete sizes during a walkthrough.
            if (!replace)
            {
                if (m_count == m_entries.size() || m_bytes > MaxBytes - desc.size)
                    return buffer;
                replace = &m_entries[m_count];
            }
            Entry next{buffer, desc.debugName, {}, issued, State::Recording};
            if (replace->buffer)
                m_bytes -= replace->buffer->GetSize();
            else
                ++m_count;
            *replace = std::move(next);
            m_bytes += desc.size;
            return buffer;
        }

        [[nodiscard]] bool Submit(const GPUCompletionToken& token) noexcept
        {
            std::lock_guard lock(m_mutex);
            if (!m_tracker)
                return true;
            const bool valid = token.count == 1 &&
                token.points[0].domain == GPUQueueDomain::Graphics &&
                token.points[0].value == m_tracker->GetLastSubmittedValue(GPUQueueDomain::Graphics) &&
                m_tracker->Query(token) != GPUCompletionStatus::Lost;
            bool ok = true;
            for (uint32 i = 0; i < m_count; ++i)
            {
                auto& entry = m_entries[i];
                if (entry.state != State::Recording)
                    continue;
                if (!valid || token.points[0].value <= entry.previousSubmission)
                {
                    entry.state = State::Unusable;
                    ok = false;
                    continue;
                }
                entry.completion = token;
                entry.state = State::InFlight;
            }
            return ok;
        }

        [[nodiscard]] bool Commit(RHIBuffer& buffer)
        {
            if (buffer.CommitMappedWrite())
                return true;
            Quarantine(buffer);
            return false;
        }

        // Failed mappings and writes must not become reusable when the
        // caller skips one draw but successfully submits the rest of the frame.
        void Quarantine(RHIBuffer& buffer) noexcept
        {
            std::lock_guard lock(m_mutex);
            for (uint32 i = 0; i < m_count; ++i)
                if (m_entries[i].state == State::Recording && m_entries[i].buffer.Get() == &buffer)
                    m_entries[i].state = State::Unusable;
        }

        void Abort() noexcept
        {
            std::lock_guard lock(m_mutex);
            // A failed write may leave the mapping unusable. Drop unsubmitted
            // storage instead of carrying uncertain write state into a retry.
            for (uint32 i = 0; i < m_count;)
            {
                if (m_entries[i].state != State::Recording)
                {
                    ++i;
                    continue;
                }
                m_bytes -= m_entries[i].buffer->GetSize();
                --m_count;
                if (i != m_count)
                    m_entries[i] = std::move(m_entries[m_count]);
                m_entries[m_count] = {};
            }
        }

    private:
        enum class State : uint8 { Free, Recording, InFlight, Unusable };
        struct Entry
        {
            RHIBufferRef buffer;
            std::string name;
            GPUCompletionToken completion{};
            uint64 previousSubmission = 0;
            State state = State::Free;
        };
        static constexpr uint64 MaxBytes = 32ull * 1024 * 1024;
        std::mutex m_mutex;
        std::array<Entry, 96> m_entries{};
        uint32 m_count = 0;
        uint64 m_bytes = 0;
        RenderSubmissionTracker* m_tracker = nullptr;
    };
}
