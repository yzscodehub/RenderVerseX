#include "Resource/Cooked/VirtualGeometryPageCache.h"

#include <algorithm>
#include <exception>
#include <utility>

namespace RVX::Resource
{
    static_assert(sizeof(VirtualGeometryPageTriangle) == VirtualGeometryPageFormat::RVX_TRIANGLE_BYTES);

    std::unique_ptr<VirtualGeometryPageCache> VirtualGeometryPageCache::Open(
        const std::filesystem::path& path,
        const Hash::SHA256Digest& expectedMeshDigest,
        const Hash::SHA256Digest& expectedDirectoryDigest,
        uint32 maxResidentPages, std::string& outError)
    {
        if (!maxResidentPages)
        {
            outError = "Virtual geometry page cache requires at least one slot";
            return {};
        }
        try
        {
            std::unique_ptr<VirtualGeometryPageCache> cache(new VirtualGeometryPageCache);
            if (!VirtualGeometryPageArchive::Open(path, expectedMeshDigest, expectedDirectoryDigest,
                                                  cache->m_archive, outError))
                return {};
            const size_t count = cache->m_archive.GetPages().size();
            if (!count || count >= RVX_QUARANTINED)
            {
                outError = "Invalid virtual geometry page cache directory";
                return {};
            }

            // Allocate all metadata before serving a request. A cache hit or
            // replacement only relinks indices and transfers the decoded vector.
            cache->m_limit = (std::min)(maxResidentPages, static_cast<uint32>(count));
            cache->m_lookup.assign(count, RVX_EMPTY);
            cache->m_slots.reserve(cache->m_limit);
            outError.clear();
            return cache;
        }
        catch (const std::exception&)
        {
            outError = "Cannot allocate virtual geometry page cache";
            return {};
        }
    }

    VirtualGeometryPageResidency VirtualGeometryPageCache::GetResidency(uint32 pageIndex) const noexcept
    {
        using State = VirtualGeometryPageResidency;
        if (pageIndex >= m_lookup.size())
            return State::InvalidPage;
        const uint32 entry = m_lookup[pageIndex];
        if (entry == RVX_EMPTY)
            return State::Missing;
        return entry == RVX_QUARANTINED ? State::Quarantined : State::Resident;
    }

    void VirtualGeometryPageCache::Touch(uint32 slotIndex) noexcept
    {
        if (slotIndex == m_newest)
            return;
        auto& slot = m_slots[slotIndex];
        if (slot.newer != RVX_EMPTY)
            m_slots[slot.newer].older = slot.older;
        if (slot.older != RVX_EMPTY)
            m_slots[slot.older].newer = slot.newer;
        if (m_oldest == slotIndex)
            m_oldest = slot.newer;

        slot.older = m_newest;
        slot.newer = RVX_EMPTY;
        if (m_newest != RVX_EMPTY)
            m_slots[m_newest].newer = slotIndex;
        else
            m_oldest = slotIndex;
        m_newest = slotIndex;
    }

    VirtualGeometryPageReadStatus VirtualGeometryPageCache::Acquire(
        uint32 pageIndex, std::span<const VirtualGeometryPageTriangle>& outPage, std::string& outError)
    {
        using Status = VirtualGeometryPageReadStatus;
        outPage = {};
        if (pageIndex >= m_lookup.size())
        {
            outError = "Virtual geometry page index out of range";
            return Status::InvalidPage;
        }
        auto& slotIndex = m_lookup[pageIndex];
        if (slotIndex == RVX_QUARANTINED)
        {
            outError = "Virtual geometry page quarantined after a content validation failure";
            return Status::Corrupt;
        }
        if (slotIndex == RVX_EMPTY)
        {
            // Read first: a missing file, short read or invalid page must
            // neither evict a good page nor publish a partially decoded one.
            std::vector<VirtualGeometryPageTriangle> decoded;
            const auto status = m_archive.ReadPageChecked(pageIndex, decoded, outError);
            if (status != Status::Ready)
            {
                if (status == Status::Corrupt)
                    slotIndex = RVX_QUARANTINED;
                return status;
            }
            if (m_slots.size() < m_limit)
            {
                slotIndex = static_cast<uint32>(m_slots.size());
                m_slots.emplace_back();
            }
            else
            {
                slotIndex = m_oldest;
                const auto& victim = m_slots[slotIndex];
                m_lookup[victim.page] = RVX_EMPTY;
                m_payloadBytes -= victim.triangles.size() * sizeof(VirtualGeometryPageTriangle);
            }
            auto& slot = m_slots[slotIndex];
            slot.page = pageIndex;
            slot.triangles = std::move(decoded);
            m_payloadBytes += slot.triangles.size() * sizeof(VirtualGeometryPageTriangle);
        }
        Touch(slotIndex);
        outPage = m_slots[slotIndex].triangles;
        outError.clear();
        return Status::Ready;
    }
}
