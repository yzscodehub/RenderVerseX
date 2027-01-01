#pragma once

#include "Core/Hash/SHA256.h"

#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace RVX::SceneGIReplay
{
    struct PlaneSummary
    {
        std::string sha256;
        uint32 traced = 0;
        uint32 shared = 0;
        uint32 differentPixels = 0;
        uint32 firstDifference = 0;
    };

    namespace Detail
    {
        inline constexpr uint32 RVX_PIXEL_BYTES = 8u;

        [[nodiscard]] inline bool FitsPlane(const uint8* data, uint64 bytes, uint32 width,
                                            uint32 height, uint32 pitch, uint32 pixelBytes = RVX_PIXEL_BYTES)
        {
            const uint64 rowBytes = uint64{width} * pixelBytes;
            if (!data || !width || !height || (pixelBytes != 4u && pixelBytes != 8u) || rowBytes > pitch ||
                uint64{width} * height > (std::numeric_limits<uint32>::max)())
                return false;
            // The last row need not include padding. With rowBytes <= pitch
            // the required extent is bounded by the product of two uint32s.
            const uint64 required = uint64{height - 1u} * pitch + rowBytes;
            return required <= bytes && required <= (std::numeric_limits<size_t>::max)();
        }

        [[nodiscard]] inline uint32 ReadHalf(const uint8* p)
        {
            return uint32{p[0]} | (uint32{p[1]} << 8u);
        }

        // Plan fields are exact binary16 integers in [0, 2047]. Reject
        // fractional significands before shifting rather than rounding them.
        [[nodiscard]] inline bool ReadPlanField(const uint8* p, uint32& value)
        {
            const uint32 bits = ReadHalf(p);
            if ((bits & 0x7fffu) == 0u)
            {
                value = 0;
                return true;
            }
            if (bits < 0x3c00u || bits >= 0x6800u)
                return false;
            const uint32 shift = 25u - (bits >> 10u);
            const uint32 significand = 1024u + (bits & 1023u);
            value = significand >> shift;
            return (value << shift) == significand;
        }

        [[nodiscard]] inline uint32 PlanScramble(uint32 tileId, uint32 seed)
        {
            uint32 h = tileId ^ ((seed >> 6u) * 0x9e3779b9u);
            h = (h ^ (h >> 16u)) * 0x7feb352du;
            h = (h ^ (h >> 15u)) * 0x846ca68bu;
            return h ^ (h >> 16u);
        }

        [[nodiscard]] inline bool ValidIncident(const uint8* pixel, uint32 alpha)
        {
            const bool background = (alpha & 0x7fffu) == 0u;
            if (!background && alpha != 0x3c00u && alpha != 0x3800u)
                return false;
            for (uint32 channel = 0; channel < 3u; ++channel)
            {
                const uint32 value = ReadHalf(pixel + 2u * channel);
                if ((value & 0x7fffu) == 0u)
                    continue;
                // Nonzero negative encodings sort above positive infinity.
                if (background || value >= 0x7c00u)
                    return false;
            }
            return true;
        }
    }

    [[nodiscard]] inline bool HashAttachment(const uint8* data, uint64 bytes, uint32 width,
                                             uint32 height, uint32 pitch, uint32 pixelBytes, std::string& hash)
    try
    {
        hash.clear();
        if (!Detail::FitsPlane(data, bytes, width, height, pitch, pixelBytes))
            return false;
        Hash::SHA256Hasher hasher;
        for (uint32 y = 0; y < height; ++y)
            hasher.Update(data + size_t{y} * pitch, size_t{width} * pixelBytes);
        hash = hasher.FinalizeHex();
        return true;
    }
    catch (const std::bad_alloc&)
    {
        return false;
    }

    [[nodiscard]] inline bool HashPlane(const uint8* data, uint64 bytes, uint32 width,
                                        uint32 height, uint32 pitch, std::string& hash)
    {
        return HashAttachment(data, bytes, width, height, pitch, Detail::RVX_PIXEL_BYTES, hash);
    }

    [[nodiscard]] inline bool HashMaterialPartition(const uint8* data, uint64 bytes, uint32 width,
                                                    uint32 height, uint32 pitch, const uint8* response,
                                                    uint64 responseBytes, uint32 responsePitch, std::string& hash)
    try
    {
        hash.clear();
        if (!Detail::FitsPlane(data, bytes, width, height, pitch, 4u) ||
            !Detail::FitsPlane(response, responseBytes, width, height, responsePitch))
            return false;
        // GBuffer3 clears to zero, as in the empty classification table.
        // Use the deferred response to exclude all non-receivers, including
        // shaded objects outside the diffuse GI domain, from the partition.
        constexpr uint32 background = 0xffffffffu;
        std::unordered_map<uint32, uint32> ids;
        std::vector<uint8> canonical(size_t{width} * 4u);
        Hash::SHA256Hasher hasher;
        for (uint32 y = 0; y < height; ++y)
        {
            const auto* row = data + size_t{y} * pitch;
            for (uint32 x = 0; x < width; ++x)
            {
                const auto offset = x * 4u;
                const uint32 slot = Detail::ReadHalf(row + offset) | (Detail::ReadHalf(row + offset + 2u) << 16u);
                uint32 id = background;
                const auto* receiver = response + size_t{y} * responsePitch + size_t{x} * 8u;
                const uint32 alpha = Detail::ReadHalf(receiver + 6u);
                if (alpha == 0x3c00u)
                {
                    if (slot == background) return false;
                    id = ids.try_emplace(slot, static_cast<uint32>(ids.size())).first->second;
                }
                else if (alpha != 0u)
                    return false;
                for (uint32 byte = 0; byte < 4u; ++byte)
                    canonical[offset + byte] = static_cast<uint8>(id >> (8u * byte));
            }
            hasher.Update(canonical.data(), canonical.size());
        }
        hash = hasher.FinalizeHex();
        return true;
    }
    catch (const std::bad_alloc&)
    {
        return false;
    }
    catch (const std::length_error&)
    {
        return false;
    }

    [[nodiscard]] inline bool InspectPlan(const uint8* data, uint64 bytes, uint32 width, uint32 height,
                                         uint32 pitch, uint32 seed, uint32 shared, std::string& hash)
    {
        hash.clear();
        constexpr uint32 limit = (std::numeric_limits<uint32>::max)();
        const uint64 pixels = uint64{width} * height;
        if (width > limit - 3u || height > limit - 3u || pixels > limit || shared > pixels)
            return false;
        const uint32 columns = (width + 3u) / 4u;
        const uint32 rows = (height + 3u) / 4u;
        if (!Detail::FitsPlane(data, bytes, columns, rows, pitch))
            return false;

        const uint32 stratum = seed ^ (seed >> 3u);
        uint64 population = 0;
        Hash::SHA256Hasher hasher;
        for (uint32 y = 0; y < rows; ++y)
        {
            const auto* row = data + size_t{y} * pitch;
            hasher.Update(row, size_t{columns} * Detail::RVX_PIXEL_BYTES);
            for (uint32 x = 0; x < columns; ++x)
            {
                const auto* tile = row + x * Detail::RVX_PIXEL_BYTES;
                uint32 low, high, phase, tag;
                if (!Detail::ReadPlanField(tile, low) || !Detail::ReadPlanField(tile + 2, high) ||
                    !Detail::ReadPlanField(tile + 4, phase) || !Detail::ReadPlanField(tile + 6, tag) ||
                    low > 255u || high > 255u || tag != 1024u + (seed & 1023u))
                    return false;
                const uint32 h = Detail::PlanScramble(y * columns + x, seed);
                if (phase != ((stratum ^ h) & 3u))
                    return false;
                uint32 mask = low | (high << 8u);
                if (!mask)
                    continue;
                if (4u * x + 3u >= width || 4u * y + 3u >= height)
                    return false;
                // Inspect actual receiver coordinates independently of the
                // shader's packed exclusion masks, including both self slots.
                const uint32 anchor = 5u + (phase & 1u) + 4u * (phase >> 1u);
                const uint32 self = (stratum ^ (h >> 8u)) & 7u;
                while (mask)
                {
                    const auto index = static_cast<uint32>(std::countr_zero(mask));
                    const uint32 px = 4u * x + index % 4u;
                    const uint32 py = 4u * y + index / 4u;
                    if (index == anchor || index % 8u == self ||
                        !px || !py || px == width - 1u || py == height - 1u)
                        return false;
                    mask &= mask - 1u;
                    ++population;
                }
            }
        }
        if (population != shared)
            return false;
        hash = hasher.FinalizeHex();
        return true;
    }

    struct PlanChanges
    {
        uint32 gained = 0;
        uint32 lost = 0;
        uint32 first = 0xffffffffu;
    };

    // Each plan is independently checked by InspectPlan for phase, tag and
    // legal lanes. Count changed *receivers*, even for equal populations.
    [[nodiscard]] inline bool ComparePlanMasks(const uint8* original, uint64 originalBytes, uint32 originalPitch,
                                              const uint8* repeat, uint64 repeatBytes, uint32 repeatPitch,
                                              uint32 columns, uint32 rows, PlanChanges& changes)
    {
        changes = {};
        if (uint64{columns} * rows > 0xffffffffu / 16u ||
            !Detail::FitsPlane(original, originalBytes, columns, rows, originalPitch) ||
            !Detail::FitsPlane(repeat, repeatBytes, columns, rows, repeatPitch))
            return false;
        PlanChanges result;
        for (uint32 y = 0; y < rows; ++y)
        {
            const uint8* a = original + size_t{y} * originalPitch;
            const uint8* b = repeat + size_t{y} * repeatPitch;
            for (uint32 x = 0; x < columns; ++x, a += 8u, b += 8u)
            {
                for (uint32 offset : {0u, 2u})
                {
                    uint32 before = 0, after = 0;
                    if (!Detail::ReadPlanField(a + offset, before) ||
                        !Detail::ReadPlanField(b + offset, after) || before > 255u || after > 255u)
                        return false;
                    if (before == after) continue;
                    if (result.first == 0xffffffffu) result.first = y * columns + x;
                    result.gained += static_cast<uint32>(std::popcount(after & ~before));
                    result.lost += static_cast<uint32>(std::popcount(before & ~after));
                }
            }
        }
        changes = result;
        return true;
    }

    [[nodiscard]] inline bool InspectPlane(const uint8* data, uint64 bytes, const uint8* reference,
                                           uint64 referenceBytes, uint32 width, uint32 height,
                                           uint32 pitch, PlaneSummary& result)
    {
        result = {};
        if (!Detail::FitsPlane(data, bytes, width, height, pitch) ||
            !Detail::FitsPlane(reference, referenceBytes, width, height, pitch))
            return false;
        PlaneSummary summary;
        Hash::SHA256Hasher hasher;
        for (uint32 y = 0; y < height; ++y)
        {
            const auto* row = data + size_t{y} * pitch;
            const auto* baseline = reference + size_t{y} * pitch;
            hasher.Update(row, size_t{width} * Detail::RVX_PIXEL_BYTES);
            for (uint32 x = 0; x < width; ++x)
            {
                const auto* pixel = row + x * Detail::RVX_PIXEL_BYTES;
                const uint32 alpha = Detail::ReadHalf(pixel + 6);
                if (!Detail::ValidIncident(pixel, alpha))
                    return false;
                summary.traced += alpha == 0x3c00u;
                summary.shared += alpha == 0x3800u;
                const auto* other = baseline + x * Detail::RVX_PIXEL_BYTES;
                if (pixel != other && std::memcmp(pixel, other, Detail::RVX_PIXEL_BYTES) != 0)
                {
                    if (!Detail::ValidIncident(other, Detail::ReadHalf(other + 6)))
                        return false;
                    if (summary.differentPixels == 0u)
                        summary.firstDifference = 1u + y * width + x;
                    ++summary.differentPixels;
                }
            }
        }
        summary.sha256 = hasher.FinalizeHex();
        result = std::move(summary);
        return true;
    }
}
