#pragma once

/** @file FrameConstantUploadArena.h @brief Completion-tracked paged upload constants. */

#include "Core/Types.h"
#include "RHI/RHI.h"
#include "Resources/RenderSubmissionTracker.h"

#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace RVX
{
    /** @brief One immutable recording-time address inside a constant-buffer page. */
    struct FrameConstantUploadAllocation
    {
        RHIBufferRef buffer;
        uint64 pageIdentity = 0;
        uint32 slot = 0;
        uint32 dynamicOffset = 0;

        [[nodiscard]] bool IsValid() const noexcept
        {
            return buffer && pageIdentity != 0;
        }
    };

    /**
     * @brief Reusable upload pages guarded by completion and optional recording leases.
     *
     * Recording pages are never selected again after NotifySubmission().  A page
     * becomes Free only after its exact token is completed (or on an explicitly
     * rejected recording); Lost/invalid evidence poisons the page rather than
     * guessing that a CPU frame index has made it safe.
     * The owner initializes and shuts down a quiescent arena. Writers share a
     * single mapping per page, so selection through publication is serialized.
     */
    class FrameConstantUploadArena final
    {
    public:
        enum class PageState : uint8
        {
            Free = 0,
            Recording,
            InFlight,
            Unusable,
        };

        FrameConstantUploadArena() = default;
        ~FrameConstantUploadArena() = default;

        FrameConstantUploadArena(const FrameConstantUploadArena&) = delete;
        FrameConstantUploadArena& operator=(const FrameConstantUploadArena&) = delete;

        bool Initialize(IRHIDevice* device,
                        uint64 stride,
                        uint32 slotsPerPage,
                        std::string debugName);
        void Shutdown() noexcept;

        /**
         * Bind a submission timeline. Detach before reinitializing a tracker
         * in place. Poll completed work or abort unsubmitted work before a
         * switch to preserve those pages for reuse.
         */
        void SetSubmissionTracker(RenderSubmissionTracker* tracker) noexcept;

        /** @brief Query in-flight pages without waiting; lost evidence poisons them. */
        void PollCompletions() noexcept;

        /** Keep already published slots immutable for frozen draws. Each replay
         * must hold the lease until its graph retires, independently of the
         * cache. This does not reserve unused slots in the current recording. */
        [[nodiscard]] std::shared_ptr<const void> PinRecordedPage(RHIBuffer* buffer);
        /** A live lease prevents writes, but only its original submission
         * authorizes another graph to read the frozen records. */
        [[nodiscard]] bool IsRecordedPageReusable(
            RHIBuffer* buffer, const std::shared_ptr<const void>& pin) const noexcept;

        /** @brief Allocate and upload one fully formed constant record. */
        [[nodiscard]] bool Allocate(const void* source,
                                    uint64 sourceSize,
                                    FrameConstantUploadAllocation& outAllocation);

        /**
         * Upload count tightly packed records, publishing one contiguous range
         * per page. Failures clear all outputs. Already committed ranges remain
         * reserved until the normal submission or cancellation boundary.
         */
        [[nodiscard]] bool AllocateBatch(
            const void* source, uint64 recordSize, uint32 count,
            std::vector<FrameConstantUploadAllocation>& outAllocations);

        /** @brief Bind every page recorded since the prior lifecycle transition. */
        [[nodiscard]] bool NotifySubmission(const GPUCompletionToken& completion) noexcept;

        /** @brief Release never-submitted recording pages immediately. */
        void ReleaseUnsubmittedFrame() noexcept;

        [[nodiscard]] uint64 GetStride() const noexcept { return m_stride; }
        [[nodiscard]] uint32 GetSlotsPerPage() const noexcept { return m_slotsPerPage; }
        [[nodiscard]] uint32 GetPageCount() const noexcept
        {
            std::lock_guard lock(m_mutex);
            return static_cast<uint32>(m_pages.size());
        }
        [[nodiscard]] uint32 GetUnusablePageCount() const noexcept;

    private:
        struct Page
        {
            RHIBufferRef buffer;
            std::weak_ptr<const void> lease;
            std::optional<uint64> leaseSubmissionFloor;
            bool leaseSubmitted = false;
            GPUCompletionToken completion{};
            uint64 identity = 0;
            uint32 cursor = 0;
            PageState state = PageState::Free;
        };

        void PollCompletionsLocked() noexcept;
        [[nodiscard]] bool UploadRecordsLocked(
            const uint8* source, uint64 recordSize,
            std::span<FrameConstantUploadAllocation> allocations);
        [[nodiscard]] Page* AcquireRecordingPage();
        [[nodiscard]] bool CreatePage(Page& outPage);
        [[nodiscard]] static bool IsCompletionSatisfied(GPUCompletionStatus status) noexcept;
        [[nodiscard]] static bool IsTokenUsable(const GPUCompletionToken& token) noexcept;

        IRHIDevice* m_device = nullptr;
        RenderSubmissionTracker* m_tracker = nullptr;
        uint64 m_stride = 0;
        uint32 m_slotsPerPage = 0;
        uint64 m_nextPageIdentity = 1;
        std::string m_debugName;
        mutable std::mutex m_mutex;
        std::optional<size_t> m_recordingPage;
        std::vector<Page> m_pages;
    };
} // namespace RVX
