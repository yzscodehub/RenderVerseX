#pragma once

#include "RenderContracts/RenderWorkBudget.h"
#include "Resource/Cooked/VirtualGeometryPages.h"

#include <functional>
#include <list>
#include <memory>

namespace RVX::Resource
{
    struct VirtualGeometryPageTicket
    {
        uint64 generation = 0;
        uint64 requestId = 0;
        uint32 pageIndex = 0;

        bool operator==(const VirtualGeometryPageTicket&) const = default;
    };

    enum class VirtualGeometryPageStatus : uint8
    {
        Pending,
        Ready,
        Busy,         // Retry after polling, trimming, or releasing a payload.
        TooLarge,     // Cannot fit even if this budget were otherwise empty.
        InvalidPage,
        Unavailable,  // Retryable read, allocation or submission failure.
        Corrupt,      // Quarantined until a successful new Open.
        Cancelled,
        Stale,        // Replaced archive or invalidated budget epoch.
        Closed,
        NoWorkers
    };

    /** Immutable once published. The decoded charge follows the last owner,
     * including clients retaining an old CPU copy across eviction or Close. */
    class VirtualGeometryPagePayload final
    {
    public:
        [[nodiscard]] const std::vector<VirtualGeometryPageTriangle>& GetTriangles() const noexcept
        {
            return m_triangles;
        }

    private:
        friend class VirtualGeometryPageStream;
        VirtualGeometryPagePayload() = default;
        RenderWorkLease m_lease;
        std::vector<VirtualGeometryPageTriangle> m_triangles;
    };

    struct VirtualGeometryPageResult
    {
        VirtualGeometryPageStatus status = VirtualGeometryPageStatus::Closed;
        VirtualGeometryPageTicket ticket{};
        std::shared_ptr<const VirtualGeometryPagePayload> payload;
    };

    struct VirtualGeometryPageStreamStats
    {
        uint64 submitted = 0;
        uint64 coalesced = 0;
        uint64 hits = 0;
        uint64 published = 0;
        uint64 evicted = 0;
        uint64 cancelled = 0;
        uint64 stale = 0;
        uint64 unavailable = 0;
        uint64 corrupt = 0;
        uint32 inFlight = 0;
        uint32 residentPages = 0;
    };

    /**
     * Single owner, outside the Core worker pool. Keep JobSystem initialized
     * from submission through Stop. Only Open reads the directory synchronously.
     * Request and Poll never perform page IO or wait for an unfinished job.
     * The shared budget covers payloads and decode scratch, not directory metadata.
     */
    class VirtualGeometryPageStream final
    {
    public:
        VirtualGeometryPageStream(std::shared_ptr<RenderWorkBudget> budget,
                                  uint32 maxResidentPages, uint32 maxInFlight);
        ~VirtualGeometryPageStream();
        VirtualGeometryPageStream(const VirtualGeometryPageStream&) = delete;
        VirtualGeometryPageStream& operator=(const VirtualGeometryPageStream&) = delete;

        /** Failure preserves the current session. Success starts a fresh generation. */
        [[nodiscard]] bool Open(const std::filesystem::path& path,
                                const Hash::SHA256Digest& expectedMeshDigest,
                                const Hash::SHA256Digest& expectedDirectoryDigest,
                                std::string& outError);
        [[nodiscard]] std::shared_ptr<const VirtualGeometryPageArchive> GetArchive() const noexcept;
        [[nodiscard]] bool IsCurrent(VirtualGeometryPageTicket ticket) const noexcept;
        [[nodiscard]] VirtualGeometryPageResult Request(uint32 pageIndex);
        /** Duplicate requests share one ticket, one cancellation and one completion.
         * Cancelling queued work releases its lease now. Its slot stays occupied
         * until Poll collects the skipped callback, bounding the shared queue. */
        [[nodiscard]] bool Cancel(VirtualGeometryPageTicket ticket) noexcept;
        /** Collect one finished task, including stale or cancelled tasks. False leaves outResult alone. */
        [[nodiscard]] bool Poll(VirtualGeometryPageResult& outResult);
        /** Explicit pressure relief. A failed request never evicts a working page. */
        [[nodiscard]] bool EvictLeastRecentlyUsed() noexcept;
        [[nodiscard]] VirtualGeometryPageStreamStats GetStats() const noexcept;

        void Close() noexcept; // Invalidate immediately. Old jobs remain bounded until polled.
        void Stop() noexcept;  // Terminal. Wait only for reads already claimed by a worker.

    private:
        friend class VirtualGeometryPageStreamTestAccess;
        using PageReader = std::function<VirtualGeometryPageReadStatus(
            const VirtualGeometryPageArchive&, uint32, std::vector<VirtualGeometryPageTriangle>&, std::string&)>;
        struct Session;
        struct Pending;
        struct Slot;

        std::shared_ptr<RenderWorkBudget> m_budget;
        std::shared_ptr<const Session> m_session;
        std::vector<Slot> m_slots;
        std::list<uint32> m_lru;
        std::list<Pending> m_pending;
        PageReader m_read = &VirtualGeometryPageArchive::ReadPageChecked;
        VirtualGeometryPageStreamStats m_stats{};
        uint64 m_nextRequest = 1;
        uint32 m_maxResidentPages = 0;
        uint32 m_maxInFlight = 0;
        bool m_stopped = false;
    };
}
