#include "Resource/Cooked/VirtualGeometryPageStream.h"

#include "Core/Job/JobSystem.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <utility>

namespace RVX::Resource
{
    namespace
    {
        using Status = VirtualGeometryPageStatus;
        using Result = VirtualGeometryPageResult;

        // Tickets from two streams must never identify each other's work.
        uint64 NextGeneration() noexcept
        {
            static std::atomic<uint64> s_nextGeneration{1};
            uint64 next = s_nextGeneration.load(std::memory_order_relaxed);
            while (next && !s_nextGeneration.compare_exchange_weak(
                       next, next + 1, std::memory_order_relaxed))
            {
            }
            return next; // Exhaustion latches at zero.
        }
    }

    struct VirtualGeometryPageStream::Session
    {
        VirtualGeometryPageArchive archive;
        uint64 generation = 0;
        uint64 budgetEpoch = 0;
    };

    struct VirtualGeometryPageStream::Pending
    {
        // The job pool cannot remove a queued callback. Either owner cancellation
        // or the worker claims exclusive access to the inputs, never both.
        struct Work
        {
            enum class Phase : uint8 { Queued, Running, Skipped, Cancelling };
            std::atomic<Phase> phase{Phase::Queued};
            std::shared_ptr<const Session> session;
            PageReader read;
            RenderWorkLease reservation;

            bool Begin() noexcept
            {
                auto expected = Phase::Queued;
                return phase.compare_exchange_strong(expected, Phase::Running);
            }

            bool Cancel() noexcept
            {
                auto expected = Phase::Queued;
                if (phase.compare_exchange_strong(expected, Phase::Skipped))
                {
                    reservation.Reset();
                    read = nullptr;
                    session.reset();
                    return true;
                }
                return expected == Phase::Running &&
                       phase.compare_exchange_strong(expected, Phase::Cancelling);
            }

            bool IsCancelled() const noexcept
            {
                const auto current = phase.load();
                return current == Phase::Skipped || current == Phase::Cancelling;
            }
        };

        VirtualGeometryPageTicket ticket{};
        std::shared_ptr<Work> work;
        std::future<Result> completion;
    };

    struct VirtualGeometryPageStream::Slot
    {
        VirtualGeometryPageTicket ticket{};
        std::shared_ptr<const VirtualGeometryPagePayload> payload;
        std::list<uint32>::iterator position{};
        bool quarantined = false;
    };

    VirtualGeometryPageStream::VirtualGeometryPageStream(
        std::shared_ptr<RenderWorkBudget> budget, uint32 maxResidentPages, uint32 maxInFlight)
        : m_budget(std::move(budget)), m_maxResidentPages(maxResidentPages), m_maxInFlight(maxInFlight)
    {
    }

    VirtualGeometryPageStream::~VirtualGeometryPageStream()
    {
        Stop();
    }

    bool VirtualGeometryPageStream::Open(
        const std::filesystem::path& path, const Hash::SHA256Digest& expectedMeshDigest,
        const Hash::SHA256Digest& expectedDirectoryDigest, std::string& outError)
    {
        if (m_stopped || !m_budget || !m_maxResidentPages || !m_maxInFlight)
        {
            outError = "Page stream requires a budget, positive limits and a live owner";
            return false;
        }
        try
        {
            auto next = std::make_shared<Session>();
            if (!VirtualGeometryPageArchive::Open(path, expectedMeshDigest, expectedDirectoryDigest,
                                                  next->archive, outError))
                return false;
            std::vector<Slot> slots(next->archive.GetPages().size());
            next->generation = NextGeneration();
            if (!next->generation)
            {
                outError = "Virtual geometry stream generations exhausted";
                return false;
            }
            next->budgetEpoch = m_budget->GetSnapshot().epoch;
            Close();
            m_slots.swap(slots);
            m_session = std::move(next);
            m_nextRequest = 1;
            return true;
        }
        catch (const std::exception&)
        {
            outError = "Cannot allocate virtual geometry page stream";
            return false;
        }
    }

    std::shared_ptr<const VirtualGeometryPageArchive> VirtualGeometryPageStream::GetArchive() const noexcept
    {
        if (!m_session)
            return {};
        return {m_session, &m_session->archive};
    }

    bool VirtualGeometryPageStream::IsCurrent(VirtualGeometryPageTicket ticket) const noexcept
    {
        if (!m_session || ticket.generation != m_session->generation || !ticket.requestId ||
            ticket.pageIndex >= m_slots.size() || m_session->budgetEpoch != m_budget->GetSnapshot().epoch)
            return false;
        if (m_slots[ticket.pageIndex].ticket == ticket)
            return true;
        return std::any_of(m_pending.begin(), m_pending.end(), [ticket](const Pending& job)
        {
            return job.ticket == ticket && !job.work->IsCancelled();
        });
    }

    VirtualGeometryPageResult VirtualGeometryPageStream::Request(uint32 pageIndex)
    {
        if (!m_session)
            return {};
        VirtualGeometryPageTicket ticket{m_session->generation, 0, pageIndex};
        if (m_session->budgetEpoch != m_budget->GetSnapshot().epoch)
            return {Status::Stale, ticket, {}};
        if (pageIndex >= m_slots.size())
            return {Status::InvalidPage, ticket, {}};
        auto& slot = m_slots[pageIndex];
        if (slot.quarantined)
            return {Status::Corrupt, ticket, {}};
        if (slot.payload)
        {
            m_lru.splice(m_lru.begin(), m_lru, slot.position);
            ++m_stats.hits;
            return {Status::Ready, slot.ticket, slot.payload};
        }
        for (const auto& job : m_pending)
        {
            if (job.ticket.generation == ticket.generation && job.ticket.pageIndex == pageIndex &&
                !job.work->IsCancelled())
            {
                ++m_stats.coalesced;
                return {Status::Pending, job.ticket, {}};
            }
        }
        auto& jobs = JobSystem::Get();
        if (!jobs.IsInitialized() || !jobs.GetWorkerCount())
            return {Status::NoWorkers, ticket, {}};
        if (m_pending.size() >= m_maxInFlight)
            return {Status::Busy, ticket, {}};
        if (!m_nextRequest)
            return {Status::Stale, ticket, {}};

        // ReadPageChecked holds the input, decoded triangles and its duplicate
        // detection table simultaneously. Only decoded triangles survive the read.
        const auto& page = m_session->archive.GetPages()[pageIndex];
        const uint64 decoded = uint64{page.triangleCount} * sizeof(VirtualGeometryPageTriangle);
        const uint64 scratch = uint64{page.triangleCount} * sizeof(uint32);
        RenderWorkLease lease;
        const auto admission = m_budget->TryAcquire(
            RenderWorkClass::Geometry, {.io = page.byteCount, .decoded = decoded + scratch}, lease);
        if (admission == RenderBudgetResult::TooLarge)
            return {Status::TooLarge, ticket, {}};
        if (admission == RenderBudgetResult::Busy)
            return {Status::Busy, ticket, {}};
        if (admission != RenderBudgetResult::Accepted || m_session->budgetEpoch != m_budget->GetSnapshot().epoch)
            return {Status::Stale, ticket, {}};

        // Allocate the owner record before submitting. No job can be lost if
        // allocation or queue admission throws, even during shutdown.
        ticket.requestId = m_nextRequest++;
        try
        {
            auto& job = m_pending.emplace_back();
            job.ticket = ticket;
            job.work = std::make_shared<Pending::Work>();
            job.work->session = m_session;
            job.work->read = m_read;
            job.work->reservation = std::move(lease);
            JobSubmissionDesc desc;
            desc.category = "Resource.VirtualGeometryPage";
            job.completion = jobs.SubmitWithResult(
                [input = job.work, ticket, decoded]() -> Result
                {
                    if (!input->Begin())
                        return {Status::Cancelled, ticket, {}};
                    // Release all inputs before making the future ready. Stop
                    // waits for this path but never for a skipped callback.
                    auto session = std::move(input->session);
                    auto read = std::move(input->read);
                    RenderWorkLease work = std::move(input->reservation);
                    if (input->IsCancelled())
                        return {Status::Cancelled, ticket, {}};
                    if (!work.IsValid())
                        return {Status::Stale, ticket, {}};

                    std::shared_ptr<VirtualGeometryPagePayload> payload(new VirtualGeometryPagePayload);
                    std::string error;
                    const auto status = read(session->archive, ticket.pageIndex, payload->m_triangles, error);
                    if (input->IsCancelled())
                        return {Status::Cancelled, ticket, {}};
                    if (status == VirtualGeometryPageReadStatus::Corrupt)
                        return {Status::Corrupt, ticket, {}};
                    if (status != VirtualGeometryPageReadStatus::Ready ||
                        payload->m_triangles.size() != session->archive.GetPages()[ticket.pageIndex].triangleCount)
                        return {Status::Unavailable, ticket, {}};
                    if (work.TryResize({.decoded = decoded}) != RenderBudgetResult::Accepted)
                        return {Status::Stale, ticket, {}};

                    payload->m_lease = std::move(work);
                    return {Status::Ready, ticket, std::move(payload)};
                }, desc);
        }
        catch (...)
        {
            if (!m_pending.empty() && m_pending.back().ticket == ticket)
                m_pending.pop_back();
            ++m_stats.unavailable;
            return {Status::Unavailable, ticket, {}};
        }
        ++m_stats.submitted;
        return {Status::Pending, ticket, {}};
    }

    bool VirtualGeometryPageStream::Cancel(VirtualGeometryPageTicket ticket) noexcept
    {
        for (const auto& job : m_pending)
        {
            if (job.ticket == ticket)
                return job.work->Cancel();
        }
        return false;
    }

    bool VirtualGeometryPageStream::Poll(VirtualGeometryPageResult& outResult)
    {
        const auto done = std::find_if(m_pending.begin(), m_pending.end(), [](const Pending& job)
        {
            return job.completion.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        });
        if (done == m_pending.end())
            return false;

        const auto ticket = done->ticket;
        Result result{Status::Unavailable, ticket, {}};
        try
        {
            result = done->completion.get();
        }
        catch (...)
        {
            // A worker exception is retryable and cannot poison a page.
        }
        if (!m_session || ticket.generation != m_session->generation ||
            m_session->budgetEpoch != m_budget->GetSnapshot().epoch)
            result = {Status::Stale, ticket, {}};
        else if (done->work->IsCancelled())
            result = {Status::Cancelled, ticket, {}};
        m_pending.erase(done);

        if (result.status == Status::Ready)
        {
            try
            {
                m_lru.push_front(ticket.pageIndex);
                auto& slot = m_slots[ticket.pageIndex];
                slot.position = m_lru.begin();
                slot.ticket = ticket;
                slot.payload = result.payload;
                if (m_lru.size() > m_maxResidentPages)
                    static_cast<void>(EvictLeastRecentlyUsed());
                ++m_stats.published;
            }
            catch (const std::bad_alloc&)
            {
                result = {Status::Unavailable, ticket, {}};
            }
        }
        switch (result.status)
        {
        case Status::Corrupt:
            m_slots[ticket.pageIndex].quarantined = true;
            ++m_stats.corrupt;
            break;
        case Status::Unavailable: ++m_stats.unavailable; break;
        case Status::Stale: ++m_stats.stale; break;
        case Status::Cancelled: ++m_stats.cancelled; break;
        default: break;
        }
        outResult = std::move(result);
        return true;
    }

    bool VirtualGeometryPageStream::EvictLeastRecentlyUsed() noexcept
    {
        if (m_lru.empty())
            return false;
        m_slots[m_lru.back()] = {};
        m_lru.pop_back();
        ++m_stats.evicted;
        return true;
    }

    VirtualGeometryPageStreamStats VirtualGeometryPageStream::GetStats() const noexcept
    {
        auto stats = m_stats;
        stats.inFlight = static_cast<uint32>(m_pending.size());
        stats.residentPages = static_cast<uint32>(m_lru.size());
        return stats;
    }

    void VirtualGeometryPageStream::Close() noexcept
    {
        for (const auto& job : m_pending)
            job.work->Cancel();
        m_session.reset();
        std::vector<Slot>().swap(m_slots);
        m_lru.clear();
    }

    void VirtualGeometryPageStream::Stop() noexcept
    {
        m_stopped = true;
        Close();
        for (auto& job : m_pending)
        {
            if (job.work->phase.load() == Pending::Work::Phase::Skipped)
                continue;
            try
            {
                static_cast<void>(job.completion.get());
            }
            catch (...)
            {
                // No result can be published after Stop.
            }
        }
        m_pending.clear();
    }
}
