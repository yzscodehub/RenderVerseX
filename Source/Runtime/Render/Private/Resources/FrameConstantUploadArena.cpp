#include "Resources/FrameConstantUploadArena.h"

#include "Core/Log.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <new>

namespace RVX
{
namespace
{
    constexpr uint64 RVX_MAX_DYNAMIC_CONSTANT_OFFSET =
        static_cast<uint64>(std::numeric_limits<uint32>::max());

    // Frame constants are consumed only by the graphics submission currently
    // being recorded. A completed point from another queue, or an older
    // graphics point, could make the page reusable while this work is still
    // executing. Require precisely one current graphics point and reject
    // terminally lost evidence before publishing the page as in flight.
    bool IsExactCurrentGraphicsSubmissionToken(
        const RenderSubmissionTracker& tracker,
        const GPUCompletionToken& token) noexcept
    {
        if (token.count != 1)
        {
            return false;
        }

        const GPUCompletionPoint point = token.points[0];
        return point.domain == GPUQueueDomain::Graphics &&
               point.value != 0 &&
               point.value == tracker.GetLastSubmittedValue(
                   GPUQueueDomain::Graphics) &&
               tracker.Query(token) != GPUCompletionStatus::Lost;
    }
}

bool FrameConstantUploadArena::Initialize(IRHIDevice* device,
                                          uint64 stride,
                                          uint32 slotsPerPage,
                                          std::string debugName)
{
    Shutdown();
    if (device == nullptr || stride == 0 || slotsPerPage == 0 ||
        stride > RVX_MAX_DYNAMIC_CONSTANT_OFFSET ||
        (slotsPerPage > 1 &&
         stride > RVX_MAX_DYNAMIC_CONSTANT_OFFSET / (slotsPerPage - 1)) ||
        stride > std::numeric_limits<uint64>::max() / slotsPerPage)
    {
        RVX_RENDER_ERROR("FrameConstantUploadArena: invalid page configuration");
        return false;
    }

    m_device = device;
    m_stride = stride;
    m_slotsPerPage = slotsPerPage;
    m_debugName = std::move(debugName);
    return true;
}

void FrameConstantUploadArena::Shutdown() noexcept
{
    m_recordingPage.reset();
    m_pages.clear();
    m_debugName.clear();
    m_nextPageIdentity = 1;
    m_slotsPerPage = 0;
    m_stride = 0;
    m_tracker = nullptr;
    m_device = nullptr;
}

void FrameConstantUploadArena::SetSubmissionTracker(RenderSubmissionTracker* tracker) noexcept
{
    std::lock_guard lock(m_mutex);
    if (tracker == m_tracker)
        return;

    // Tokens identify a domain/value only within the issuing timeline. A
    // replacement can legitimately report the same value as completed. Do
    // not query the outgoing borrowed tracker or adopt its recording pages.
    // Keep their buffers alive until the owner's quiescent Shutdown().
    m_recordingPage.reset();
    for (Page& page : m_pages)
    {
        if (page.state == PageState::InFlight || page.state == PageState::Recording ||
            !page.lease.expired())
            page.state = PageState::Unusable;
    }
    m_tracker = tracker;
}

std::shared_ptr<const void> FrameConstantUploadArena::PinRecordedPage(RHIBuffer* buffer)
{
    std::lock_guard lock(m_mutex);
    if (!buffer || !m_tracker || !m_device ||
        m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        return {};

    for (Page& page : m_pages)
    {
        if (page.buffer.Get() != buffer || page.state != PageState::Recording || page.cursor == 0)
            continue;
        const uint64 issued = m_tracker->GetLastSubmittedValue(GPUQueueDomain::Graphics);
        // Before the first submission, point 1 is only a nonblocking timeline
        // health probe. Only NotifySubmission can supply completion evidence.
        if (m_tracker->Query(GPUCompletionPoint{GPUQueueDomain::Graphics, issued ? issued : 1}) ==
            GPUCompletionStatus::Lost)
            return {};
        if (auto lease = page.lease.lock())
            return lease;
        try
        {
            auto lease = std::make_shared<const RHIBufferRef>(page.buffer);
            page.lease = lease;
            page.leaseSubmissionFloor = issued;
            page.leaseSubmitted = false;
            return lease;
        }
        catch (const std::bad_alloc&)
        {
            // The original one-shot recording remains usable without caching.
            return {};
        }
    }
    return {};
}

bool FrameConstantUploadArena::IsRecordedPageReusable(
    RHIBuffer* buffer, const std::shared_ptr<const void>& pin) const noexcept
{
    std::lock_guard lock(m_mutex);
    if (!buffer || !pin || !m_device || !m_tracker ||
        m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        return false;

    for (const Page& page : m_pages)
    {
        if (page.buffer.Get() != buffer)
            continue;
        if ((page.state != PageState::InFlight && page.state != PageState::Free) ||
            !page.leaseSubmitted || !page.leaseSubmissionFloor ||
            *page.leaseSubmissionFloor > m_tracker->GetLastSubmittedValue(GPUQueueDomain::Graphics))
            return false;

        // Check both the control block and the stored address. An aliasing
        // shared_ptr can match either independently without being this lease.
        const auto lease = page.lease.lock();
        if (lease != pin || lease.owner_before(pin) || pin.owner_before(lease))
            return false;
        // Pending is sufficient for read-only reuse. Each graph holds its own
        // strong lease until retirement, independent of the original fence.
        return m_tracker->Query(GPUCompletionPoint{
            GPUQueueDomain::Graphics, *page.leaseSubmissionFloor}) != GPUCompletionStatus::Lost;
    }
    return false;
}

bool FrameConstantUploadArena::IsCompletionSatisfied(GPUCompletionStatus status) noexcept
{
    return status == GPUCompletionStatus::Completed ||
           status == GPUCompletionStatus::CompatibilityWaitIdle;
}

bool FrameConstantUploadArena::IsTokenUsable(const GPUCompletionToken& token) noexcept
{
    if (token.count == 0 || token.count > token.points.size())
    {
        return false;
    }
    for (uint8 index = 0; index < token.count; ++index)
    {
        const GPUCompletionPoint point = token.points[index];
        if (!IsDeclaredGPUQueueDomain(point.domain) || point.value == 0 ||
            (index != 0 && token.points[index - 1].domain >= point.domain))
        {
            return false;
        }
    }
    return true;
}

void FrameConstantUploadArena::PollCompletions() noexcept
{
    std::lock_guard lock(m_mutex);
    PollCompletionsLocked();
}

void FrameConstantUploadArena::PollCompletionsLocked() noexcept
{
    // An earlier page may become free. Restore first-fit order after a poll.
    m_recordingPage.reset();
    for (Page& page : m_pages)
    {
        if (page.state != PageState::InFlight)
        {
            continue;
        }
        if (m_tracker == nullptr || !IsTokenUsable(page.completion))
        {
            page.state = PageState::Unusable;
            continue;
        }
        const GPUCompletionStatus status = m_tracker->Query(page.completion);
        if (IsCompletionSatisfied(status))
        {
            page.completion = {};
            page.cursor = 0;
            page.state = PageState::Free;
        }
        else if (status == GPUCompletionStatus::Lost)
        {
            page.state = PageState::Unusable;
        }
    }
}

bool FrameConstantUploadArena::CreatePage(Page& outPage)
{
    if (m_device == nullptr || m_stride == 0 || m_slotsPerPage == 0 ||
        m_stride > std::numeric_limits<uint64>::max() / m_slotsPerPage)
    {
        return false;
    }
    RHIBufferDesc desc;
    desc.size = m_stride * m_slotsPerPage;
    desc.usage = RHIBufferUsage::Constant;
    desc.memoryType = RHIMemoryType::Upload;
    desc.debugName = m_debugName.c_str();
    RHIBufferRef buffer = m_device->CreateBuffer(desc);
    if (!buffer)
    {
        RVX_RENDER_ERROR("FrameConstantUploadArena: failed to create '{}'", desc.debugName);
        return false;
    }
    outPage = {};
    outPage.buffer = std::move(buffer);
    outPage.identity = m_nextPageIdentity++;
    outPage.state = PageState::Recording;
    return true;
}

FrameConstantUploadArena::Page* FrameConstantUploadArena::AcquireRecordingPage()
{
    if (m_recordingPage)
    {
        Page& page = m_pages[*m_recordingPage];
        if (page.state == PageState::Recording && page.cursor < m_slotsPerPage)
        {
            return &page;
        }
    }

    PollCompletionsLocked();
    for (size_t index = 0; index < m_pages.size(); ++index)
    {
        Page& page = m_pages[index];
        if (page.state == PageState::Free)
        {
            if (!page.lease.expired())
                continue;
            // A replay may have lost its timeline after the original page
            // reached Free but before the last graph owner dropped its lease.
            if (page.leaseSubmissionFloor && m_tracker &&
                m_tracker->Query(GPUCompletionPoint{GPUQueueDomain::Graphics,
                    std::max<uint64>(1, *page.leaseSubmissionFloor)}) == GPUCompletionStatus::Lost)
            {
                page.state = PageState::Unusable;
                continue;
            }
            page.lease.reset();
            page.leaseSubmissionFloor.reset();
            page.leaseSubmitted = false;
            page.state = PageState::Recording;
            page.cursor = 0;
        }
        if (page.state == PageState::Recording && page.cursor < m_slotsPerPage)
        {
            m_recordingPage = index;
            return &page;
        }
    }
    Page page;
    if (!CreatePage(page))
    {
        return nullptr;
    }
    m_pages.emplace_back(std::move(page));
    m_recordingPage = m_pages.size() - 1;
    return &m_pages.back();
}

bool FrameConstantUploadArena::Allocate(const void* source,
                                        uint64 sourceSize,
                                        FrameConstantUploadAllocation& outAllocation)
{
    outAllocation = {};
    std::lock_guard lock(m_mutex);
    if (!source || sourceSize == 0 || sourceSize > m_stride)
    {
        return false;
    }
    return UploadRecordsLocked(static_cast<const uint8*>(source), sourceSize, {&outAllocation, 1});
}

bool FrameConstantUploadArena::AllocateBatch(
    const void* source, uint64 recordSize, uint32 count,
    std::vector<FrameConstantUploadAllocation>& outAllocations)
{
    outAllocations.clear();
    std::lock_guard lock(m_mutex);
    if (!source || count == 0 || recordSize == 0 || recordSize > m_stride ||
        recordSize > static_cast<uint64>(std::numeric_limits<std::ptrdiff_t>::max()) / count ||
        count > outAllocations.max_size())
    {
        return false;
    }
    try
    {
        std::vector<FrameConstantUploadAllocation> pending(count);
        if (UploadRecordsLocked(static_cast<const uint8*>(source), recordSize, pending))
        {
            outAllocations.swap(pending);
            return true;
        }
    }
    catch (...)
    {
        // Allocation or a backend operation failed after an earlier page
        // committed. Its slots stay reserved. No partial binding can escape.
    }
    return false;
}

bool FrameConstantUploadArena::UploadRecordsLocked(
    const uint8* source, uint64 recordSize,
    std::span<FrameConstantUploadAllocation> allocations)
{
    while (!allocations.empty())
    {
        if (!m_device || m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
            return false;
        Page* page = AcquireRecordingPage();
        if (!page || !page->buffer || page->cursor >= m_slotsPerPage)
            return false;

        const uint32 count = std::min(static_cast<uint32>(allocations.size()),
                                      m_slotsPerPage - page->cursor);
        const uint64 offset = static_cast<uint64>(page->cursor) * m_stride;
        const uint64 byteCount = m_stride * count;
        // Initialize bounds every slot start and page byte count. Keep the
        // address check here before publishing narrowed dynamic offsets.
        if (offset + (count - 1u) * m_stride > RVX_MAX_DYNAMIC_CONSTANT_OFFSET)
        {
            page->state = PageState::Unusable;
            return false;
        }
        // Keep a failed mapping or publication (including allocation failure
        // in a backend) out of both the next recording and the free list.
        page->state = PageState::Unusable;
        RHIMappedWriteAccess mapped = page->buffer->MapWriteRange(offset, byteCount);
        if (!mapped.IsValid())
            return false;
        auto* const destination = static_cast<uint8*>(mapped.GetData());
        if (recordSize == m_stride)
        {
            std::memcpy(destination, source, static_cast<size_t>(byteCount));
        }
        else
        {
            for (uint32 i = 0; i < count; ++i)
            {
                auto* const slot = destination + i * m_stride;
                std::memcpy(slot, source + i * recordSize, static_cast<size_t>(recordSize));
                std::memset(slot + recordSize, 0, static_cast<size_t>(m_stride - recordSize));
            }
        }
        if (!page->buffer->CommitMappedWriteRange(std::move(mapped)).IsPublished())
            return false;

        page->state = PageState::Recording;
        for (uint32 i = 0; i < count; ++i)
        {
            allocations[i] = {page->buffer, page->identity, page->cursor + i,
                              static_cast<uint32>(offset + i * m_stride)};
        }
        page->cursor += count;
        source += count * recordSize;
        allocations = allocations.subspan(count);
    }
    return true;
}

bool FrameConstantUploadArena::NotifySubmission(const GPUCompletionToken& completion) noexcept
{
    std::lock_guard lock(m_mutex);
    m_recordingPage.reset();
    const bool valid = m_tracker != nullptr &&
        IsTokenUsable(completion) &&
        IsExactCurrentGraphicsSubmissionToken(*m_tracker, completion);
    bool succeeded = valid;
    for (Page& page : m_pages)
    {
        if (page.state == PageState::Unusable)
            continue;
        const bool leased = !page.lease.expired();
        if (page.state != PageState::Recording && !leased)
            continue;
        // A replay may still reference a page after the original token
        // completed. A duplicate or invalid submission must not unlock it.
        if (!valid || (page.leaseSubmissionFloor &&
                       completion.points[0].value <= *page.leaseSubmissionFloor))
        {
            page.state = PageState::Unusable;
            succeeded = false;
            continue;
        }
        if (leased)
            page.leaseSubmissionFloor = completion.points[0].value;
        if (page.state != PageState::Recording)
            continue;
        page.leaseSubmitted = leased;
        page.completion = completion;
        page.state = PageState::InFlight;
    }
    return succeeded;
}

void FrameConstantUploadArena::ReleaseUnsubmittedFrame() noexcept
{
    std::lock_guard lock(m_mutex);
    m_recordingPage.reset();
    for (Page& page : m_pages)
    {
        if (page.state == PageState::Recording)
        {
            page.completion = {};
            page.cursor = 0;
            page.state = PageState::Free;
        }
    }
}

uint32 FrameConstantUploadArena::GetUnusablePageCount() const noexcept
{
    std::lock_guard lock(m_mutex);
    uint32 count = 0;
    for (const Page& page : m_pages)
    {
        count += page.state == PageState::Unusable ? 1u : 0u;
    }
    return count;
}
} // namespace RVX
