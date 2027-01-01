#pragma once

#include "Core/Hash/SHA256.h"
#include "Core/Types.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace RVX::Test::Grid
{
    struct Record
    {
        uint64 offset = 0;
        uint32 size = 0;
        uint32 vertices = 0;
        uint32 indices = 0;
        uint32 level = 0;
        std::array<float, 3> lower{};
        std::array<float, 3> upper{};
        double error = 0.0;
        Hash::SHA256Digest digest{};
        // Bytes read from pages.bin before decoding and excluding padding.
        uint32 storedSize = 0;
    };

    struct Page
    {
        std::vector<std::array<float, 3>> positions;
        std::vector<uint16> indices;
    };

    class Archive final
    {
    public:
        Archive(const std::filesystem::path& directory, const Hash::SHA256Digest& expectedSource,
                const Hash::SHA256Digest& expectedIndex)
        {
            std::error_code pathError;
            const auto root = std::filesystem::absolute(directory, pathError);
            if (pathError)
                throw std::runtime_error("Could not resolve grid archive directory");
            m_pagesPath = root / "pages.bin";

            std::ifstream index(root / "hierarchy.bin", std::ios::binary | std::ios::ate);
            const uint64 indexSize = StreamSize(index);
            if (indexSize < IndexSize(1, false) || indexSize > IndexSize(RVX_MAX_GROUPS, true))
                throw std::runtime_error("Grid index size outside format limits");
            index.seekg(0);
            const auto bytes = ReadBytes(index, static_cast<size_t>(indexSize));
            if (Hash::ComputeSHA256(bytes.data(), bytes.size()) != expectedIndex)
                throw std::runtime_error("Index differs from the selected geometry cut");

            constexpr std::array<uint8, 7> magic{'R', 'V', 'X', 'G', 'R', 'I', 'D'};
            m_packed = bytes[magic.size()] == '2';
            const uint64 alignment = m_packed ? RVX_PACKED_ALIGNMENT : RVX_RAW_ALIGNMENT;
            if (!std::equal(magic.begin(), magic.end(), bytes.begin()) ||
                bytes[magic.size()] != (m_packed ? '2' : '1') ||
                WordAt(bytes.data() + 8, 4) != (m_packed ? 2u : 1u) ||
                WordAt(bytes.data() + 16, 4) != RVX_LEVELS ||
                WordAt(bytes.data() + 20, 4) != RVX_RECORD_SIZE ||
                WordAt(bytes.data() + 24, 4) != alignment ||
                WordAt(bytes.data() + 28, 4) != (m_packed ? 1u : 0u))
                throw std::runtime_error("Invalid grid index header");

            m_groups = static_cast<uint32>(WordAt(bytes.data() + 12, 4));
            if (m_groups == 0 || m_groups > RVX_MAX_GROUPS || indexSize != IndexSize(m_groups, m_packed))
                throw std::runtime_error("Invalid grid index group count");
            const size_t hashOffset = bytes.size() - Hash::RVX_SHA256_DIGEST_SIZE;
            if (DigestAt(bytes.data() + 32) != expectedSource ||
                DigestAt(bytes.data() + hashOffset) != Hash::ComputeSHA256(bytes.data(), hashOffset))
                throw std::runtime_error("Grid index digest mismatch");

            std::ifstream pages(m_pagesPath, std::ios::binary | std::ios::ate);
            m_pagesSize = StreamSize(pages);
            uint64 nextOffset = 0;
            m_records.reserve(static_cast<size_t>(m_groups) * RVX_LEVELS);
            const uint8* cursor = bytes.data() + RVX_HEADER_SIZE;
            for (uint32 group = 0; group < m_groups; ++group)
            {
                Record fine;
                double priorError = 0.0;
                for (uint32 level = 0; level < RVX_LEVELS; ++level, cursor += RVX_RECORD_SIZE)
                {
                    Record record = DecodeRecord(cursor);
                    ValidateRecord(record, level);
                    record.storedSize = m_packed ? record.vertices * 2u : record.size;
                    if (m_packed &&
                        (static_cast<double>(record.upper[0]) - record.lower[0] != 2.0 ||
                         static_cast<double>(record.upper[2]) - record.lower[2] != 2.0))
                        throw std::runtime_error("Packed grid page requires a two metre XZ extent");
                    if (level == 0)
                        fine = record;
                    if (record.lower != fine.lower || record.upper != fine.upper || record.error < priorError)
                        throw std::runtime_error("Grid levels disagree on bounds or error order");

                    const uint64 alignedSize =
                        (static_cast<uint64>(record.storedSize) + alignment - 1) / alignment * alignment;
                    if (record.offset != nextOffset || nextOffset > m_pagesSize ||
                        alignedSize > m_pagesSize - nextOffset)
                        throw std::runtime_error("Invalid grid page range");
                    nextOffset += alignedSize;
                    priorError = record.error;
                    m_records.push_back(record);
                }
            }
            if (nextOffset != m_pagesSize)
                throw std::runtime_error("Grid pages size does not match index");
            if (m_packed)
                ReadTemplates(cursor);
        }

        [[nodiscard]] uint32 GroupCount() const noexcept { return m_groups; }

        [[nodiscard]] const Record& Get(uint32 group, uint32 level) const
        {
            if (group >= m_groups || level >= RVX_LEVELS)
                throw std::runtime_error("Grid page group or level out of range");
            return m_records[static_cast<size_t>(group) * RVX_LEVELS + level];
        }

        [[nodiscard]] Page Load(uint32 group, uint32 level) const
        {
            const Record& record = Get(group, level);
            // Every request uses its own stream and file position.
            std::ifstream stream(m_pagesPath, std::ios::binary | std::ios::ate);
            if (StreamSize(stream) != m_pagesSize)
                throw std::runtime_error("Grid pages file changed size");
            stream.seekg(static_cast<std::streamoff>(record.offset));
            auto bytes = ReadBytes(stream, record.storedSize);
            if (m_packed)
                bytes = DecodePackedPage(record, bytes);
            if (Hash::ComputeSHA256(bytes.data(), bytes.size()) != record.digest)
                throw std::runtime_error("Grid page digest mismatch");

            Page page;
            page.positions.resize(record.vertices);
            page.indices.resize(record.indices);
            const uint8* cursor = bytes.data();
            std::array<float, 3> lower = record.upper;
            std::array<float, 3> upper = record.lower;
            for (auto& position : page.positions)
            {
                for (size_t axis = 0; axis < position.size(); ++axis, cursor += 4)
                {
                    const float value = FloatAt(cursor);
                    if (!std::isfinite(value) || value < record.lower[axis] || value > record.upper[axis])
                        throw std::runtime_error("Grid vertex outside page bounds");
                    position[axis] = value;
                    lower[axis] = std::min(lower[axis], value);
                    upper[axis] = std::max(upper[axis], value);
                }
            }
            if (lower[0] != record.lower[0] || upper[0] != record.upper[0] ||
                lower[2] != record.lower[2] || upper[2] != record.upper[2] ||
                (level == 0 && (lower[1] != record.lower[1] || upper[1] != record.upper[1])))
                throw std::runtime_error("Grid page extent does not match index");

            for (auto& vertex : page.indices)
            {
                vertex = static_cast<uint16>(WordAt(cursor, 2));
                cursor += 2;
                if (vertex >= record.vertices)
                    throw std::runtime_error("Grid triangle index out of range");
            }
            for (size_t i = 0; i < page.indices.size(); i += 3)
            {
                const auto& first = page.positions[page.indices[i]];
                const auto& second = page.positions[page.indices[i + 1]];
                const auto& third = page.positions[page.indices[i + 2]];
                const double secondX = static_cast<double>(second[0]) - first[0];
                const double thirdX = static_cast<double>(third[0]) - first[0];
                const double secondZ = static_cast<double>(second[2]) - first[2];
                const double thirdZ = static_cast<double>(third[2]) - first[2];
                if (secondZ * thirdX - secondX * thirdZ <= 0.0)
                    throw std::runtime_error("Grid triangle has invalid +Y winding or is degenerate");
            }
            return page;
        }

    private:
        static constexpr uint32 RVX_MAX_GROUPS = 16384;
        static constexpr uint32 RVX_LEVELS = 4;
        static constexpr uint64 RVX_HEADER_SIZE = 64;
        static constexpr uint64 RVX_RECORD_SIZE = 88;
        static constexpr uint64 RVX_RAW_ALIGNMENT = 4096;
        static constexpr uint64 RVX_PACKED_ALIGNMENT = 64;
        static constexpr uint32 RVX_GRID_SIDE = 33;
        static constexpr std::array<uint32, RVX_LEVELS> RVX_VERTEX_COUNTS{1089, 353, 177, 137};
        static constexpr std::array<uint32, RVX_LEVELS> RVX_INDEX_COUNTS{6144, 1728, 672, 432};
        static constexpr uint64 RVX_TEMPLATE_SIZE = []()
        {
            uint64 size = 0;
            for (uint32 level = 0; level < RVX_LEVELS; ++level)
                size += 2u * (RVX_VERTEX_COUNTS[level] + RVX_INDEX_COUNTS[level]);
            return size;
        }();
        static_assert(RVX_TEMPLATE_SIZE == 21464);

        struct PackedTemplate
        {
            std::vector<uint16> ordinals;
            std::vector<uint8> indexBytes;
        };

        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
        static_assert(sizeof(double) == 8 && std::numeric_limits<double>::is_iec559);

        static uint64 IndexSize(uint32 groups, bool packed) noexcept
        {
            return RVX_HEADER_SIZE + static_cast<uint64>(groups) * RVX_LEVELS * RVX_RECORD_SIZE +
                   (packed ? RVX_TEMPLATE_SIZE : 0) + Hash::RVX_SHA256_DIGEST_SIZE;
        }

        static uint64 StreamSize(std::ifstream& stream)
        {
            const auto position = stream.tellg();
            if (position == std::ifstream::pos_type(-1))
                throw std::runtime_error("Could not read grid archive file size");
            return static_cast<uint64>(static_cast<std::streamoff>(position));
        }

        static std::vector<uint8> ReadBytes(std::ifstream& stream, size_t size)
        {
            std::vector<uint8> bytes(size);
            if (!stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)))
                throw std::runtime_error("Could not read complete grid archive record");
            return bytes;
        }

        static uint64 WordAt(const uint8* bytes, size_t count) noexcept
        {
            uint64 value = 0;
            for (size_t i = 0; i < count; ++i)
                value |= static_cast<uint64>(bytes[i]) << (8 * i);
            return value;
        }

        static float FloatAt(const uint8* bytes) noexcept
        {
            return std::bit_cast<float>(static_cast<uint32>(WordAt(bytes, 4)));
        }

        static Hash::SHA256Digest DigestAt(const uint8* bytes) noexcept
        {
            Hash::SHA256Digest digest;
            std::copy_n(bytes, digest.size(), digest.begin());
            return digest;
        }

        void ReadTemplates(const uint8* cursor)
        {
            const auto* end = cursor + RVX_TEMPLATE_SIZE;
            for (uint32 level = 0; level < RVX_LEVELS; ++level)
            {
                auto& layout = m_templates[level];
                const auto vertices = RVX_VERTEX_COUNTS[level];
                const auto indices = RVX_INDEX_COUNTS[level];
                if (static_cast<size_t>(end - cursor) < size_t(vertices + indices) * 2u)
                    throw std::runtime_error("Truncated packed grid template");
                layout.ordinals.reserve(vertices);
                for (uint32 i = 0; i < vertices; ++i, cursor += 2)
                {
                    const auto ordinal = static_cast<uint16>(WordAt(cursor, 2));
                    if (ordinal >= RVX_GRID_SIDE * RVX_GRID_SIDE ||
                        (!layout.ordinals.empty() && ordinal <= layout.ordinals.back()))
                        throw std::runtime_error("Invalid packed grid template ordinal");
                    layout.ordinals.push_back(ordinal);
                }
                for (uint32 i = 0; i < indices; ++i)
                    if (WordAt(cursor + i * 2u, 2) >= vertices)
                        throw std::runtime_error("Packed grid template index out of range");
                layout.indexBytes.assign(cursor, cursor + indices * 2u);
                cursor += indices * 2u;
            }
            if (cursor != end)
                throw std::runtime_error("Unexpected packed grid template bytes");
        }

        [[nodiscard]] std::vector<uint8> DecodePackedPage(
            const Record& record, const std::vector<uint8>& stored) const
        {
            const auto& layout = m_templates[record.level];
            std::vector<uint8> decoded(record.size);
            auto* destination = decoded.data();
            for (uint32 i = 0; i < record.vertices; ++i)
            {
                const uint32 ordinal = layout.ordinals[i];
                const float x = record.lower[0] + static_cast<float>(ordinal % RVX_GRID_SIDE) / 16.0f;
                const float y = record.lower[1] + static_cast<float>(WordAt(stored.data() + i * 2u, 2)) / 8192.0f;
                const float z = record.lower[2] + static_cast<float>(ordinal / RVX_GRID_SIDE) / 16.0f;
                for (const float value : std::array{x, y, z})
                {
                    const uint32 bits = std::bit_cast<uint32>(value);
                    for (uint32 shift = 0; shift < 32; shift += 8)
                        *destination++ = static_cast<uint8>(bits >> shift);
                }
            }
            std::copy(layout.indexBytes.begin(), layout.indexBytes.end(), destination);
            return decoded;
        }

        static Record DecodeRecord(const uint8* bytes) noexcept
        {
            Record record;
            record.offset = WordAt(bytes, 8);
            record.size = static_cast<uint32>(WordAt(bytes + 8, 4));
            record.vertices = static_cast<uint32>(WordAt(bytes + 12, 4));
            record.indices = static_cast<uint32>(WordAt(bytes + 16, 4));
            record.level = static_cast<uint32>(WordAt(bytes + 20, 4));
            for (size_t axis = 0; axis < record.lower.size(); ++axis)
            {
                record.lower[axis] = FloatAt(bytes + 24 + axis * 4);
                record.upper[axis] = FloatAt(bytes + 36 + axis * 4);
            }
            record.error = std::bit_cast<double>(WordAt(bytes + 48, 8));
            record.digest = DigestAt(bytes + 56);
            return record;
        }

        static void ValidateRecord(const Record& record, uint32 level)
        {
            if (record.level != level || record.vertices != RVX_VERTEX_COUNTS[level] ||
                record.indices != RVX_INDEX_COUNTS[level] ||
                record.size != RVX_VERTEX_COUNTS[level] * 12 + RVX_INDEX_COUNTS[level] * 2)
                throw std::runtime_error("Invalid grid page level or payload size");
            for (size_t axis = 0; axis < record.lower.size(); ++axis)
                if (!std::isfinite(record.lower[axis]) || !std::isfinite(record.upper[axis]) ||
                    record.lower[axis] > record.upper[axis])
                    throw std::runtime_error("Invalid grid page bounds");
            if (record.lower[0] >= record.upper[0] || record.lower[2] >= record.upper[2])
                throw std::runtime_error("Grid page has no XZ extent");
            if (!std::isfinite(record.error) || record.error < 0.0 || (level == 0 && record.error != 0.0))
                throw std::runtime_error("Invalid grid page error bound");
        }

        std::filesystem::path m_pagesPath;
        std::vector<Record> m_records;
        std::array<PackedTemplate, RVX_LEVELS> m_templates;
        uint64 m_pagesSize = 0;
        uint32 m_groups = 0;
        bool m_packed = false;
    };
}
