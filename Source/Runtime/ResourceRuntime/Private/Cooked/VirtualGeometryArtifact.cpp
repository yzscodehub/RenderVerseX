#include "Resource/Cooked/VirtualGeometryArtifact.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace RVX::Resource
{
    namespace
    {
        // V1, all numeric fields little endian. Fixed header, cluster table,
        // u32 source triangle ordinals, then SHA-256 of all preceding bytes.
        // The header binds the table to the exact cooked meshes.rva.
        constexpr std::array<uint8, 8> RVX_VIRTUAL_GEOMETRY_MAGIC{
            'R', 'V', 'X', 'V', 'G', 'E', 'O', 0};
        constexpr uint32 RVX_VIRTUAL_GEOMETRY_VERSION = 1;
        constexpr size_t RVX_VIRTUAL_GEOMETRY_HEADER_SIZE = 64;
        constexpr size_t RVX_VIRTUAL_GEOMETRY_CLUSTER_STRIDE = 44;
        constexpr size_t RVX_WORD_SIZE = 4;
        constexpr uint64 RVX_MAX_TRIANGLE_COUNT = (std::numeric_limits<uint32>::max)();

        static_assert(sizeof(float) == RVX_WORD_SIZE &&
                      std::numeric_limits<float>::is_iec559);

        struct MeshCounts
        {
            uint64 triangles = 0;
            uint64 minimumClusters = 0;
        };

        bool Fail(std::string& error, const char* message)
        {
            error = message;
            return false;
        }

        size_t IndexStride(IndexType type)
        {
            switch (type)
            {
            case IndexType::UInt8: return sizeof(uint8);
            case IndexType::UInt16: return sizeof(uint16);
            case IndexType::UInt32: return sizeof(uint32);
            }
            return 0;
        }

        bool ValidateMeshes(std::span<const CookedMeshRecord> meshes,
                            uint32 clusterSize, MeshCounts& counts, std::string& error)
        {
            if (clusterSize != 64 && clusterSize != 128)
                return Fail(error, "Unsupported virtual geometry cluster size");
            if (meshes.empty() || meshes.size() > RVX_MAX_TRIANGLE_COUNT)
                return Fail(error, "Invalid virtual geometry mesh count");

            for (const auto& record : meshes)
            {
                if (record.lodMeshes.empty() || !record.lodMeshes.front())
                    return Fail(error, "Missing source LOD0 mesh");

                const auto& mesh = *record.lodMeshes.front();
                if (mesh.GetPrimitiveType() != PrimitiveType::Triangles ||
                    mesh.HasAttribute(VertexBufferNames::BoneIndices) ||
                    mesh.HasAttribute(VertexBufferNames::BoneWeights))
                    return Fail(error, "Virtual geometry requires static triangle meshes");

                const auto* positions = mesh.GetAttribute(VertexBufferNames::Position);
                if (!positions || !positions->GetData() || positions->GetType() != AttributeType::Float ||
                    positions->GetComponents() != 3 || positions->IsNormalized() ||
                    positions->GetVertexCount() != mesh.GetVertexCount() || mesh.GetVertexCount() == 0)
                    return Fail(error, "Virtual geometry requires unnormalized float3 positions");

                const auto stride = IndexStride(mesh.GetIndexType());
                const auto indexCount = mesh.GetIndexCount();
                if (!stride || indexCount == 0 || indexCount % 3 != 0 ||
                    indexCount > (std::numeric_limits<size_t>::max)() / stride ||
                    mesh.GetIndexData().size() != indexCount * stride)
                    return Fail(error, "Invalid source index data");

                const uint64 meshTriangles = indexCount / 3;
                if (meshTriangles > RVX_MAX_TRIANGLE_COUNT - counts.triangles)
                    return Fail(error, "Source exceeds virtual geometry triangle limit");
                counts.triangles += meshTriangles;

                size_t nextIndex = 0;
                for (const auto& section : mesh.GetSubMeshes())
                {
                    if (section.indexOffset != nextIndex || section.indexCount == 0 ||
                        section.indexCount % 3 != 0 || section.indexCount > indexCount - nextIndex ||
                        section.baseVertex != 0 ||
                        section.primitive.value_or(PrimitiveType::Triangles) != PrimitiveType::Triangles)
                        return Fail(error, "Source sections must partition LOD0 into contiguous triangle ranges");
                    nextIndex += section.indexCount;
                    const uint64 triangles = section.indexCount / 3;
                    counts.minimumClusters += (triangles + clusterSize - 1) / clusterSize;
                }
                if (nextIndex != indexCount)
                    return Fail(error, "Source sections do not cover the LOD0 index buffer");
            }
            return true;
        }

        bool ValidateCounts(const MeshCounts& expected, uint64 clusters,
                            uint64 triangles, std::string& error)
        {
            return (triangles == expected.triangles && clusters >= expected.minimumClusters &&
                    clusters <= triangles) ||
                Fail(error, "Virtual geometry counts do not match the source triangle ranges");
        }

        bool ValidateBounds(const VirtualGeometryCluster& cluster)
        {
            for (size_t axis = 0; axis < 3; ++axis)
            {
                if (!std::isfinite(cluster.boundsMin[axis]) || !std::isfinite(cluster.boundsMax[axis]) ||
                    cluster.boundsMin[axis] > cluster.boundsMax[axis])
                    return false;
            }
            return true;
        }

        bool ContainsVertex(const VirtualGeometryCluster& cluster, const float* vertex)
        {
            for (size_t axis = 0; axis < 3; ++axis)
            {
                if (!std::isfinite(vertex[axis]) || vertex[axis] < cluster.boundsMin[axis] ||
                    vertex[axis] > cluster.boundsMax[axis])
                    return false;
            }
            return true;
        }

        bool ValidateClusters(const VirtualGeometryArtifact& artifact,
                              std::span<const CookedMeshRecord> meshes, std::string& error)
        {
            size_t clusterIndex = 0;
            size_t triangleOffset = 0;
            std::vector<uint8> visited;
            for (size_t meshIndex = 0; meshIndex < meshes.size(); ++meshIndex)
            {
                const auto& mesh = *meshes[meshIndex].lodMeshes.front();
                const auto indices = mesh.GetIndices32();
                const auto* positions = static_cast<const float*>(
                    mesh.GetAttribute(VertexBufferNames::Position)->GetData());
                const auto& sections = mesh.GetSubMeshes();
                for (size_t sectionIndex = 0; sectionIndex < sections.size(); ++sectionIndex)
                {
                    const auto& section = sections[sectionIndex];
                    const size_t firstSource = section.indexOffset / 3;
                    size_t remaining = section.indexCount / 3;
                    visited.assign(remaining, 0);
                    while (remaining != 0)
                    {
                        if (clusterIndex == artifact.clusters.size())
                            return Fail(error, "Virtual geometry is missing source triangles");
                        const auto& cluster = artifact.clusters[clusterIndex++];
                        if (cluster.meshIndex != meshIndex || cluster.sectionIndex != sectionIndex ||
                            cluster.materialId != section.materialId || cluster.firstTriangle != triangleOffset ||
                            cluster.triangleCount == 0 || cluster.triangleCount > artifact.clusterSize ||
                            cluster.triangleCount > remaining || !ValidateBounds(cluster))
                            return Fail(error, "Invalid virtual geometry cluster range, material or bounds");

                        for (uint32 i = 0; i < cluster.triangleCount; ++i)
                        {
                            const size_t source = artifact.sourceTriangles[triangleOffset++];
                            if (source < firstSource || source - firstSource >= visited.size() ||
                                visited[source - firstSource] != 0)
                                return Fail(error, "Source triangle is duplicated or outside its section");
                            visited[source - firstSource] = 1;

                            for (size_t corner = 0; corner < 3; ++corner)
                            {
                                const size_t vertex = indices[source * 3 + corner];
                                if (vertex >= mesh.GetVertexCount() ||
                                    !ContainsVertex(cluster, positions + vertex * 3))
                                    return Fail(error, "Invalid source vertex or cluster bounds exclude it");
                            }
                        }
                        remaining -= cluster.triangleCount;
                    }
                }
            }
            return (clusterIndex == artifact.clusters.size() &&
                    triangleOffset == artifact.sourceTriangles.size()) ||
                Fail(error, "Unreferenced virtual geometry cluster or triangle data");
        }

        uint64 EncodedSize(uint64 clusters, uint64 triangles)
        {
            return RVX_VIRTUAL_GEOMETRY_HEADER_SIZE + Hash::RVX_SHA256_DIGEST_SIZE +
                clusters * RVX_VIRTUAL_GEOMETRY_CLUSTER_STRIDE + triangles * RVX_WORD_SIZE;
        }

        void AppendWord(std::vector<uint8>& bytes, uint32 value)
        {
            for (uint32 shift = 0; shift < 32; shift += 8)
                bytes.push_back(static_cast<uint8>(value >> shift));
        }

        uint32 ReadWord(std::span<const uint8> bytes, size_t offset)
        {
            return static_cast<uint32>(bytes[offset]) |
                (static_cast<uint32>(bytes[offset + 1]) << 8) |
                (static_cast<uint32>(bytes[offset + 2]) << 16) |
                (static_cast<uint32>(bytes[offset + 3]) << 24);
        }

        void AppendCluster(std::vector<uint8>& bytes, const VirtualGeometryCluster& cluster)
        {
            AppendWord(bytes, cluster.meshIndex);
            AppendWord(bytes, cluster.sectionIndex);
            AppendWord(bytes, cluster.materialId);
            AppendWord(bytes, cluster.firstTriangle);
            AppendWord(bytes, cluster.triangleCount);
            for (float component : cluster.boundsMin)
                AppendWord(bytes, std::bit_cast<uint32>(component));
            for (float component : cluster.boundsMax)
                AppendWord(bytes, std::bit_cast<uint32>(component));
        }

        VirtualGeometryCluster ReadCluster(std::span<const uint8> bytes, size_t offset)
        {
            VirtualGeometryCluster cluster;
            cluster.meshIndex = ReadWord(bytes, offset);
            cluster.sectionIndex = ReadWord(bytes, offset + 4);
            cluster.materialId = ReadWord(bytes, offset + 8);
            cluster.firstTriangle = ReadWord(bytes, offset + 12);
            cluster.triangleCount = ReadWord(bytes, offset + 16);
            for (size_t axis = 0; axis < 3; ++axis)
            {
                cluster.boundsMin[axis] = std::bit_cast<float>(ReadWord(bytes, offset + 20 + axis * 4));
                cluster.boundsMax[axis] = std::bit_cast<float>(ReadWord(bytes, offset + 32 + axis * 4));
            }
            return cluster;
        }
    }

    bool SerializeVirtualGeometryArtifact(
        const VirtualGeometryArtifact& artifact, std::span<const CookedMeshRecord> meshes,
        std::vector<uint8>& outBytes, std::string& outError)
    {
        outBytes.clear();
        outError.clear();
        MeshCounts counts;
        const auto clusters = artifact.clusters.size();
        const auto triangles = artifact.sourceTriangles.size();
        if (!ValidateMeshes(meshes, artifact.clusterSize, counts, outError) ||
            !ValidateCounts(counts, clusters, triangles, outError) ||
            !ValidateClusters(artifact, meshes, outError))
            return false;

        const auto byteCount = EncodedSize(clusters, triangles);
        if (byteCount > outBytes.max_size())
            return Fail(outError, "Virtual geometry artifact is too large to encode");

        outBytes.reserve(static_cast<size_t>(byteCount));
        outBytes.insert(outBytes.end(), RVX_VIRTUAL_GEOMETRY_MAGIC.begin(), RVX_VIRTUAL_GEOMETRY_MAGIC.end());
        AppendWord(outBytes, RVX_VIRTUAL_GEOMETRY_VERSION);
        AppendWord(outBytes, 0);
        AppendWord(outBytes, artifact.clusterSize);
        AppendWord(outBytes, static_cast<uint32>(clusters));
        AppendWord(outBytes, static_cast<uint32>(triangles));
        AppendWord(outBytes, 0);
        outBytes.insert(outBytes.end(), artifact.meshDigest.begin(), artifact.meshDigest.end());
        for (const auto& cluster : artifact.clusters)
            AppendCluster(outBytes, cluster);
        for (const auto triangle : artifact.sourceTriangles)
            AppendWord(outBytes, triangle);
        const auto digest = Hash::ComputeSHA256(outBytes.data(), outBytes.size());
        outBytes.insert(outBytes.end(), digest.begin(), digest.end());
        return true;
    }

    bool DeserializeVirtualGeometryArtifact(
        std::span<const uint8> bytes, const Hash::SHA256Digest& expectedMeshDigest,
        std::span<const CookedMeshRecord> meshes, VirtualGeometryArtifact& outArtifact,
        std::string& outError)
    {
        outArtifact = {};
        outError.clear();
        if (bytes.size() < RVX_VIRTUAL_GEOMETRY_HEADER_SIZE + Hash::RVX_SHA256_DIGEST_SIZE ||
            !std::equal(RVX_VIRTUAL_GEOMETRY_MAGIC.begin(), RVX_VIRTUAL_GEOMETRY_MAGIC.end(), bytes.begin()) ||
            ReadWord(bytes, 8) != RVX_VIRTUAL_GEOMETRY_VERSION || ReadWord(bytes, 12) != 0 ||
            ReadWord(bytes, 28) != 0)
            return Fail(outError, "Unsupported or truncated virtual geometry header");

        if (!std::equal(expectedMeshDigest.begin(), expectedMeshDigest.end(), bytes.data() + 32))
            return Fail(outError, "Virtual geometry cooked mesh digest mismatch");

        const auto clusterSize = ReadWord(bytes, 16);
        const auto clusters = ReadWord(bytes, 20);
        const auto triangles = ReadWord(bytes, 24);
        if (EncodedSize(clusters, triangles) != bytes.size())
            return Fail(outError, "Invalid virtual geometry byte count");

        MeshCounts counts;
        if (!ValidateMeshes(meshes, clusterSize, counts, outError) ||
            !ValidateCounts(counts, clusters, triangles, outError))
            return false;

        const auto payloadSize = bytes.size() - Hash::RVX_SHA256_DIGEST_SIZE;
        const auto digest = Hash::ComputeSHA256(bytes.data(), payloadSize);
        if (!std::equal(digest.begin(), digest.end(), bytes.data() + payloadSize))
            return Fail(outError, "Virtual geometry artifact digest mismatch");

        VirtualGeometryArtifact decoded;
        decoded.meshDigest = expectedMeshDigest;
        decoded.clusterSize = clusterSize;
        if (clusters > decoded.clusters.max_size() || triangles > decoded.sourceTriangles.max_size())
            return Fail(outError, "Virtual geometry artifact is too large to decode");
        decoded.clusters.reserve(clusters);
        decoded.sourceTriangles.reserve(triangles);
        size_t offset = RVX_VIRTUAL_GEOMETRY_HEADER_SIZE;
        for (uint32 i = 0; i < clusters; ++i, offset += RVX_VIRTUAL_GEOMETRY_CLUSTER_STRIDE)
            decoded.clusters.push_back(ReadCluster(bytes, offset));
        for (uint32 i = 0; i < triangles; ++i, offset += RVX_WORD_SIZE)
            decoded.sourceTriangles.push_back(ReadWord(bytes, offset));
        if (!ValidateClusters(decoded, meshes, outError))
            return false;

        outArtifact = std::move(decoded);
        return true;
    }
}
