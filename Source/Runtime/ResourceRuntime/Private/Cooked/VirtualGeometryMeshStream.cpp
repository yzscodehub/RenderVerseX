#include "Resource/Cooked/VirtualGeometryMeshStream.h"

#include <algorithm>
#include <exception>
#include <utility>

namespace RVX::Resource
{
    namespace
    {
        using State = VirtualGeometryMeshState;
        using Status = VirtualGeometryPageStatus;
    }

    VirtualGeometryMeshStream::~VirtualGeometryMeshStream()
    {
        Stop();
    }

    bool VirtualGeometryMeshStream::Open(std::shared_ptr<RenderWorkBudget> budget,
                                          const VirtualGeometryStreamDesc& desc,
                                          std::string& outError)
    {
        const auto reject = [&](const char* error)
        {
            static_cast<void>(Fail(Status::InvalidPage));
            outError = error;
            return false;
        };
        if (m_state != State::Closed)
            return reject("Stop the preceding mesh stream before opening another archive");
        const auto& source = desc.source;
        if (!budget || !desc.maxResidentPages || !desc.maxInFlight || desc.path.empty() ||
            source.meshIndex == RVX_INVALID_INDEX || source.modelDigest == Hash::SHA256Digest{} ||
            source.meshDigest == Hash::SHA256Digest{} || desc.directoryDigest == Hash::SHA256Digest{})
            return reject("Missing mesh identity, archive, budget or stream capacity");

        try
        {
            m_limit = std::min(desc.maxInFlight, RVX_MAX_IN_FLIGHT);
            m_budget = std::move(budget);
            m_epoch = m_budget->GetSnapshot().epoch;
            m_pages = std::make_unique<VirtualGeometryPageStream>(m_budget, desc.maxResidentPages, m_limit);
            if (!m_pages->Open(desc.path, source.meshDigest, desc.directoryDigest, outError))
            {
                static_cast<void>(Fail(Status::Unavailable));
                return false;
            }

            const auto archive = m_pages->GetArchive();
            const auto pages = archive->GetPages();
            auto& meta = m_output.metadata;
            meta.modelDigest = source.modelDigest;
            meta.meshDigest = source.meshDigest;
            meta.meshIndex = source.meshIndex;
            meta.directoryDigest = desc.directoryDigest;
            // The archive reader already proves ordered meshes, dense global
            // cluster ranges and complete, non-overlapping section intervals.
            uint64 covered = 0;
            for (uint32 i = 0; i < pages.size(); ++i)
            {
                const auto& page = pages[i];
                if (page.meshIndex != source.meshIndex)
                    continue;
                if (!meta.pageCount)
                {
                    meta.firstPage = i;
                    meta.materialId = page.materialId;
                    m_firstCluster = page.firstCluster;
                    m_triangleCount = page.sectionTriangleCount;
                }
                if (page.sectionIndex != 0 || page.sectionFirstTriangle != 0 ||
                    page.materialId == RVX_INVALID_INDEX || page.materialId != meta.materialId ||
                    page.sectionTriangleCount != m_triangleCount || i != meta.firstPage + meta.pageCount ||
                    page.firstCluster != m_firstCluster + m_leafCount)
                    return reject("Expected one contiguous section and material for the selected mesh");
                covered += page.triangleCount;
                m_leafCount += page.clusterCount;
                ++meta.pageCount;
            }
            if (!meta.pageCount || !m_leafCount || !m_triangleCount || covered != m_triangleCount)
                return reject("No complete page range for the selected mesh");
            if (!CurrentEpoch())
            {
                static_cast<void>(Fail(Status::Stale));
                outError = "Mesh stream budget changed while opening the directory";
                return false;
            }
            m_outputBytes = uint64{m_leafCount} * sizeof(VirtualGeometryUploadLeaf) +
                            uint64{m_triangleCount} * sizeof(VirtualGeometryUploadTriangle);
            m_state = State::Streaming;
            m_status = Status::Pending;
            outError.clear();
            return true;
        }
        catch (const std::exception&)
        {
            static_cast<void>(Fail(Status::Unavailable));
            outError = "Cannot create a mesh stream";
            return false;
        }
    }

    bool VirtualGeometryMeshStream::CurrentEpoch() const noexcept
    {
        return m_budget && m_epoch == m_budget->GetSnapshot().epoch;
    }

    VirtualGeometryMeshState VirtualGeometryMeshStream::GetState() const noexcept
    {
        if ((m_state == State::Streaming || m_state == State::Ready) && !CurrentEpoch())
            return State::Fallback;
        return m_state;
    }

    VirtualGeometryPageStatus VirtualGeometryMeshStream::GetLastStatus() const noexcept
    {
        return m_state != GetState() ? Status::Stale : m_status;
    }

    VirtualGeometryPageStreamStats VirtualGeometryMeshStream::GetPageStats() const noexcept
    {
        return m_pages ? m_pages->GetStats() : VirtualGeometryPageStreamStats{};
    }

    const VirtualGeometryPreparedMesh* VirtualGeometryMeshStream::GetReady(
        const CookedMeshSourceIdentity& source) const noexcept
    {
        const auto& meta = m_output.metadata;
        if (GetState() != State::Ready || !m_lease.IsValid() || source.modelDigest != meta.modelDigest ||
            source.meshDigest != meta.meshDigest || source.meshIndex != meta.meshIndex)
            return nullptr;
        return &m_output;
    }

    bool VirtualGeometryMeshStream::Scatter(const VirtualGeometryPageResult& result)
    {
        const auto archive = m_pages->GetArchive();
        const auto index = result.ticket.pageIndex;
        const auto& meta = m_output.metadata;
        if (!archive || !result.payload || index < meta.firstPage || index - meta.firstPage >= meta.pageCount ||
            result.ticket.generation != meta.streamGeneration || !m_pages->IsCurrent(result.ticket))
            return false;

        const auto& page = archive->GetPages()[index];
        const auto& triangles = result.payload->GetTriangles();
        if (triangles.size() != page.triangleCount)
            return false;
        const auto clusters = archive->GetClusters();
        size_t cursor = 0;
        for (uint32 j = 0; j < page.clusterCount; ++j)
        {
            const uint32 global = page.firstCluster + j;
            const uint32 local = global - m_firstCluster;
            const auto& cluster = clusters[global];
            if (local >= m_output.leaves.size() || m_output.leaves[local].pageIndex != RVX_INVALID_INDEX ||
                cluster.firstTriangle != clusters[page.firstCluster].firstTriangle + cursor ||
                cluster.triangleCount > triangles.size() - cursor)
                return false;
            auto& leaf = m_output.leaves[local];
            leaf.boundsMin = cluster.boundsMin;
            leaf.boundsMax = cluster.boundsMax;
            leaf.triangleCount = cluster.triangleCount;
            leaf.pageIndex = index;
            for (uint32 k = 0; k < cluster.triangleCount; ++k)
            {
                const auto& triangle = triangles[cursor++];
                if (triangle.sourceTriangle >= m_output.triangles.size())
                    return false;
                // A page's own ordinal check cannot detect cross-page duplicates.
                // The in-place invalid sentinel avoids an additional coverage array.
                auto& target = m_output.triangles[triangle.sourceTriangle];
                if (target.leafIndex != RVX_INVALID_INDEX)
                    return false;
                target.indices = triangle.indices;
                target.leafIndex = local;
            }
        }
        if (cursor != triangles.size())
            return false;
        m_received += page.triangleCount;
        return true;
    }

    VirtualGeometryMeshState VirtualGeometryMeshStream::Fail(Status status) noexcept
    {
        // Close cancels but does not join workers. Stop owns the final drain.
        if (m_pages)
            m_pages->Close();
        m_output = {};
        m_lease.Reset();
        m_status = status;
        m_state = State::Fallback;
        return m_state;
    }

    VirtualGeometryMeshState VirtualGeometryMeshStream::Busy() noexcept
    {
        // If a read is in flight it can return capacity. With no such read,
        // a retained output plus even one page may never fit in this budget.
        if (!m_inFlight && ++m_busy >= RVX_BUSY_RETRIES)
            return Fail(Status::Busy);
        m_status = Status::Busy;
        return State::Streaming;
    }

    VirtualGeometryMeshState VirtualGeometryMeshStream::Pump()
    {
        if (m_state == State::Fallback)
        {
            VirtualGeometryPageResult discarded;
            while (m_pages && m_pages->Poll(discarded)) {}
            return m_state;
        }
        if (m_state == State::Closed)
            return m_state;
        if (!CurrentEpoch())
            return Fail(Status::Stale);
        if (m_state == State::Ready)
            return m_state;

        if (!m_lease.IsValid())
        {
            const auto admit = m_budget->TryAcquire(RenderWorkClass::Geometry, {.decoded = m_outputBytes}, m_lease);
            if (!CurrentEpoch())
                return Fail(Status::Stale);
            if (admit == RenderBudgetResult::Busy)
                return Busy();
            if (admit != RenderBudgetResult::Accepted)
                return Fail(admit == RenderBudgetResult::TooLarge ? Status::TooLarge : Status::Unavailable);
            try
            {
                m_output.leaves.resize(m_leafCount);
                m_output.triangles.resize(m_triangleCount);
                const uint64 allocated = uint64{m_output.leaves.capacity()} * sizeof(VirtualGeometryUploadLeaf) +
                                         uint64{m_output.triangles.capacity()} * sizeof(VirtualGeometryUploadTriangle);
                if (allocated != m_outputBytes && m_lease.TryResize({.decoded = allocated}) != RenderBudgetResult::Accepted)
                    return Fail(Status::TooLarge);
            }
            catch (const std::exception&)
            {
                return Fail(Status::Unavailable);
            }
            m_busy = 0;
        }

        m_status = Status::Pending;
        while (m_inFlight)
        {
            VirtualGeometryPageResult result;
            if (!m_pages->Poll(result))
                break;
            const auto end = m_tickets.begin() + m_inFlight;
            auto pending = std::find(m_tickets.begin(), end, result.ticket);
            if (pending == end)
                return Fail(Status::Stale);
            *pending = m_tickets[--m_inFlight];
            if (result.status != Status::Ready)
                return Fail(result.status);
            if (!Scatter(result))
                return Fail(CurrentEpoch() ? Status::Corrupt : Status::Stale);
            // Every page is consumed once. Do not retain decoded input copies
            // behind the output, even if the LRU has room for more.
            if (!m_pages->EvictLeastRecentlyUsed())
                return Fail(Status::Unavailable);
        }

        auto& meta = m_output.metadata;
        while (m_inFlight < m_limit && m_submitted < meta.pageCount)
        {
            const uint32 index = meta.firstPage + m_submitted;
            const auto request = m_pages->Request(index);
            if (request.status == Status::Busy)
                return Busy();
            // A fresh stream submits each page once, so a cache hit would
            // contradict the owner cursor and cannot be accepted as a new read.
            if (request.status != Status::Pending)
                return Fail(request.status == Status::Ready ? Status::Stale : request.status);
            if (!meta.streamGeneration)
                meta.streamGeneration = request.ticket.generation;
            if (request.ticket.pageIndex != index || !request.ticket.requestId || !meta.streamGeneration ||
                request.ticket.generation != meta.streamGeneration || !m_pages->IsCurrent(request.ticket))
                return Fail(Status::Stale);
            m_tickets[m_inFlight++] = request.ticket;
            ++m_submitted;
            m_busy = 0;
        }
        if (!CurrentEpoch() || !m_lease.IsValid())
            return Fail(Status::Stale);
        if (m_inFlight)
            return m_state;
        // Every ticket consumed exactly once, each ordinal in range and unique.
        // This cardinality proves coverage without an unbounded final scan.
        if (m_submitted != meta.pageCount || m_received != m_triangleCount)
            return Fail(Status::Corrupt);
        m_pages->Close();
        m_state = State::Ready;
        m_status = Status::Ready;
        return m_state;
    }

    void VirtualGeometryMeshStream::Cancel() noexcept
    {
        // Preserve the original cause of a failed stream. Fail closes the page
        // session immediately without joining a read already owned by a worker.
        if (m_state == State::Streaming || m_state == State::Ready)
            static_cast<void>(Fail(Status::Cancelled));
    }

    void VirtualGeometryMeshStream::Stop() noexcept
    {
        if (m_pages)
            m_pages->Stop();
        m_pages.reset();
        m_output = {};
        m_lease.Reset();
        m_budget.reset();
        m_epoch = m_outputBytes = 0;
        m_firstCluster = m_leafCount = m_triangleCount = 0;
        m_limit = m_inFlight = m_submitted = m_received = m_busy = 0;
        m_state = State::Closed;
        m_status = Status::Closed;
    }
}
