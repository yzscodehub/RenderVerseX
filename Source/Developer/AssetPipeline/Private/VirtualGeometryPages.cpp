#include "Tools/VirtualGeometryBuilder.h"

#include "Core/Hash/SHA256.h"
#include "Resource/Cooked/CookedMeshArtifactReader.h"
#include "Resource/Cooked/VirtualGeometryArtifact.h"
#include "Resource/Cooked/VirtualGeometryPages.h"

#include <algorithm>
#include <bit>
#include <exception>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>

namespace RVX::Tools
{
    namespace
    {
        namespace Format = Resource::VirtualGeometryPageFormat;

        constexpr uint32 RVX_PAGE_TRIANGLES = Format::RVX_MAX_PAGE_BYTES / Format::RVX_TRIANGLE_BYTES;
        static_assert(RVX_PAGE_TRIANGLES % 128 == 0);
        static_assert(sizeof(float) == sizeof(uint32) && std::numeric_limits<float>::is_iec559);

        struct ArchiveLayout
        {
            uint64 pages = 0;
            uint64 clusters = 0;
            uint64 triangles = 0;

            uint64 DirectorySize() const
            {
                return Format::RVX_HEADER_BYTES + pages * Format::RVX_PAGE_RECORD_BYTES +
                       clusters * Format::RVX_CLUSTER_BYTES;
            }

            uint64 ArchiveSize() const
            {
                return DirectorySize() + triangles * Format::RVX_TRIANGLE_BYTES;
            }
        };

        bool Reject(std::string& error, const char* message)
        {
            error = message;
            return false;
        }

        // V1 fills every cluster except the last in a section. Both supported
        // cluster sizes divide a page, so bound the exact output before sorting.
        bool Measure(std::span<const Resource::CookedMeshRecord> meshes, uint32 clusterSize,
                     ArchiveLayout& layout, std::string& error)
        {
            if (meshes.empty() || meshes.size() > (std::numeric_limits<uint32>::max)())
                return Reject(error, "Invalid virtual geometry page mesh count");
            for (const auto& record : meshes)
            {
                if (record.lodMeshes.empty() || !record.lodMeshes.front())
                    return Reject(error, "Virtual geometry pages require a source LOD0");
                const auto& mesh = *record.lodMeshes.front();
                if (!mesh.GetVertexCount() || mesh.GetVertexCount() > (std::numeric_limits<uint32>::max)() ||
                    mesh.GetSubMeshes().empty())
                    return Reject(error, "Invalid virtual geometry page vertex or section count");

                uint64 covered = 0;
                for (const auto& section : mesh.GetSubMeshes())
                {
                    if (section.indexOffset != covered || !section.indexCount || section.indexCount % 3 != 0)
                        return Reject(error, "Virtual geometry pages require contiguous triangle sections");
                    covered += section.indexCount;
                    const uint64 count = section.indexCount / 3;
                    layout.triangles += count;
                    layout.clusters += (count + clusterSize - 1) / clusterSize;
                    layout.pages += (count + RVX_PAGE_TRIANGLES - 1) / RVX_PAGE_TRIANGLES;
                    // Each increment is bounded by a single uint32 index count.
                    // These caps also bound all three counts below UINT32_MAX.
                    if (layout.DirectorySize() > Format::RVX_MAX_DIRECTORY_BYTES ||
                        layout.ArchiveSize() > Format::RVX_MAX_ARCHIVE_BYTES)
                        return Reject(error, "Virtual geometry page directory or archive exceeds its size limit");
                }
                if (covered != mesh.GetIndexCount())
                    return Reject(error, "Virtual geometry page sections do not cover LOD0");
            }
            return true;
        }

        // The directory and payload have independent cursors into one fixed
        // allocation. No struct layout or native byte order enters the archive.
        class Writer
        {
        public:
            explicit Writer(std::span<uint8> destination) : m_remaining(destination) {}

            void Word(uint32 value)
            {
                if (m_remaining.size() < 4)
                    throw std::length_error("Virtual geometry page word exceeds the measured layout");
                for (uint32 i = 0; i < 4; ++i)
                    m_remaining[i] = static_cast<uint8>(value >> (8 * i));
                m_remaining = m_remaining.subspan(4);
            }

            void Wide(uint64 value)
            {
                Word(static_cast<uint32>(value));
                Word(static_cast<uint32>(value >> 32));
            }

            void Bytes(std::span<const uint8> bytes)
            {
                if (m_remaining.size() < bytes.size())
                    throw std::length_error("Virtual geometry page field exceeds the measured layout");
                std::copy(bytes.begin(), bytes.end(), m_remaining.begin());
                m_remaining = m_remaining.subspan(bytes.size());
            }

            [[nodiscard]] bool Finished() const { return m_remaining.empty(); }

        private:
            std::span<uint8> m_remaining;
        };

        void Header(Writer& directory, const ArchiveLayout& layout,
                    const Resource::VirtualGeometryArtifact& source, uint32 meshCount)
        {
            directory.Bytes(Format::RVX_MAGIC);
            directory.Word(Format::RVX_VERSION);
            directory.Word(Format::RVX_HEADER_BYTES);
            directory.Word(Format::RVX_MAX_PAGE_BYTES);
            directory.Word(source.clusterSize);
            directory.Word(static_cast<uint32>(layout.pages));
            directory.Word(static_cast<uint32>(layout.clusters));
            directory.Word(static_cast<uint32>(layout.triangles));
            directory.Word(meshCount);
            directory.Wide(layout.DirectorySize());
            directory.Wide(layout.ArchiveSize());
            directory.Bytes(source.meshDigest);
            directory.Bytes(Hash::SHA256Digest{});
            directory.Wide(0);
        }

        void Cluster(Writer& directory, const Resource::VirtualGeometryCluster& cluster)
        {
            directory.Word(cluster.meshIndex);
            directory.Word(cluster.sectionIndex);
            directory.Word(cluster.materialId);
            directory.Word(cluster.firstTriangle);
            directory.Word(cluster.triangleCount);
            for (float component : cluster.boundsMin)
                directory.Word(std::bit_cast<uint32>(component));
            for (float component : cluster.boundsMax)
                directory.Word(std::bit_cast<uint32>(component));
        }

        bool Encode(std::span<const Resource::CookedMeshRecord> meshes,
                    const Resource::VirtualGeometryArtifact& source, const ArchiveLayout& layout,
                    std::vector<uint8>& bytes, Hash::SHA256Digest& digest, std::string& error)
        {
            if (source.clusters.size() != layout.clusters || source.sourceTriangles.size() != layout.triangles ||
                layout.ArchiveSize() > bytes.max_size())
                return Reject(error, "Virtual geometry page layout differs from the verified cluster stream");

            const size_t directorySize = static_cast<size_t>(layout.DirectorySize());
            bytes.resize(static_cast<size_t>(layout.ArchiveSize()));
            Writer directory(std::span<uint8>(bytes).first(directorySize));
            Header(directory, layout, source, static_cast<uint32>(meshes.size()));

            size_t offset = directorySize;
            size_t next = 0;
            uint64 pageCount = 0;
            while (next < source.clusters.size())
            {
                const uint32 meshIndex = source.clusters[next].meshIndex;
                const auto& mesh = *meshes[meshIndex].lodMeshes.front();
                const auto indices = mesh.GetIndices32();
                while (next < source.clusters.size() && source.clusters[next].meshIndex == meshIndex)
                {
                    const size_t first = next;
                    const auto& head = source.clusters[first];
                    const auto& section = mesh.GetSubMeshes()[head.sectionIndex];
                    uint32 count = 0;
                    while (next < source.clusters.size())
                    {
                        const auto& cluster = source.clusters[next];
                        if (cluster.meshIndex != meshIndex || cluster.sectionIndex != head.sectionIndex ||
                            cluster.materialId != head.materialId || cluster.triangleCount > RVX_PAGE_TRIANGLES - count)
                            break;
                        count += cluster.triangleCount;
                        ++next;
                    }
                    const uint32 size = count * Format::RVX_TRIANGLE_BYTES;
                    ++pageCount;
                    if (!size || pageCount > layout.pages || size > bytes.size() - offset)
                        return Reject(error, "Invalid virtual geometry page extent");

                    // The V1 reader proved complete, unique mesh-local ordinals
                    // in contiguous section ranges, including each corner index.
                    const auto data = std::span<uint8>(bytes).subspan(offset, size);
                    Writer payload(data);
                    for (uint32 i = 0; i < count; ++i)
                    {
                        const uint32 ordinal = source.sourceTriangles[head.firstTriangle + i];
                        payload.Word(ordinal);
                        for (size_t corner = 0; corner < 3; ++corner)
                            payload.Word(indices[size_t(ordinal) * 3 + corner]);
                    }
                    if (!payload.Finished())
                        return Reject(error, "Incomplete virtual geometry page payload");

                    directory.Word(meshIndex);
                    directory.Word(head.sectionIndex);
                    directory.Word(head.materialId);
                    directory.Word(static_cast<uint32>(first));
                    directory.Word(static_cast<uint32>(next - first));
                    directory.Word(static_cast<uint32>(mesh.GetVertexCount()));
                    directory.Word(section.indexOffset / 3);
                    directory.Word(section.indexCount / 3);
                    directory.Wide(offset);
                    directory.Word(size);
                    directory.Word(count);
                    directory.Bytes(Hash::ComputeSHA256(data.data(), data.size()));
                    offset += size;
                }
            }
            for (const auto& cluster : source.clusters)
                Cluster(directory, cluster);
            if (!directory.Finished() || pageCount != layout.pages || offset != bytes.size())
                return Reject(error, "Incomplete virtual geometry page archive");

            digest = Hash::ComputeSHA256(bytes.data(), directorySize);
            std::copy(digest.begin(), digest.end(), bytes.begin() + Format::RVX_DIRECTORY_HASH_OFFSET);
            return true;
        }

        bool BuildArchive(const std::vector<uint8>& input, uint32 clusterSize, std::vector<uint8>& bytes,
                          Hash::SHA256Digest& digest, std::string& error)
        {
            if (input.empty())
                return Reject(error, "Virtual geometry pages require nonempty cooked mesh bytes");
            if (clusterSize != 64 && clusterSize != 128)
                return Reject(error, "Virtual geometry page cluster size must be 64 or 128");

            ArchiveLayout layout;
            {
                // BuildVirtualGeometry parses its own meshes. Do not retain a
                // second decoded copy during the Morton sort and V1 validation.
                std::vector<Resource::CookedMeshRecord> preflight;
                if (!Resource::CookedMeshArtifactReader::ReadBytes(input, preflight, error) ||
                    !Measure(preflight, clusterSize, layout, error))
                    return false;
            }

            std::vector<Resource::CookedMeshRecord> meshes;
            Resource::VirtualGeometryArtifact source;
            {
                std::vector<uint8> encoded;
                if (!BuildVirtualGeometry(input, clusterSize, encoded, error) ||
                    !Resource::CookedMeshArtifactReader::ReadBytes(input, meshes, error))
                    return false;
                const auto meshDigest = Hash::ComputeSHA256(input.data(), input.size());
                if (!Resource::DeserializeVirtualGeometryArtifact(encoded, meshDigest, meshes, source, error))
                    return false;
            }
            return Encode(meshes, source, layout, bytes, digest, error);
        }
    }

    bool BuildVirtualGeometryPages(
        const std::vector<uint8>& cookedMeshBytes, uint32 clusterSize,
        std::vector<uint8>& outBytes, Hash::SHA256Digest& outDirectoryDigest, std::string& outError)
    {
        outError.clear();
        try
        {
            std::vector<uint8> bytes;
            if (BuildArchive(cookedMeshBytes, clusterSize, bytes, outDirectoryDigest, outError))
            {
                outBytes.swap(bytes);
                outError.clear();
                return true;
            }
            if (outError.empty())
                outError = "Virtual geometry page build failed";
        }
        catch (const std::bad_alloc&)
        {
            outError = "Out of memory";
        }
        catch (const std::exception& exception)
        {
            outError = exception.what();
        }
        outBytes.clear();
        outDirectoryDigest = {};
        return false;
    }
}
