#include "Resource/Cooked/VirtualGeometryPages.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <exception>
#include <fstream>
#include <limits>
#include <utility>

namespace RVX::Resource
{
    using namespace VirtualGeometryPageFormat;

    namespace
    {
        static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

        bool PageError(std::string& error, const char* message)
        {
            error = message;
            return false;
        }

        bool ReadExact(std::ifstream& input, std::span<uint8> bytes)
        {
            const auto length = static_cast<std::streamsize>(bytes.size());
            input.read(reinterpret_cast<char*>(bytes.data()), length);
            return input.good() && input.gcount() == length;
        }

        // Callers validate the complete fixed-stride table before decoding fields.
        uint32 PageWord(const uint8* p)
        {
            return static_cast<uint32>(p[0]) | (static_cast<uint32>(p[1]) << 8) |
                   (static_cast<uint32>(p[2]) << 16) | (static_cast<uint32>(p[3]) << 24);
        }

        uint64 PageOffset(const uint8* p)
        {
            return PageWord(p) | (static_cast<uint64>(PageWord(p + 4)) << 32);
        }

        VirtualGeometryPage DecodePage(const uint8* p)
        {
            VirtualGeometryPage page;
            page.meshIndex = PageWord(p);
            page.sectionIndex = PageWord(p + 4);
            page.materialId = PageWord(p + 8);
            page.firstCluster = PageWord(p + 12);
            page.clusterCount = PageWord(p + 16);
            page.vertexCount = PageWord(p + 20);
            page.sectionFirstTriangle = PageWord(p + 24);
            page.sectionTriangleCount = PageWord(p + 28);
            page.fileOffset = PageOffset(p + 32);
            page.byteCount = PageWord(p + 40);
            page.triangleCount = PageWord(p + 44);
            std::copy_n(p + 48, page.digest.size(), page.digest.begin());
            return page;
        }

        bool DecodePageCluster(const uint8* p, const VirtualGeometryPage& page,
                               uint32 first, uint32 limit, VirtualGeometryCluster& cluster)
        {
            cluster.meshIndex = PageWord(p);
            cluster.sectionIndex = PageWord(p + 4);
            cluster.materialId = PageWord(p + 8);
            cluster.firstTriangle = PageWord(p + 12);
            cluster.triangleCount = PageWord(p + 16);
            if (cluster.meshIndex != page.meshIndex || cluster.sectionIndex != page.sectionIndex ||
                cluster.materialId != page.materialId || cluster.firstTriangle != first ||
                cluster.triangleCount == 0 || cluster.triangleCount > limit)
                return false;

            for (size_t axis = 0; axis < 3; ++axis)
            {
                const float low = std::bit_cast<float>(PageWord(p + 20 + 4 * axis));
                const float high = std::bit_cast<float>(PageWord(p + 32 + 4 * axis));
                if (!std::isfinite(low) || !std::isfinite(high) || low > high)
                    return false;
                cluster.boundsMin[axis] = low;
                cluster.boundsMax[axis] = high;
            }
            return true;
        }

        // Within a section every page repeats the same mesh-local source range.
        // Only the global triangle and byte cursors advance across mesh boundaries.
        bool FollowsSection(const VirtualGeometryPage& page, const VirtualGeometryPage* previous,
                            uint32 remaining)
        {
            if (!previous || page.meshIndex != previous->meshIndex)
                return remaining == 0 && page.meshIndex == (previous ? previous->meshIndex + 1u : 0u) &&
                       page.sectionIndex == 0 && page.sectionFirstTriangle == 0;
            if (page.vertexCount != previous->vertexCount)
                return false;
            if (remaining != 0)
                return page.sectionIndex == previous->sectionIndex && page.materialId == previous->materialId &&
                       page.sectionFirstTriangle == previous->sectionFirstTriangle &&
                       page.sectionTriangleCount == previous->sectionTriangleCount;
            return page.sectionIndex == previous->sectionIndex + 1u &&
                   page.sectionFirstTriangle == previous->sectionFirstTriangle + previous->sectionTriangleCount;
        }

        struct DirectoryCounts
        {
            uint32 pages = 0;
            uint32 clusters = 0;
            uint32 triangles = 0;
            uint32 meshes = 0;
        };

        bool DecodeTables(const uint8* table, const DirectoryCounts& counts, uint32 clusterSize,
                          uint64 directorySize, std::vector<VirtualGeometryPage>& pages,
                          std::vector<VirtualGeometryCluster>& clusters, std::string& error)
        {
            const uint8* clusterData = table + counts.pages * RVX_PAGE_RECORD_BYTES;
            pages.reserve(counts.pages);
            clusters.reserve(counts.clusters);
            uint32 remaining = 0;
            uint32 first = 0;
            for (uint32 i = 0; i < counts.pages; ++i)
            {
                const auto page = DecodePage(table + i * RVX_PAGE_RECORD_BYTES);
                if (page.meshIndex >= counts.meshes || page.vertexCount == 0 ||
                    page.sectionTriangleCount == 0 || page.sectionTriangleCount > counts.triangles ||
                    page.sectionFirstTriangle > counts.triangles - page.sectionTriangleCount ||
                    !FollowsSection(page, pages.empty() ? nullptr : &pages.back(), remaining))
                    return PageError(error, "Invalid virtual geometry mesh or section sequence");
                if (remaining == 0)
                    remaining = page.sectionTriangleCount;

                if (page.firstCluster != clusters.size() || page.clusterCount == 0 ||
                    page.clusterCount > counts.clusters - page.firstCluster ||
                    page.triangleCount == 0 || page.triangleCount > remaining ||
                    page.triangleCount > counts.triangles - first ||
                    page.triangleCount > RVX_MAX_PAGE_BYTES / RVX_TRIANGLE_BYTES ||
                    page.byteCount != page.triangleCount * RVX_TRIANGLE_BYTES ||
                    page.fileOffset != directorySize + uint64{first} * RVX_TRIANGLE_BYTES)
                    return PageError(error, "Invalid virtual geometry page interval");

                const uint32 end = first + page.triangleCount;
                for (uint32 j = 0; j < page.clusterCount; ++j)
                {
                    auto& cluster = clusters.emplace_back();
                    if (!DecodePageCluster(clusterData, page, first, clusterSize, cluster) ||
                        cluster.triangleCount > end - first)
                        return PageError(error, "Invalid virtual geometry page cluster or bounds");
                    first += cluster.triangleCount;
                    clusterData += RVX_CLUSTER_BYTES;
                }
                if (first != end)
                    return PageError(error, "Virtual geometry clusters do not cover their page");
                remaining -= page.triangleCount;
                pages.push_back(page);
            }
            if (remaining != 0 || first != counts.triangles || clusters.size() != counts.clusters ||
                pages.back().meshIndex + 1u != counts.meshes)
                return PageError(error, "Incomplete virtual geometry directory coverage");
            return true;
        }
    }

    bool VirtualGeometryPageArchive::Open(const std::filesystem::path& path,
                                         const Hash::SHA256Digest& expectedMeshDigest,
                                         const Hash::SHA256Digest& expectedDirectoryDigest,
                                         VirtualGeometryPageArchive& outArchive, std::string& outError)
    {
        // An identity reference may itself refer to the prior archive's page table.
        const auto meshDigest = expectedMeshDigest;
        const auto directoryDigest = expectedDirectoryDigest;
        outArchive = {};
        outError.clear();
        try
        {
            VirtualGeometryPageArchive archive;
            archive.m_path = std::filesystem::absolute(path);
            std::ifstream input(archive.m_path, std::ios::binary | std::ios::ate);
            const std::streamoff length = input.tellg();
            std::array<uint8, RVX_HEADER_BYTES> header{};
            if (length < RVX_HEADER_BYTES || static_cast<uint64>(length) > RVX_MAX_ARCHIVE_BYTES ||
                !input.seekg(0) || !ReadExact(input, header))
                return PageError(outError, "Cannot read virtual geometry page header or invalid file length");

            const auto* p = header.data();
            archive.m_clusterSize = PageWord(p + 20);
            if (!std::equal(RVX_MAGIC.begin(), RVX_MAGIC.end(), p) ||
                PageWord(p + 8) != RVX_VERSION || PageWord(p + 12) != RVX_HEADER_BYTES ||
                PageWord(p + 16) != RVX_MAX_PAGE_BYTES ||
                (archive.m_clusterSize != 64 && archive.m_clusterSize != 128) || PageOffset(p + 120) != 0)
                return PageError(outError, "Unsupported virtual geometry page header");
            if (!std::equal(meshDigest.begin(), meshDigest.end(), p + 56) ||
                !std::equal(directoryDigest.begin(), directoryDigest.end(), p + RVX_DIRECTORY_HASH_OFFSET))
                return PageError(outError, "Virtual geometry mesh or directory identity mismatch");

            const DirectoryCounts counts{PageWord(p + 24), PageWord(p + 28), PageWord(p + 32), PageWord(p + 36)};
            archive.m_directorySize = PageOffset(p + 40);
            archive.m_archiveSize = PageOffset(p + 48);
            const uint64 tableBytes = uint64{counts.pages} * RVX_PAGE_RECORD_BYTES +
                                      uint64{counts.clusters} * RVX_CLUSTER_BYTES;
            if (counts.meshes == 0 || counts.meshes > counts.pages || counts.pages > counts.clusters ||
                counts.clusters > counts.triangles ||
                counts.triangles > uint64{counts.clusters} * archive.m_clusterSize ||
                uint64{counts.triangles} * RVX_TRIANGLE_BYTES > uint64{counts.pages} * RVX_MAX_PAGE_BYTES ||
                archive.m_directorySize != RVX_HEADER_BYTES + tableBytes ||
                archive.m_directorySize > RVX_MAX_DIRECTORY_BYTES ||
                archive.m_archiveSize != static_cast<uint64>(length) ||
                archive.m_archiveSize != archive.m_directorySize + uint64{counts.triangles} * RVX_TRIANGLE_BYTES)
                return PageError(outError, "Invalid virtual geometry directory counts or lengths");

            std::vector<uint8> table(static_cast<size_t>(tableBytes));
            if (!ReadExact(input, table))
                return PageError(outError, "Truncated virtual geometry directory");
            std::fill_n(header.begin() + RVX_DIRECTORY_HASH_OFFSET, directoryDigest.size(), uint8{0});
            Hash::SHA256Hasher hash;
            hash.Update(header.data(), header.size());
            hash.Update(table.data(), table.size());
            if (hash.FinalizeDigest() != directoryDigest)
                return PageError(outError, "Virtual geometry directory digest mismatch");
            if (!DecodeTables(table.data(), counts, archive.m_clusterSize, archive.m_directorySize,
                              archive.m_pages, archive.m_clusters, outError))
                return false;

            outArchive = std::move(archive);
            return true;
        }
        catch (const std::exception&)
        {
            return PageError(outError, "Cannot open virtual geometry archive or allocate its directory");
        }
    }

    bool VirtualGeometryPageArchive::ReadPage(uint32 pageIndex,
                                             std::vector<VirtualGeometryPageTriangle>& outTriangles,
                                             std::string& outError) const
    {
        return ReadPageChecked(pageIndex, outTriangles, outError) == VirtualGeometryPageReadStatus::Ready;
    }

    VirtualGeometryPageReadStatus VirtualGeometryPageArchive::ReadPageChecked(
        uint32 pageIndex, std::vector<VirtualGeometryPageTriangle>& outTriangles, std::string& outError) const
    {
        using Status = VirtualGeometryPageReadStatus;
        outTriangles.clear();
        outError.clear();
        const auto fail = [&](Status status, const char* reason)
        {
            outError = reason;
            return status;
        };
        if (pageIndex >= m_pages.size())
            return fail(Status::InvalidPage, "Virtual geometry page index out of range");
        try
        {
            const auto& page = m_pages[pageIndex];
            std::ifstream input(m_path, std::ios::binary | std::ios::ate);
            const std::streamoff length = input.tellg();
            if (length != static_cast<std::streamoff>(m_archiveSize) ||
                !input.seekg(static_cast<std::streamoff>(page.fileOffset)))
                return fail(Status::Unavailable, "Virtual geometry archive unavailable or length changed");

            std::vector<uint8> bytes(page.byteCount);
            if (!ReadExact(input, bytes))
                return fail(Status::Unavailable, "Truncated virtual geometry page");
            if (Hash::ComputeSHA256(bytes.data(), bytes.size()) != page.digest)
                return fail(Status::Corrupt, "Virtual geometry page digest mismatch");

            std::vector<VirtualGeometryPageTriangle> decoded(page.triangleCount);
            std::vector<uint32> ordinals;
            ordinals.reserve(page.triangleCount);
            const uint8* p = bytes.data();
            for (auto& triangle : decoded)
            {
                triangle.sourceTriangle = PageWord(p);
                if (triangle.sourceTriangle < page.sectionFirstTriangle ||
                    triangle.sourceTriangle - page.sectionFirstTriangle >= page.sectionTriangleCount)
                    return fail(Status::Corrupt, "Virtual geometry triangle outside its source section");
                ordinals.push_back(triangle.sourceTriangle);
                for (size_t j = 0; j < triangle.indices.size(); ++j)
                {
                    triangle.indices[j] = PageWord(p + 4 + 4 * j);
                    if (triangle.indices[j] >= page.vertexCount)
                        return fail(Status::Corrupt, "Virtual geometry page vertex index out of range");
                }
                p += RVX_TRIANGLE_BYTES;
            }
            // Bound scratch space to one page, even for a very large source section.
            std::sort(ordinals.begin(), ordinals.end());
            if (std::adjacent_find(ordinals.begin(), ordinals.end()) != ordinals.end())
                return fail(Status::Corrupt, "Duplicate source triangle in virtual geometry page");
            outTriangles = std::move(decoded);
            return Status::Ready;
        }
        catch (const std::exception&)
        {
            return fail(Status::Unavailable, "Cannot read or allocate virtual geometry page");
        }
    }
}
