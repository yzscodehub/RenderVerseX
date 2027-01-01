#pragma once

#include "Resource/Cooked/VirtualGeometryPages.h"

#include <memory>
#include <span>
#include <string>
#include <vector>

namespace RVX::Resource
{
    enum class VirtualGeometryPageResidency : uint8
    {
        Missing,
        Resident,
        Quarantined,
        InvalidPage
    };

    // A single-consumer CPU cache bound to one verified archive for its entire
    // lifetime. Own it on the IO worker. Acquire may block on a cache miss.
    // A new Open never inherits residency or quarantine from another instance.
    class VirtualGeometryPageCache final
    {
    public:
        [[nodiscard]] static std::unique_ptr<VirtualGeometryPageCache> Open(
            const std::filesystem::path& path,
            const Hash::SHA256Digest& expectedMeshDigest,
            const Hash::SHA256Digest& expectedDirectoryDigest,
            uint32 maxResidentPages, std::string& outError);

        VirtualGeometryPageCache(const VirtualGeometryPageCache&) = delete;
        VirtualGeometryPageCache& operator=(const VirtualGeometryPageCache&) = delete;

        [[nodiscard]] const VirtualGeometryPageArchive& GetArchive() const noexcept { return m_archive; }
        [[nodiscard]] uint32 GetPageLimit() const noexcept { return m_limit; }
        [[nodiscard]] uint32 GetResidentPageCount() const noexcept { return static_cast<uint32>(m_slots.size()); }
        // Decoded triangle payload only. The directory, slot metadata, allocator
        // overhead and one in-progress page read are separate from this count.
        [[nodiscard]] uint64 GetResidentPayloadBytes() const noexcept { return m_payloadBytes; }

        // Inspecting a page does not update the least recently used order.
        [[nodiscard]] VirtualGeometryPageResidency GetResidency(uint32 pageIndex) const noexcept;

        // The borrow is valid until the next Acquire or cache destruction.
        // Failure clears the span and leaves previously resident pages intact.
        // Only a verified bad payload is quarantined for this cache's lifetime.
        [[nodiscard]] VirtualGeometryPageReadStatus Acquire(
            uint32 pageIndex, std::span<const VirtualGeometryPageTriangle>& outPage, std::string& outError);

    private:
        static constexpr uint32 RVX_EMPTY = 0xffffffffu;
        static constexpr uint32 RVX_QUARANTINED = 0xfffffffeu;

        struct Slot
        {
            uint32 page = RVX_EMPTY;
            uint32 newer = RVX_EMPTY;
            uint32 older = RVX_EMPTY;
            std::vector<VirtualGeometryPageTriangle> triangles;
        };

        VirtualGeometryPageCache() = default;
        void Touch(uint32 slotIndex) noexcept;

        VirtualGeometryPageArchive m_archive;
        std::vector<uint32> m_lookup;
        std::vector<Slot> m_slots;
        uint32 m_limit = 0;
        uint32 m_newest = RVX_EMPTY;
        uint32 m_oldest = RVX_EMPTY;
        uint64 m_payloadBytes = 0;
    };
}
