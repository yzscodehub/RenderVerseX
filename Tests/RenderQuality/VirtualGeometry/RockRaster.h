#pragma once

#include "Common/VirtualGeometryNative.h"
#include "Core/Hash/SHA256.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <numeric>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace RVX::Test::RockRaster
{
    // Narrow, index-only replay format. The cooker has already checked
    // topology, protected seams and the surviving images of deleted faces.
    // Verify each admitted endpoint against its actual source group here.
    struct MeshRange
    {
        uint32 meshIndex;
        uint32 vertexCount;
        uint32 triangles;
        uint32 leaves;
    };

    inline void Require(bool condition, const char* reason)
    {
        if (!condition)
            throw std::runtime_error(reason);
    }

    class Reader
    {
    public:
        Reader(std::span<const uint8> bytes, const char* magic,
               const Hash::SHA256Digest& source, const Hash::SHA256Digest& view)
        {
            const size_t tail = source.size();
            Require(bytes.size() >= 8 + 3*tail && std::memcmp(bytes.data(), magic, 8) == 0,
                    "Invalid rock experiment header");
            m_remaining = bytes.first(bytes.size()-tail);
            const auto checksum = Hash::ComputeSHA256(m_remaining.data(), m_remaining.size());
            Require(std::equal(checksum.begin(), checksum.end(), bytes.last(tail).begin()), "Rock checksum failed");
            m_remaining = m_remaining.subspan(8);
            Require(Read<Hash::SHA256Digest>() == source && Read<Hash::SHA256Digest>() == view,
                    "Wrong rock source or view");
        }

        template<typename T>
        T Read()
        {
            static_assert(std::endian::native == std::endian::little && std::is_trivially_copyable_v<T>);
            Require(m_remaining.size() >= sizeof(T), "Truncated rock replay");
            T result{};
            std::memcpy(&result, m_remaining.data(), sizeof(T));
            m_remaining = m_remaining.subspan(sizeof(T));
            return result;
        }

        void Finish() const
        {
            Require(m_remaining.empty(), "Trailing rock replay content");
        }

    private:
        std::span<const uint8> m_remaining;
    };

    inline void Apply(VirtualGeometryNative::Workload& work, std::span<const MeshRange> ranges, Reader& input,
                      const Hash::SHA256Digest& companion)
    {
        Require(input.Read<Hash::SHA256Digest>() == companion && input.Read<uint32>() == ranges.size() &&
                ranges.size() == 24 && work.sourceLeaves.size()*3 == work.original.size(),
                "Unexpected rock companion or node count");
        const auto expected = input.Read<Hash::SHA256Digest>();
        const auto original = std::move(work.original);
        const auto sourceLeaves = std::move(work.sourceLeaves);
        work.original.clear();
        work.sourceLeaves.clear();
        work.original.reserve(original.size());
        work.sourceLeaves.reserve(sourceLeaves.size());
        for (auto& cluster : work.clusters)
        {
            cluster.triangleCount = 0;
            cluster.boundsMin.fill((std::numeric_limits<float>::max)());
            cluster.boundsMax.fill((std::numeric_limits<float>::lowest)());
        }
        uint32 firstVertex = 0, firstTriangle = 0, firstLeaf = 0;
        for (const auto& range : ranges)
        {
            const uint32 mesh = input.Read<uint32>();
            const uint32 count = input.Read<uint32>();
            Require(range.meshIndex == mesh && (mesh == 211 || (mesh == 212 && count == 0)) &&
                    count <= range.vertexCount/2 && (range.triangles+127)/128 == range.leaves &&
                    firstTriangle + range.triangles <= sourceLeaves.size() &&
                    firstLeaf + range.leaves <= work.clusters.size() &&
                    firstVertex + range.vertexCount <= work.positions.size(), "Invalid rock instance range");
            std::vector<uint32> destination(range.vertexCount);
            std::iota(destination.begin(), destination.end(), 0u);
            constexpr uint32 RVX_UNUSED = (std::numeric_limits<uint32>::max)();
            std::vector<uint32> owners(range.vertexCount, RVX_UNUSED);
            std::vector<uint32> incidence(range.vertexCount);
            for (uint32 i = 0; i < count; ++i)
            {
                const uint32 group = input.Read<uint32>();
                const uint32 keep = input.Read<uint32>(), remove = input.Read<uint32>();
                Require(group < (range.leaves+15)/16 && keep < range.vertexCount && remove < range.vertexCount &&
                        keep != remove && owners[keep] == RVX_UNUSED && owners[remove] == RVX_UNUSED,
                        "Invalid rock contraction");
                owners[remove] = owners[keep] = group;
                destination[remove] = keep;
            }
            for (uint32 t = firstTriangle; t < firstTriangle + range.triangles; ++t)
            {
                const uint32 leaf = sourceLeaves[t];
                Require(leaf >= firstLeaf && leaf < firstLeaf + range.leaves, "Rock leaf outside the instance");
                const uint32 group = (leaf-firstLeaf)/16;
                std::array<uint32, 3> tri{};
                uint32 removed = RVX_UNUSED;
                for (uint32 i = 0; i < 3; ++i)
                {
                    const uint32 local = original[3*t+i] - firstVertex;
                    Require(local < range.vertexCount && (owners[local] == RVX_UNUSED || owners[local] == group),
                            "Contraction crosses a rock group boundary");
                    if (destination[local] != local)
                    {
                        Require(removed == RVX_UNUSED, "Intersecting rock contractions");
                        removed = local;
                    }
                    tri[i] = firstVertex + destination[local];
                }
                if (tri[0] == tri[1] || tri[1] == tri[2] || tri[0] == tri[2])
                {
                    Require(removed != RVX_UNUSED, "Unexpected degenerate original rock face");
                    ++incidence[removed];
                    continue;
                }
                work.sourceLeaves.push_back(leaf);
                auto& cluster = work.clusters[leaf];
                ++cluster.triangleCount;
                for (const uint32 index : tri)
                {
                    work.original.push_back(index);
                    for (uint32 a = 0; a < 3; ++a)
                    {
                        cluster.boundsMin[a] = std::min(cluster.boundsMin[a], work.positions[index][a]);
                        cluster.boundsMax[a] = std::max(cluster.boundsMax[a], work.positions[index][a]);
                    }
                }
            }
            for (uint32 i = 0; i < destination.size(); ++i)
                Require(destination[i] == i || incidence[i] == 2, "Expected two faces for each contracted edge");
            firstTriangle += range.triangles;
            firstVertex += range.vertexCount;
            firstLeaf += range.leaves;
        }
        input.Finish();
        Require(firstTriangle == sourceLeaves.size() && firstVertex == work.positions.size() &&
                firstLeaf == work.clusters.size(), "Incomplete instance cut");
        Require(Hash::ComputeSHA256(work.original.data(), work.original.size()*sizeof(uint32)) == expected,
                "Selected index stream disagrees with the independent source-order oracle");
        uint32 offset = 0;
        std::vector<uint32> cursors;
        for (auto& cluster : work.clusters)
        {
            Require(cluster.triangleCount != 0 && cluster.triangleCount <= 128, "Empty or oversized selected leaf");
            cursors.push_back(offset);
            cluster.firstTriangle = offset;
            offset += cluster.triangleCount;
        }
        Require(offset == work.sourceLeaves.size(), "Wrong selected triangle count");
        work.ordered.resize(work.original.size());
        for (uint32 i = 0; i < offset; ++i)
        {
            const auto target = cursors[work.sourceLeaves[i]]++;
            std::copy_n(work.original.begin()+i*3, 3, work.ordered.begin()+target*3);
        }
    }
}
