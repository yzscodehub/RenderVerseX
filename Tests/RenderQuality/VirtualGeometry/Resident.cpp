#include "Common/VirtualGeometryNative.h"
#include "GridArchive.h"
#include "Proxy16/Run.h"
#include "RockProxy.h"
#include "RockRaster.h"
#include "Visibility/Native.h"

#include "Core/Hash/SHA256.h"
#include "Core/MathTypes.h"
#include "Geometry/Asset/Mesh.h"
#include "Geometry/Asset/VertexAttribute.h"
#include "Resource/Cooked/CookedMeshArtifactReader.h"
#include "Resource/Cooked/VirtualGeometryArtifact.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace
{
    using namespace RVX;
    using namespace RVX::Test::VirtualGeometryNative;
    namespace fs = std::filesystem;

    constexpr uint64 RVX_MAX_MESH_FILE_BYTES = 512ull * 1024 * 1024;
    constexpr uint64 RVX_MAX_COMPANION_FILE_BYTES = 128ull * 1024 * 1024;
    constexpr size_t RVX_MAX_NODES = 64 * 1024;
    constexpr size_t RVX_MAX_EXPANDED_VERTICES = 8 * 1024 * 1024;
    constexpr size_t RVX_MAX_EXPANDED_TRIANGLES = 16 * 1024 * 1024;
    constexpr size_t RVX_MAX_EXPANDED_CLUSTERS = 1024 * 1024;
    constexpr size_t RVX_VIEW_HEADER_BYTES = 8 + 4 + 16 * 4;
    constexpr size_t RVX_VIEW_NODE_BYTES = 4 + 3 * 4;
    constexpr std::string_view RVX_VIEW_MAGIC = "RVXVIEW1";
    constexpr std::string_view RVX_AFFINE_MAGIC = "RVXVIEW2";
    constexpr size_t RVX_AFFINE_HEADER_BYTES = RVX_VIEW_HEADER_BYTES + 16 * 4 + 32;
    constexpr size_t RVX_AFFINE_NODE_BYTES = 2 * 4 + 12 * 4;
    static_assert(sizeof(float) == sizeof(uint32) && std::numeric_limits<float>::is_iec559);
    static_assert(RVX_MAX_EXPANDED_TRIANGLES < (std::numeric_limits<uint32>::max)() / 3);
    static_assert(RVX_MAX_EXPANDED_VERTICES < (std::numeric_limits<uint32>::max)());

    struct Node
    {
        uint32 meshIndex = 0;
        Position translation{};
        uint32 material = 0;
        Mat3 linear{1.0f};
    };

    struct View
    {
        std::array<float, 16> clipRows{};
        bool affine = false;
        std::array<float, 16> previousClipRows{};
        Hash::SHA256Digest source{};
        Hash::SHA256Digest digest{};
        std::vector<Node> nodes;
    };

    struct MeshClusterRange
    {
        size_t first = 0;
        size_t count = 0;
    };

    struct ResidentInput
    {
        RHIBackendType backend = RHIBackendType::None;
        Workload workload;
        fs::path depthDirectory;
        std::array<fs::path, 5> proxyFiles{};
        fs::path proxyArchive;
        std::string proxyLayout;
        RVX::Test::Visibility::Interpolation policy = RVX::Test::Visibility::Interpolation::Analytic;
        RVX::Test::Visibility::TimingMode timing = RVX::Test::Visibility::TimingMode::Off;
        RVX::Test::Visibility::FitMode fit = RVX::Test::Visibility::FitMode::Exhaustive;
        bool repair = false;
    };

    ResidentInput s_input;

    void Require(bool condition, const char* message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    std::vector<uint8> ReadBoundedFile(const fs::path& path, uint64 maxBytes)
    {
        if (!fs::is_regular_file(path))
            throw std::runtime_error("Input path does not name a regular file: " + path.string());
        const uint64 bytes = fs::file_size(path);
        if (bytes == 0 || bytes > maxBytes)
            throw std::runtime_error("Input file size is outside the lab limits: " + path.string());

        std::vector<uint8> data(static_cast<size_t>(bytes));
        std::ifstream stream(path, std::ios::binary);
        if (!stream.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size())) ||
            stream.peek() != std::char_traits<char>::eof() || stream.bad())
        {
            throw std::runtime_error("Could not read the complete input file: " + path.string());
        }
        return data;
    }

    uint32 ReadLittleEndianUint32(std::span<const uint8> bytes, size_t offset)
    {
        return static_cast<uint32>(bytes[offset]) |
            (static_cast<uint32>(bytes[offset + 1]) << 8) |
            (static_cast<uint32>(bytes[offset + 2]) << 16) |
            (static_cast<uint32>(bytes[offset + 3]) << 24);
    }

    float ReadFiniteFloat(std::span<const uint8> bytes, size_t offset)
    {
        const float value = std::bit_cast<float>(ReadLittleEndianUint32(bytes, offset));
        Require(std::isfinite(value), "View contains a non-finite value");
        return value;
    }

    View ReadView(const fs::path& path)
    {
        const auto bytes = ReadBoundedFile(path, RVX_AFFINE_HEADER_BYTES + RVX_MAX_NODES * RVX_AFFINE_NODE_BYTES);
        Require(bytes.size() >= RVX_VIEW_HEADER_BYTES, "Truncated view header");
        const std::string_view magic(reinterpret_cast<const char*>(bytes.data()), RVX_VIEW_MAGIC.size());
        View view;
        view.digest = Hash::ComputeSHA256(bytes.data(), bytes.size());
        view.affine = magic == RVX_AFFINE_MAGIC;
        Require(view.affine || magic == RVX_VIEW_MAGIC, "Unrecognized view header");
        const size_t header = view.affine ? RVX_AFFINE_HEADER_BYTES : RVX_VIEW_HEADER_BYTES;
        const size_t stride = view.affine ? RVX_AFFINE_NODE_BYTES : RVX_VIEW_NODE_BYTES;
        const size_t nodeCount = ReadLittleEndianUint32(bytes, RVX_VIEW_MAGIC.size());
        Require(nodeCount != 0 && nodeCount <= RVX_MAX_NODES &&
                bytes.size() == header + nodeCount * stride,
                "View node count does not match the payload");

        size_t offset = RVX_VIEW_MAGIC.size() + sizeof(uint32);
        const auto readFloat = [&]() {
            const float value = ReadFiniteFloat(bytes, offset);
            offset += sizeof(float);
            return value;
        };
        for (auto& component : view.clipRows)
            component = readFloat();
        if (view.affine)
        {
            for (auto& component : view.previousClipRows)
                component = readFloat();
            std::copy_n(bytes.begin() + offset, view.source.size(), view.source.begin());
            offset += view.source.size();
        }

        view.nodes.reserve(nodeCount);
        for (size_t i = 0; i < nodeCount; ++i)
        {
            Node node;
            node.meshIndex = ReadLittleEndianUint32(bytes, offset);
            offset += sizeof(uint32);
            if (view.affine)
            {
                node.material = ReadLittleEndianUint32(bytes, offset);
                offset += sizeof(uint32);
            }
            for (int row = 0; row < 3; ++row)
            {
                if (view.affine)
                    for (int column = 0; column < 3; ++column)
                        node.linear[column][row] = readFloat();
                node.translation[row] = readFloat();
            }
            const float determinant = glm::determinant(node.linear);
            Require(std::isfinite(determinant) && determinant > 1.e-12f,
                    "Singular or mirrored instance transform");
            view.nodes.push_back(node);
        }
        return view;
    }

    size_t AddWithinLimit(size_t count, size_t amount, size_t limit, const char* message)
    {
        Require(amount <= limit - count, message);
        return count + amount;
    }

    float Translate(float coordinate, float offset)
    {
        const float world = coordinate + offset;
        Require(std::isfinite(world), "Expanded world position or bound is non-finite");
        return world;
    }

    const float* FloatStream(const VertexAttribute* attribute, size_t components, size_t vertices)
    {
        Require(attribute && attribute->GetVertexCount() == vertices && attribute->GetType() == AttributeType::Float &&
                !attribute->IsNormalized() && attribute->GetComponents() == components && attribute->GetData(),
                "Expected a packed float stream for every surface vertex");
        return static_cast<const float*>(attribute->GetData());
    }

    void AppendSurface(Workload& work, const Node& node, const Mesh& mesh, const float* positions)
    {
        const size_t count = mesh.GetVertexCount();
        const auto* normal = FloatStream(mesh.GetAttribute(VertexBufferNames::Normal), 3, count);
        const auto* uv = mesh.GetAttribute(VertexBufferNames::UV);
        const auto* coords = FloatStream(uv ? uv : mesh.GetAttribute(VertexBufferNames::UV0), 2, count);
        const Mat3 inverseTranspose = glm::transpose(glm::inverse(node.linear));
        for (size_t i = 0; i < count; ++i)
        {
            Position world{};
            for (int row = 0; row < 3; ++row)
            {
                double value = 0.0;
                for (int column = 0; column < 3; ++column)
                    value += static_cast<double>(node.linear[column][row]) * positions[3*i + column];
                world[row] = static_cast<float>(value + node.translation[row]);
                Require(std::isfinite(world[row]), "Non-finite affine position");
            }
            const auto n = inverseTranspose * Vec3(normal[3*i], normal[3*i + 1], normal[3*i + 2]);
            const float length = glm::length(n);
            Require(std::isfinite(length) && length > 0.0f && std::isfinite(coords[2*i]) &&
                    std::isfinite(coords[2*i + 1]), "Invalid source normal or UV");
            work.positions.push_back(world);
            work.surfaces.push_back({{n.x / length, n.y / length, n.z / length},
                                     {coords[2*i], coords[2*i + 1]}, node.material});
        }
    }

    Workload BuildWorkload(const View& view, std::span<const Resource::CookedMeshRecord> meshes,
                           const Resource::VirtualGeometryArtifact& artifact, bool stable)
    {
        // Codec validation has established finite enclosing bounds, contiguous
        // source ordinal ranges and exactly one reference to every triangle.
        std::vector<MeshClusterRange> ranges(meshes.size());
        for (size_t index = 0; index < artifact.clusters.size(); ++index)
        {
            auto& range = ranges[artifact.clusters[index].meshIndex];
            if (range.count == 0)
                range.first = index;
            ++range.count;
        }
        for (size_t index = 0; index < meshes.size(); ++index)
        {
            const auto& mesh = *meshes[index].lodMeshes.front();
            const auto& sections = mesh.GetSubMeshes();
            Require(sections.size() == 1 && sections.front().indexOffset == 0 &&
                    sections.front().baseVertex == 0 && (view.affine || sections.front().materialId == 0) &&
                    sections.front().indexCount == mesh.GetIndexCount() && ranges[index].count != 0,
                    "Expected one complete section per mesh and material zero for RVXVIEW1");
        }

        size_t vertexCount = 0;
        size_t triangleCount = 0;
        size_t clusterCount = 0;
        for (const auto& node : view.nodes)
        {
            Require(node.meshIndex < meshes.size(), "View references a missing mesh");
            const auto& mesh = *meshes[node.meshIndex].lodMeshes.front();
            Require(!view.affine || (node.material != 0 && node.material == mesh.GetSubMeshes().front().materialId),
                    "Unexpected source material identity");
            vertexCount = AddWithinLimit(vertexCount, mesh.GetVertexCount(), RVX_MAX_EXPANDED_VERTICES,
                                         "Expanded geometry exceeds the lab vertex cap");
            triangleCount = AddWithinLimit(triangleCount, mesh.GetIndexCount() / 3, RVX_MAX_EXPANDED_TRIANGLES,
                                           "Expanded geometry exceeds the lab triangle cap");
            clusterCount = AddWithinLimit(clusterCount, ranges[node.meshIndex].count, RVX_MAX_EXPANDED_CLUSTERS,
                                          "Expanded geometry exceeds the lab cluster cap");
        }

        Workload work;
        work.clipRows = view.clipRows;
        work.previousClipRows = view.previousClipRows;
        if (view.affine)
            work.surfaces.reserve(vertexCount);
        work.positions.reserve(vertexCount);
        work.original.reserve(triangleCount * 3);
        work.ordered.reserve(triangleCount * 3);
        if (stable)
            work.sourceLeaves.resize(triangleCount, (std::numeric_limits<uint32>::max)());
        work.clusters.reserve(clusterCount);
        for (const auto& node : view.nodes)
        {
            const auto& mesh = *meshes[node.meshIndex].lodMeshes.front();
            const auto* positionAttribute = mesh.GetAttribute(VertexBufferNames::Position);
            const auto* positions = static_cast<const float*>(positionAttribute->GetData());
            const uint32 vertexBase = static_cast<uint32>(work.positions.size());
            if (view.affine)
                AppendSurface(work, node, mesh, positions);
            else
            {
                for (size_t i = 0; i < mesh.GetVertexCount(); ++i)
                {
                    Position position{};
                    for (size_t axis = 0; axis < position.size(); ++axis)
                        position[axis] = Translate(positions[i * position.size() + axis], node.translation[axis]);
                    work.positions.push_back(position);
                }
            }

            // Decode one instance at a time and retain only the expanded
            // original and cluster index streams across node iterations.
            const auto indices = mesh.GetIndices32();
            const size_t firstSource = work.original.size() / 3;
            Require(indices.size() == mesh.GetIndexCount(), "Cooked index count does not match the mesh");
            for (const uint32 index : indices)
            {
                Require(index < mesh.GetVertexCount(), "Cooked index references a missing vertex");
                work.original.push_back(vertexBase + index);
            }

            const auto range = ranges[node.meshIndex];
            for (size_t i = range.first; i < range.first + range.count; ++i)
            {
                const auto& leaf = artifact.clusters[i];
                auto expanded = leaf;
                expanded.firstTriangle = static_cast<uint32>(work.ordered.size() / 3);
                if (view.affine)
                {
                    Require(leaf.materialId == node.material, "Cluster material differs from the instance");
                    expanded.boundsMin.fill((std::numeric_limits<float>::max)());
                    expanded.boundsMax.fill((std::numeric_limits<float>::lowest)());
                }
                else
                {
                    for (size_t axis = 0; axis < expanded.boundsMin.size(); ++axis)
                    {
                        expanded.boundsMin[axis] = Translate(leaf.boundsMin[axis], node.translation[axis]);
                        expanded.boundsMax[axis] = Translate(leaf.boundsMax[axis], node.translation[axis]);
                    }
                }
                for (size_t j = 0; j < leaf.triangleCount; ++j)
                {
                    const size_t triangle = artifact.sourceTriangles[static_cast<size_t>(leaf.firstTriangle) + j];
                    if (stable)
                    {
                        Require(triangle < indices.size()/3 &&
                                work.sourceLeaves[firstSource + triangle] == (std::numeric_limits<uint32>::max)(),
                                "Invalid source-to-leaf permutation");
                        work.sourceLeaves[firstSource + triangle] = static_cast<uint32>(work.clusters.size());
                    }
                    const size_t first = triangle * 3;
                    for (size_t corner = 0; corner < 3; ++corner)
                    {
                        const uint32 index = vertexBase + indices[first + corner];
                        work.ordered.push_back(index);
                        if (view.affine)
                        {
                            const auto& p = work.positions[index];
                            for (size_t axis = 0; axis < p.size(); ++axis)
                            {
                                expanded.boundsMin[axis] = std::min(expanded.boundsMin[axis], p[axis]);
                                expanded.boundsMax[axis] = std::max(expanded.boundsMax[axis], p[axis]);
                            }
                        }
                    }
                }
                work.clusters.push_back(expanded);
            }
        }
        Require(work.positions.size() == vertexCount && work.original.size() == triangleCount * 3 &&
                work.ordered.size() == work.original.size() && work.clusters.size() == clusterCount,
                "Expanded workload does not match the admitted counts");
        return work;
    }

    std::vector<Resource::CookedMeshRecord> LoadMeshes(const fs::path& meshFile, const View& view,
                                                       Hash::SHA256Digest& meshDigest)
    {
        std::vector<Resource::CookedMeshRecord> meshes;
        std::string error;
        const auto bytes = ReadBoundedFile(meshFile, RVX_MAX_MESH_FILE_BYTES);
        if (!Resource::CookedMeshArtifactReader::ReadBytes(bytes, meshes, error))
            throw std::runtime_error("Cooked mesh rejected: " + error);
        meshDigest = Hash::ComputeSHA256(bytes.data(), bytes.size());
        Require(!view.affine || view.source == meshDigest, "View source digest mismatch");
        return meshes;
    }

    Workload LoadWorkload(const fs::path& meshFile, const fs::path& companionFile, const fs::path& viewFile,
                          bool stable, const fs::path& cut = {})
    {
        const auto view = ReadView(viewFile);
        Hash::SHA256Digest meshDigest{}, companion{};
        const auto meshes = LoadMeshes(meshFile, view, meshDigest);
        Resource::VirtualGeometryArtifact artifact;
        std::string error;
        {
            const auto bytes = ReadBoundedFile(companionFile, RVX_MAX_COMPANION_FILE_BYTES);
            if (!Resource::DeserializeVirtualGeometryArtifact(bytes, meshDigest, meshes, artifact, error))
                throw std::runtime_error("Geometry companion rejected: " + error);
            if (!cut.empty())
                companion = Hash::ComputeSHA256(bytes.data(), bytes.size());
        }
        auto work = BuildWorkload(view, meshes, artifact, stable);
        if (!cut.empty())
        {
            Require(view.affine && stable, "Rock cuts require an affine view and stable order");
            std::vector<RVX::Test::RockRaster::MeshRange> ranges;
            for (const auto& node : view.nodes)
            {
                const auto& mesh = *meshes[node.meshIndex].lodMeshes.front();
                const auto triangles = static_cast<uint32>(mesh.GetIndexCount()/3);
                ranges.push_back({node.meshIndex, static_cast<uint32>(mesh.GetVertexCount()), triangles,
                                  (triangles + 127u)/128u});
            }
            const auto payload = ReadBoundedFile(cut, 4 * 1024 * 1024);
            RVX::Test::RockRaster::Reader input(payload, "RVXROCK1", meshDigest, view.digest);
            RVX::Test::RockRaster::Apply(work, ranges, input, companion);
        }
        return work;
    }

    void TraceRocks(RHIBackendType backend, const fs::path& meshFile, const fs::path& viewFile,
                    const fs::path& rayFile, const fs::path& shader, const fs::path& output,
                    const fs::path& archive, std::string_view layout)
    {
        namespace Proxy = RVX::Test::RockProxy;
        const auto view = ReadView(viewFile);
        Require(view.affine, "Expected a source-bound rock view");
        Hash::SHA256Digest meshDigest{};
        const auto meshes = LoadMeshes(meshFile, view, meshDigest);
        std::vector<Proxy::Instance> instances;
        for (const auto& node : view.nodes)
        {
            Proxy::Instance item{node.meshIndex, node.material};
            for (int row = 0; row < 3; ++row)
            {
                for (int column = 0; column < 3; ++column)
                    item.transform[row*4 + column] = node.linear[column][row];
                item.transform[row*4 + 3] = node.translation[row];
            }
            instances.push_back(item);
        }
        const auto payload = ReadBoundedFile(rayFile, 256 * 1024);
        RVX::Test::RockRaster::Reader input(payload, "RVXROCKR", meshDigest, view.digest);
        const uint32 count = input.Read<uint32>();
        const uint32 versions = input.Read<uint32>();
        Require(count >= 4 && count <= 4096 && versions >= 3 && versions <= 64, "Invalid ray or cut count");
        std::vector<uint32> cuts(versions);
        for (auto& id : cuts)
            id = input.Read<uint32>();
        std::vector<Proxy::Ray> rays(count);
        for (auto& ray : rays)
            ray = input.Read<Proxy::Ray>();
        input.Finish();
        if (!layout.empty())
        {
            RVX::Test::Proxy16::Run(backend, meshes, meshDigest, archive, instances, view.clipRows,
                                    view.previousClipRows, rays, cuts, shader, layout, output);
            return;
        }
        Proxy::Run(backend, meshes, instances, rays, shader, output, cuts);
    }

    Workload LoadGrid(const fs::path& directory, const fs::path& selection)
    {
        // Camera-specific replacement cut, one byte per group. A missing
        // group is allowed only when the caller has culled its full AABB.
        constexpr size_t header = 140;
        const auto bytes = ReadBoundedFile(selection, header + 16384);
        Require(bytes.size() >= header && std::memcmp(bytes.data(), "RVXCUT01", 8) == 0,
                "Invalid geometry cut header");
        Hash::SHA256Digest source{};
        std::copy_n(bytes.begin() + 8, source.size(), source.begin());
        Hash::SHA256Digest expectedIndex{};
        std::copy_n(bytes.begin() + 40, expectedIndex.size(), expectedIndex.begin());
        const RVX::Test::Grid::Archive archive(directory, source, expectedIndex);
        Require(archive.GroupCount() == ReadLittleEndianUint32(bytes, 136) &&
                bytes.size() == header + archive.GroupCount(), "Incomplete cut");
        Workload work;
        work.compact = true;
        for (size_t i = 0; i < work.clipRows.size(); ++i)
            work.clipRows[i] = ReadFiniteFloat(bytes, 72 + i * 4);
        size_t vertices = 0, triangles = 0;
        uint64 readBytes = 0, decodedBytes = 0;
        for (uint32 group = 0; group < archive.GroupCount(); ++group)
        {
            const uint8 level = bytes[header + group];
            if (level == 255)
                continue;
            const auto& page = archive.Get(group, level);
            vertices = AddWithinLimit(vertices, page.vertices, RVX_MAX_EXPANDED_VERTICES, "Vertex limit");
            triangles = AddWithinLimit(triangles, page.indices / 3, RVX_MAX_EXPANDED_TRIANGLES, "Triangle limit");
            readBytes += page.storedSize;
            decodedBytes += page.size;
        }
        Require(vertices != 0 && triangles != 0, "Empty validation view");
        work.positions.reserve(vertices);
        work.original.reserve(triangles * 3);
        for (uint32 group = 0; group < archive.GroupCount(); ++group)
        {
            const uint8 level = bytes[header + group];
            if (level == 255)
                continue;
            const auto page = archive.Load(group, level);
            const auto base = static_cast<uint32>(work.positions.size());
            work.positions.insert(work.positions.end(), page.positions.begin(), page.positions.end());
            constexpr size_t leafIndices = 128 * 3;
            for (size_t start = 0; start < page.indices.size(); start += leafIndices)
            {
                Cluster leaf;
                leaf.meshIndex = group;
                leaf.firstTriangle = static_cast<uint32>(work.original.size()/3);
                const size_t end = std::min(start + leafIndices, page.indices.size());
                leaf.triangleCount = static_cast<uint32>((end - start)/3);
                leaf.boundsMin = leaf.boundsMax = page.positions[page.indices[start]];
                for (size_t i = start; i < end; ++i)
                {
                    const uint16 local = page.indices[i];
                    work.original.push_back(base + local);
                    for (size_t axis = 0; axis < 3; ++axis)
                    {
                        leaf.boundsMin[axis] = std::min(leaf.boundsMin[axis], page.positions[local][axis]);
                        leaf.boundsMax[axis] = std::max(leaf.boundsMax[axis], page.positions[local][axis]);
                    }
                }
                work.clusters.push_back(leaf);
            }
        }
        Require(work.positions.size() == vertices && work.original.size() == triangles*3, "Page totals differ");
        work.ordered = work.original;
        std::cout << "RVX_GRID_READ " << readBytes << ' ' << decodedBytes << ' '
                  << vertices << ' ' << triangles << '\n';
        return work;
    }

    TEST(ResidentCookedGeometry, TraceStableRocks)
    {
        const auto& files = s_input.proxyFiles;
        TraceRocks(s_input.backend, files[0], files[1], files[2], files[3], files[4],
                   s_input.proxyArchive, s_input.proxyLayout);
    }

    TEST(ResidentCookedGeometry, ResolveVisibility)
    {
        ASSERT_NO_FATAL_FAILURE(RVX::Test::Visibility::Run(
            s_input.backend, s_input.workload, s_input.depthDirectory, s_input.policy, s_input.timing,
            s_input.fit, s_input.repair));
    }

    TEST(ResidentCookedGeometry, CompareDirectAndIndirect)
    {
        std::vector<float32> depth;
        SurfaceExport surfaces;
        const bool exportDepth = !s_input.depthDirectory.empty();
        const bool exportSurface = exportDepth && !s_input.workload.surfaces.empty();
        ASSERT_NO_FATAL_FAILURE(RunWorkload(s_input.backend, s_input.workload, 2560u, 1440u,
                                            exportDepth ? &depth : nullptr, exportSurface ? &surfaces : nullptr));
        if (exportDepth)
        {
            ASSERT_EQ(depth.size(), 2560u*1440u);
            ASSERT_TRUE(fs::create_directory(s_input.depthDirectory));
            const auto save = [&](const char* name, const auto& values)
            {
                ASSERT_EQ(values.size(), depth.size());
                std::ofstream output(s_input.depthDirectory / name, std::ios::binary);
                output.write(reinterpret_cast<const char*>(values.data()),
                             static_cast<std::streamsize>(values.size()*sizeof(values.front())));
                output.close();
                ASSERT_TRUE(output);
            };
            save("depth.bin", depth);
            if (exportSurface)
            {
                save("material.bin", surfaces.material);
                save("normal.bin", surfaces.normal);
                save("uv.bin", surfaces.uv);
                save("velocity.bin", surfaces.velocity);
            }
        }
    }
}

int main(int argc, char** argv)
{
    const bool grid = argc == 6 && std::string_view(argv[2]) == "--grid";
    const bool typed = argc == 10 && std::string_view(argv[2]) == "--proxy-typed";
    const bool proxy = typed || (argc == 8 && std::string_view(argv[2]) == "--proxy");
    const bool rock = argc == 8 && std::string_view(argv[5]) == "--rock";
    const bool snap = argc == 7 && std::string_view(argv[5]) == "--visibility-snap";
    const bool fastTiming = argc == 7 && std::string_view(argv[5]) == "--visibility-time-fast";
    const bool fast = fastTiming || (argc == 7 && std::string_view(argv[5]) == "--visibility-fast");
    const bool covered = fastTiming || (argc == 7 && std::string_view(argv[5]) == "--visibility-time-covered");
    const bool timed = covered || (argc == 7 && std::string_view(argv[5]) == "--visibility-time");
    const bool repair = argc == 7 && std::string_view(argv[5]) == "--visibility-repair";
    const bool correct = repair || fast || timed || (argc == 7 && std::string_view(argv[5]) == "--visibility-correct");
    const bool visibility = correct || snap || (argc == 7 && std::string_view(argv[5]) == "--visibility");
    const std::string_view mode = argc == 6 ? argv[5] : "";
    const bool stable = mode == "--stable" || mode == "--stable-compact";
    if (!grid && !proxy && !rock && !visibility && argc != 5 && !(argc == 6 && (stable || mode == "--compact")))
    {
        std::cerr << "Usage: RVXVirtualGeometryLab <vulkan|dx12> <meshes.rva> <geometry.rvvg> <view.bin>"
                     " [--compact|--stable|--stable-compact]\n";
        std::cerr << "   or: RVXVirtualGeometryLab <vulkan|dx12> --grid <archive> <cut.bin> <new-directory>\n";
        std::cerr << "   or: ... <backend> <meshes> <companion> <view> --rock <cut> <new-directory>\n"
                     "   or: ... <backend> <meshes> <companion> <view> --visibility[-snap|-correct|-repair|-fast|-time|-time-covered|-time-fast] <new-directory>\n"
                     "   or: ... <backend> --proxy <meshes> <view> <rays> <shader> <new-directory>\n"
                     "   or: ... <backend> --proxy-typed <meshes> <view> <rays> <shader> <new-directory>"
                     " <pages> <source32|parts32|parts16|order32|order16>\n";
        return 2;
    }
    try
    {
        const std::string_view backend(argv[1]);
        if (backend == "vulkan")
            s_input.backend = RVX::RHIBackendType::Vulkan;
        else if (backend == "dx12")
            s_input.backend = RVX::RHIBackendType::DX12;
        else
            throw std::runtime_error("Backend must be vulkan or dx12");

        if (proxy)
        {
            // The test environment initializes logging before any GPU work.
            std::copy_n(argv + 3, s_input.proxyFiles.size(), s_input.proxyFiles.begin());
            if (typed)
            {
                s_input.proxyArchive = argv[8];
                s_input.proxyLayout = argv[9];
                Require(!s_input.proxyArchive.empty() &&
                    (s_input.proxyLayout == "source32" || s_input.proxyLayout == "parts32" ||
                     s_input.proxyLayout == "parts16" || s_input.proxyLayout == "order32" ||
                     s_input.proxyLayout == "order16"), "Invalid typed proxy input");
            }
        }
        else if (visibility)
        {
            s_input.repair = repair;
            if (fast)
                s_input.fit = RVX::Test::Visibility::FitMode::Estimated;
            if (timed)
                s_input.timing = covered ? RVX::Test::Visibility::TimingMode::Covered :
                                           RVX::Test::Visibility::TimingMode::Full;
            if (correct)
                s_input.policy = RVX::Test::Visibility::Interpolation::Corrected;
            else if (snap)
                s_input.policy = RVX::Test::Visibility::Interpolation::Grid;
            s_input.depthDirectory = argv[6];
            Require(!s_input.depthDirectory.empty() && !fs::exists(s_input.depthDirectory),
                    "Expected fresh visibility output");
            s_input.workload = LoadWorkload(argv[2], argv[3], argv[4], true);
            Require(!s_input.workload.surfaces.empty(), "Visibility validation requires actual mesh attributes");
        }
        else if (rock)
        {
            s_input.depthDirectory = argv[7];
            Require(*argv[6] && !s_input.depthDirectory.empty() && !fs::exists(s_input.depthDirectory),
                    "Expected an input cut and a fresh output directory");
            s_input.workload = LoadWorkload(argv[2], argv[3], argv[4], true, argv[6]);
        }
        else if (grid)
        {
            s_input.depthDirectory = argv[5];
            Require(!s_input.depthDirectory.empty() && !fs::exists(s_input.depthDirectory), "Expected fresh output");
            s_input.workload = LoadGrid(argv[3], argv[4]);
        }
        else
        {
            s_input.workload = LoadWorkload(argv[2], argv[3], argv[4], stable);
        }
        if (!proxy)
        {
            s_input.workload.compact = grid || rock || mode == "--compact" || mode == "--stable-compact";
            std::cout << "Admitted resident geometry with " << s_input.workload.positions.size()
                      << " vertices, " << s_input.workload.original.size() / 3
                      << " triangles, and " << s_input.workload.clusters.size() << " clusters\n";
        }
    }
    catch (const std::exception& error)
    {
        std::cerr << "Resident geometry input rejected: " << error.what() << '\n';
        return 2;
    }

    int testArgc = 1;
    char* testArgv[] = {argv[0], nullptr};
    ::testing::InitGoogleTest(&testArgc, testArgv);
    GTEST_FLAG_SET(filter, proxy ? "ResidentCookedGeometry.TraceStableRocks"
                                 : visibility ? "ResidentCookedGeometry.ResolveVisibility"
                                 : "ResidentCookedGeometry.CompareDirectAndIndirect");
    const int result = RUN_ALL_TESTS();
    const auto* unit = ::testing::UnitTest::GetInstance();
    if (unit->test_to_run_count() != 1 || unit->successful_test_count() != 1 || unit->skipped_test_count() != 0)
    {
        std::cerr << "Resident geometry requires one completed GPU comparison\n";
        return 1;
    }
    return result;
}
