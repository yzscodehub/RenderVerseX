#include "Tools/VirtualGeometryBuilder.h"

#include "Core/Hash/SHA256.h"
#include "Resource/Cooked/VirtualGeometryArtifact.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <limits>

namespace RVX::Tools
{
    namespace
    {
        constexpr size_t RVX_VERTEX_COMPONENTS = 3;
        constexpr uint32 RVX_TRIANGLE_INDEX_COUNT = 3;
        constexpr uint32 RVX_MORTON_AXIS_MAX = 1023;

        struct Bounds
        {
            std::array<float, RVX_VERTEX_COMPONENTS> lower;
            std::array<float, RVX_VERTEX_COMPONENTS> upper;

            Bounds()
            {
                lower.fill(std::numeric_limits<float>::max());
                upper.fill(std::numeric_limits<float>::lowest());
            }

            void Include(const float* position)
            {
                for (size_t axis = 0; axis < RVX_VERTEX_COMPONENTS; ++axis)
                {
                    lower[axis] = std::min(lower[axis], position[axis]);
                    upper[axis] = std::max(upper[axis], position[axis]);
                }
            }
        };

        uint32 SpreadMortonAxis(uint32 value)
        {
            // Insert two zero bits after each of the 10 input bits.
            value = (value | (value << 16)) & 0x030000FFu;
            value = (value | (value << 8)) & 0x0300F00Fu;
            value = (value | (value << 4)) & 0x030C30C3u;
            return (value | (value << 2)) & 0x09249249u;
        }

        void AddSectionClusters(
            uint32 meshIndex, uint32 sectionIndex, const SubMesh& section,
            std::span<const uint32> indices, const float* positions,
            Resource::VirtualGeometryArtifact& artifact, std::vector<uint64>& keys)
        {
            const size_t firstIndex = section.indexOffset;
            const size_t endIndex = firstIndex + section.indexCount;
            Bounds sectionBounds;
            for (size_t index = firstIndex; index < endIndex; ++index)
            {
                sectionBounds.Include(positions + size_t(indices[index]) * RVX_VERTEX_COMPONENTS);
            }

            std::array<double, RVX_VERTEX_COMPONENTS> axisScale{};
            for (size_t axis = 0; axis < RVX_VERTEX_COMPONENTS; ++axis)
            {
                const double extent = double(sectionBounds.upper[axis]) - sectionBounds.lower[axis];
                if (extent > 0.0)
                    axisScale[axis] = RVX_MORTON_AXIS_MAX / extent;
            }

            const uint32 firstTriangle = section.indexOffset / RVX_TRIANGLE_INDEX_COUNT;
            const size_t triangleCount = section.indexCount / RVX_TRIANGLE_INDEX_COUNT;
            keys.clear();
            keys.reserve(triangleCount);
            for (size_t index = firstIndex; index < endIndex; index += RVX_TRIANGLE_INDEX_COUNT)
            {
                const float* a = positions + size_t(indices[index]) * RVX_VERTEX_COMPONENTS;
                const float* b = positions + size_t(indices[index + 1]) * RVX_VERTEX_COMPONENTS;
                const float* c = positions + size_t(indices[index + 2]) * RVX_VERTEX_COMPONENTS;
                uint32 morton = 0;
                for (uint32 axis = 0; axis < RVX_VERTEX_COMPONENTS; ++axis)
                {
                    // Compute in double so a finite position can be close to float limits.
                    const double centroid = (double(a[axis]) + b[axis] + c[axis]) / 3.0;
                    const double coordinate = (centroid - sectionBounds.lower[axis]) * axisScale[axis];
                    const auto bin = static_cast<uint32>(std::clamp(coordinate, 0.0, double(RVX_MORTON_AXIS_MAX)));
                    morton |= SpreadMortonAxis(bin) << axis;
                }
                const uint32 ordinal = firstTriangle + static_cast<uint32>(
                    (index - firstIndex) / RVX_TRIANGLE_INDEX_COUNT);
                keys.push_back((uint64(morton) << 32) | ordinal);
            }
            std::sort(keys.begin(), keys.end());

            for (size_t offset = 0; offset < keys.size(); offset += artifact.clusterSize)
            {
                const size_t count = std::min(size_t(artifact.clusterSize), keys.size() - offset);
                Resource::VirtualGeometryCluster cluster{};
                cluster.meshIndex = meshIndex;
                cluster.sectionIndex = sectionIndex;
                cluster.materialId = section.materialId;
                cluster.firstTriangle = static_cast<uint32>(artifact.sourceTriangles.size());
                cluster.triangleCount = static_cast<uint32>(count);
                Bounds clusterBounds;
                for (size_t slot = offset; slot < offset + count; ++slot)
                {
                    const uint32 ordinal = static_cast<uint32>(keys[slot]);
                    artifact.sourceTriangles.push_back(ordinal);
                    const size_t index = size_t(ordinal) * RVX_TRIANGLE_INDEX_COUNT;
                    for (size_t corner = 0; corner < RVX_TRIANGLE_INDEX_COUNT; ++corner)
                    {
                        clusterBounds.Include(positions + size_t(indices[index + corner]) * RVX_VERTEX_COMPONENTS);
                    }
                }
                cluster.boundsMin = clusterBounds.lower;
                cluster.boundsMax = clusterBounds.upper;
                artifact.clusters.push_back(cluster);
            }
        }

        bool BuildMeshClusters(
            uint32 meshIndex, const Mesh& mesh,
            Resource::VirtualGeometryArtifact& artifact, std::string& outError)
        {
            const auto reject = [&](const char* reason)
            {
                outError = "Virtual geometry mesh " + std::to_string(meshIndex) + ": " + reason;
                return false;
            };
            if (mesh.GetPrimitiveType() != PrimitiveType::Triangles ||
                mesh.HasAttribute(VertexBufferNames::BoneIndices) ||
                mesh.HasAttribute(VertexBufferNames::BoneWeights))
            {
                return reject("expected static triangle geometry");
            }
            const VertexAttribute* attribute = mesh.GetAttribute(VertexBufferNames::Position);
            if (!attribute || attribute->GetType() != AttributeType::Float ||
                attribute->GetComponents() != RVX_VERTEX_COMPONENTS || attribute->IsNormalized() ||
                attribute->GetVertexCount() == 0 || attribute->GetVertexCount() != mesh.GetVertexCount() ||
                !attribute->GetData())
            {
                return reject("expected a nonempty float3 position attribute");
            }
            const auto* positions = static_cast<const float*>(attribute->GetData());
            if (!std::all_of(positions, positions + attribute->GetTotalSize() / sizeof(float),
                             [](float value) { return std::isfinite(value); }))
            {
                return reject("position data must be finite");
            }

            const std::vector<uint32> indices = mesh.GetIndices32();
            if (indices.empty() || indices.size() > std::numeric_limits<uint32>::max() ||
                indices.size() % RVX_TRIANGLE_INDEX_COUNT != 0 ||
                std::any_of(indices.begin(), indices.end(),
                            [&](uint32 index) { return index >= mesh.GetVertexCount(); }))
            {
                return reject("invalid indexed triangles");
            }

            const auto& sections = mesh.GetSubMeshes();
            if (sections.empty() || sections.size() > std::numeric_limits<uint32>::max())
                return reject("expected explicit nonempty material sections");

            size_t coveredIndices = 0;
            for (const SubMesh& section : sections)
            {
                if (section.indexOffset != coveredIndices || section.indexCount == 0 ||
                    section.indexCount % RVX_TRIANGLE_INDEX_COUNT != 0 ||
                    section.indexCount > indices.size() - coveredIndices || section.baseVertex != 0 ||
                    section.primitive.value_or(PrimitiveType::Triangles) != PrimitiveType::Triangles)
                {
                    return reject("expected contiguous triangle sections with zero base vertex");
                }
                coveredIndices += section.indexCount;
            }
            if (coveredIndices != indices.size())
                return reject("material sections did not cover the full index buffer");

            std::vector<uint64> keys;
            for (size_t sectionIndex = 0; sectionIndex < sections.size(); ++sectionIndex)
            {
                AddSectionClusters(meshIndex, static_cast<uint32>(sectionIndex), sections[sectionIndex],
                                   indices, positions, artifact, keys);
            }
            return true;
        }
    }

    bool BuildVirtualGeometry(
        const std::vector<uint8>& cookedMeshBytes, uint32 clusterSize,
        std::vector<uint8>& outBytes, std::string& outError)
    {
        outBytes.clear();
        outError.clear();
        if (cookedMeshBytes.empty())
        {
            outError = "Virtual geometry requires nonempty cooked mesh bytes";
            return false;
        }
        if (clusterSize != 64 && clusterSize != 128)
        {
            outError = "Virtual geometry cluster size must be 64 or 128";
            return false;
        }

        try
        {
            std::vector<Resource::CookedMeshRecord> meshes;
            if (!Resource::CookedMeshArtifactReader::ReadBytes(cookedMeshBytes, meshes, outError))
                return false;

            constexpr uint32 maxTriangles = std::numeric_limits<uint32>::max();
            size_t totalTriangles = 0;
            for (const auto& record : meshes)
            {
                if (record.lodMeshes.empty() || !record.lodMeshes.front())
                {
                    outError = "Virtual geometry requires LOD0 for each cooked mesh";
                    return false;
                }
                const auto& mesh = *record.lodMeshes.front();
                const size_t triangles = mesh.GetIndexCount() / RVX_TRIANGLE_INDEX_COUNT;
                if (triangles > maxTriangles - totalTriangles)
                {
                    outError = "Virtual geometry exceeds the triangle ordinal range";
                    return false;
                }
                totalTriangles += triangles;
            }

            const auto sourceDigest = Hash::ComputeSHA256(cookedMeshBytes.data(), cookedMeshBytes.size());
            std::vector<uint8> encoded;
            {
                Resource::VirtualGeometryArtifact artifact;
                artifact.meshDigest = sourceDigest;
                artifact.clusterSize = clusterSize;
                artifact.sourceTriangles.reserve(totalTriangles);
                for (size_t meshIndex = 0; meshIndex < meshes.size(); ++meshIndex)
                {
                    if (!BuildMeshClusters(static_cast<uint32>(meshIndex), *meshes[meshIndex].lodMeshes.front(),
                                           artifact, outError))
                    {
                        return false;
                    }
                }
                if (!Resource::SerializeVirtualGeometryArtifact(artifact, meshes, encoded, outError))
                    return false;
            }

            // Exercise the runtime reader against the source before publishing bytes.
            Resource::VirtualGeometryArtifact verified;
            if (!Resource::DeserializeVirtualGeometryArtifact(encoded, sourceDigest, meshes, verified, outError))
                return false;

            outBytes.swap(encoded);
            return true;
        }
        catch (const std::exception& exception)
        {
            outError = "Virtual geometry build failed: " + std::string(exception.what());
            return false;
        }
    }
}
