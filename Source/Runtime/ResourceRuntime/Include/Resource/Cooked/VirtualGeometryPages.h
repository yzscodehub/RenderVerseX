#pragma once

#include "Core/Hash/SHA256.h"
#include "Resource/Cooked/VirtualGeometryCluster.h"

#include <array>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace RVX::Resource
{
    namespace VirtualGeometryPageFormat
    {
        // All integers and IEEE binary32 components are little endian.
        // The size limits bound allocation before any variable data is read.
        inline constexpr std::array<uint8, 8> RVX_MAGIC{'R','V','X','V','G','P','G','2'};
        inline constexpr uint32 RVX_VERSION = 2;
        inline constexpr uint32 RVX_HEADER_BYTES = 128;
        inline constexpr uint32 RVX_PAGE_RECORD_BYTES = 80;
        inline constexpr uint32 RVX_CLUSTER_BYTES = 44;
        inline constexpr uint32 RVX_TRIANGLE_BYTES = 16;
        inline constexpr uint32 RVX_MAX_PAGE_BYTES = 65536;
        inline constexpr uint32 RVX_MAX_DIRECTORY_BYTES = 64u * 1024 * 1024;
        inline constexpr uint64 RVX_MAX_ARCHIVE_BYTES = 1024ull * 1024 * 1024;
        inline constexpr uint32 RVX_DIRECTORY_HASH_OFFSET = 88;
    }

    // A page never crosses a mesh, section or material boundary. Cluster
    // firstTriangle is the global order in the companion, as in V1. The first
    // triangle of the first cluster of a page maps to local triangle zero.
    struct VirtualGeometryPage
    {
        uint32 meshIndex = 0;
        uint32 sectionIndex = 0;
        uint32 materialId = 0;
        uint32 firstCluster = 0;
        uint32 clusterCount = 0;
        uint32 vertexCount = 0;
        uint32 sectionFirstTriangle = 0;
        uint32 sectionTriangleCount = 0;
        uint64 fileOffset = 0;
        uint32 byteCount = 0;
        uint32 triangleCount = 0;
        Hash::SHA256Digest digest{};
    };

    struct VirtualGeometryPageTriangle
    {
        uint32 sourceTriangle = 0; // LOD0 mesh-local ordinal, independent of the section.
        std::array<uint32, 3> indices{};
    };

    enum class VirtualGeometryPageReadStatus : uint8
    {
        Ready,
        InvalidPage,
        Unavailable, // A later read may succeed, e.g. after a short read.
        Corrupt      // Complete payload failed its digest or structural checks.
    };

    // Open reads only the header and directory. Supply both identities from
    // the trusted cook result. No source mesh or payload is needed to open.
    // Const reads have independent cursors and may run concurrently. Failure
    // clears the affected output, preserves the archive for other page reads,
    // and writes a diagnostic. Success clears the diagnostic.
    class VirtualGeometryPageArchive final
    {
    public:
        [[nodiscard]] static bool Open(const std::filesystem::path& path,
                                       const Hash::SHA256Digest& expectedMeshDigest,
                                       const Hash::SHA256Digest& expectedDirectoryDigest,
                                       VirtualGeometryPageArchive& outArchive, std::string& outError);

        [[nodiscard]] bool ReadPage(uint32 pageIndex, std::vector<VirtualGeometryPageTriangle>& outTriangles,
                                    std::string& outError) const;

        [[nodiscard]] VirtualGeometryPageReadStatus ReadPageChecked(
            uint32 pageIndex, std::vector<VirtualGeometryPageTriangle>& outTriangles, std::string& outError) const;

        [[nodiscard]] std::span<const VirtualGeometryPage> GetPages() const { return m_pages; }
        [[nodiscard]] std::span<const VirtualGeometryCluster> GetClusters() const { return m_clusters; }
        [[nodiscard]] uint32 GetClusterSize() const { return m_clusterSize; }
        [[nodiscard]] uint64 GetArchiveSize() const { return m_archiveSize; }
        [[nodiscard]] uint64 GetDirectorySize() const { return m_directorySize; }

    private:
        std::filesystem::path m_path;
        uint32 m_clusterSize = 0;
        uint64 m_archiveSize = 0;
        uint64 m_directorySize = 0;
        std::vector<VirtualGeometryPage> m_pages;
        std::vector<VirtualGeometryCluster> m_clusters;
    };
}
