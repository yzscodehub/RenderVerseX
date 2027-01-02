#include "Common/FilesystemLinkTestSupport.h"
#include "Core/Diagnostics/ContentHash.h"
#include "Core/Hash/SHA256.h"
#include "Core/Job/JobSystem.h"
#include "Core/Log.h"
#include "Geometry/Asset/Mesh.h"
#include "Geometry/Asset/Model.h"
#include "Resource/Cooked/CookedMeshArtifactReader.h"
#include "Resource/Cooked/CookedMaterialArtifact.h"
#include "Resource/Cooked/CookedModelArtifact.h"
#include "AssetImport/GLTFImporter.h"
#include "AssetImport/TextureLoader.h"
#include "Resource/Cooked/CookedTextureArtifact.h"
#include "Resource/Cooked/VirtualGeometryArtifact.h"
#include "Resource/Cooked/VirtualGeometryPageCache.h"
#include "Resource/Cooked/VirtualGeometryPageStream.h"
#include "Resource/Cooked/VirtualGeometryPages.h"
#include "Resource/Loader/CookedModelLoader.h"
#include "Resource/Loader/MeshLoader.h"
#include "Resource/RenderUploadRequestBuilder.h"
#include "Resource/ResourceManager.h"
#include "Resource/Types/MeshResource.h"
#include "Resource/Types/ModelResource.h"
#include "Resource/Types/TextureResource.h"
#include "Tools/AssetPipeline.h"
#include "Tools/VirtualGeometryBuilder.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <limits>
#include <memory>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <variant>
#include <vector>

namespace
{
    namespace fs = std::filesystem;

    class TemporaryDirectory
    {
    public:
        TemporaryDirectory()
        {
            const auto token = std::chrono::steady_clock::now()
                                   .time_since_epoch()
                                   .count();
            m_path = fs::temp_directory_path() /
                     ("rvx_cooked_model_validation_" +
                      std::to_string(token));
            fs::create_directories(m_path);
        }

        ~TemporaryDirectory()
        {
            std::error_code error;
            fs::remove_all(m_path, error);
        }

        const fs::path& Get() const { return m_path; }

    private:
        fs::path m_path;
    };

    std::vector<RVX::uint8> ReadBytes(const fs::path& path)
    {
        std::ifstream file(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(file),
                std::istreambuf_iterator<char>()};
    }

    std::string ReadPrefix(const fs::path& path, size_t byteCount = 1024)
    {
        std::ifstream file(path, std::ios::binary);
        std::string prefix(byteCount, '\0');
        file.read(prefix.data(), static_cast<std::streamsize>(prefix.size()));
        prefix.resize(static_cast<size_t>(file.gcount()));
        return prefix;
    }

    constexpr std::string_view CoveragePng4x4 =
        "iVBORw0KGgoAAAANSUhEUgAAAAQAAAAECAYAAACp8Z5+AAAAIElEQVR4nGP4z8AARjCaEUwjAUaIDAMDI8N/RgiNpgIA+uwK+zkaM/EAAAAASUVORK5CYII=";
    constexpr std::string_view CoveragePng5x3 =
        "iVBORw0KGgoAAAANSUhEUgAAAAUAAAADCAYAAABbNsX4AAAAHklEQVR4nGNkYPjPgAz+MzD+Z0IRgQLG/+hKGRgYALpZBQEF2+28AAAAAElFTkSuQmCC";

    bool WriteCoverageGltf(const fs::path& output,
                           std::string_view png,
                           std::string_view materialDefinitions)
    {
        const auto fixture = ReadBytes(fs::path(RVX_SOURCE_DIR) / "Tests/Fixtures/ModelViewer/R7Triangle.gltf");
        const std::string source(fixture.begin(), fixture.end());
        const size_t materials = source.find("  \"materials\": ");
        const size_t buffers = source.find("  \"buffers\": ");
        if (materials == std::string::npos || buffers == std::string::npos || materials >= buffers)
        {
            return false;
        }
        std::ofstream file(output, std::ios::binary);
        file << source.substr(0, materials) << "  \"materials\": ["
             << materialDefinitions << "],\n"
             << "  \"images\": [{\"uri\":\"data:image/png;base64," << png << "\"}],\n"
             << "  \"textures\": [{\"source\":0}],\n"
             << source.substr(buffers);
        file.close();
        return static_cast<bool>(file);
    }

    std::string CoverageMaterial(std::string_view extras,
                                 std::string_view mode,
                                 std::string_view cutoff,
                                 std::string_view baseColorAlpha = "1")
    {
        return "{\"alphaMode\":\"" + std::string(mode) +
            "\",\"alphaCutoff\":" + std::string(cutoff) +
            ",\"pbrMetallicRoughness\":{\"baseColorFactor\":[1,1,1," + std::string(baseColorAlpha) +
            "],\"baseColorTexture\":{\"index\":0}}" + std::string(extras) + "}";
    }

    fs::path CoverageTexturePath(const fs::path& model)
    {
        return model.parent_path() / (model.stem().string() + ".rvdeps") / "textures/texture_0.rva";
    }

    std::string HexEncode(std::string_view value)
    {
        constexpr char digits[] = "0123456789abcdef";
        std::string encoded(value.size() * 2, '\0');
        for (size_t index = 0; index < value.size(); ++index)
        {
            const auto byte = static_cast<RVX::uint8>(value[index]);
            encoded[index * 2] = digits[byte >> 4u];
            encoded[index * 2 + 1] = digits[byte & 0x0fu];
        }
        return encoded;
    }

    std::vector<RVX::uint8> RewriteModelPayload(
        const std::vector<RVX::uint8>& bytes,
        const std::function<void(std::vector<std::string>&)>& rewrite)
    {
        constexpr std::string_view payloadBegin =
            "RVX_MODEL_PAYLOAD_BEGIN\n";
        constexpr std::string_view payloadEnd =
            "RVX_MODEL_PAYLOAD_END\n";
        const std::string serialized(
            reinterpret_cast<const char*>(bytes.data()), bytes.size());
        const size_t marker = serialized.find(payloadBegin);
        const size_t end = serialized.find(payloadEnd, marker);
        if (marker == std::string::npos || end == std::string::npos)
            throw std::runtime_error("Model artifact payload is missing");

        const size_t offset = marker + payloadBegin.size();
        std::istringstream input(serialized.substr(offset, end - offset));
        std::vector<std::string> lines;
        std::string line;
        while (std::getline(input, line))
            lines.push_back(std::move(line));
        rewrite(lines);

        std::string payload;
        for (const std::string& value : lines)
            payload += value + '\n';
        RVX::uint64 hash =
            RVX::Diagnostics::RVX_DIAGNOSTICS_FNV1A64_OFFSET_BASIS;
        for (const char value : payload)
        {
            hash ^= static_cast<RVX::uint8>(value);
            hash *= RVX::Diagnostics::RVX_DIAGNOSTICS_FNV1A64_PRIME;
        }
        std::ostringstream output;
        output << RVX::Resource::RVX_MODEL_ARTIFACT_MAGIC << '\n'
               << "schemaVersion="
               << RVX::Resource::RVX_MODEL_ARTIFACT_SCHEMA_VERSION << '\n'
               << "writerAbi="
               << RVX::Resource::RVX_MODEL_ARTIFACT_WRITER_ABI << '\n'
               << "flags="
               << (payload.find("animationPresent=1\n") != std::string::npos
                       ? 1
                       : 0)
               << '\n'
               << "contentHash="
               << RVX::Diagnostics::FormatContentHash(hash) << '\n'
               << "payloadSize=" << payload.size() << '\n'
               << payloadBegin << payload << payloadEnd;
        const std::string rebuilt = output.str();
        return {rebuilt.begin(), rebuilt.end()};
    }

    std::vector<RVX::uint8> AppendModelHeaderFields(
        const std::vector<RVX::uint8>& bytes,
        const std::vector<std::string>& fields)
    {
        constexpr std::string_view payloadBegin =
            "RVX_MODEL_PAYLOAD_BEGIN\n";
        std::string serialized(
            reinterpret_cast<const char*>(bytes.data()), bytes.size());
        const size_t marker = serialized.find(payloadBegin);
        if (marker == std::string::npos)
            throw std::runtime_error("Model artifact payload is missing");

        std::string appended;
        for (const std::string& field : fields)
            appended += field + '\n';
        serialized.insert(marker, appended);
        return {serialized.begin(), serialized.end()};
    }

    RVX::Resource::CookedModelArtifact MakeMinimalArtifact()
    {
        RVX::Resource::CookedModelArtifact artifact;
        artifact.logicalAssetId = "Models/Minimal.gltf";
        artifact.meshArtifactPath = "Minimal.rvdeps/meshes.rva";
        artifact.materialArtifacts.push_back({
            "Minimal.rvdeps/materials/material_0.rvmat",
            RVX::Hash::ComputeSHA256("minimal-material-0")});
        artifact.rootNode = std::make_shared<RVX::Node>("Root");
        artifact.bounds = RVX::AABB(
            RVX::Vec3(0.0f), RVX::Vec3(1.0f));
        return artifact;
    }

    bool RewriteField(std::vector<std::string>& lines,
                      std::string_view key,
                      std::string value)
    {
        const std::string prefix = std::string(key) + '=';
        for (std::string& line : lines)
        {
            if (line.starts_with(prefix))
            {
                line = prefix + std::move(value);
                return true;
            }
        }
        return false;
    }

    bool PrepareCookedModelBundle(
        RVX::Resource::CookedModelLoader& loader,
        const fs::path& path,
        RVX::Resource::PreparedResourceBundle& outBundle,
        RVX::Resource::ResourceLoadError* outError = nullptr)
    {
        RVX::Resource::ResourceLoadPreparationContext context;
        context.requestedPath = path.string();
        context.resolvedPath = path.string();
        context.assetKey = RVX::Resource::MakeAssetKey(
            context.requestedPath, RVX::Resource::ResourceType::Model);
        context.resourceIdentityPath = context.assetKey.canonicalPath;
        context.rootResourceId = RVX::Resource::GenerateResourceId(
            context.resourceIdentityPath);

        RVX::Resource::ResourceLoadError error;
        if (!loader.Prepare(context, outBundle, error))
        {
            if (outError)
                *outError = error;
            return false;
        }

        return true;
    }

    RVX::Resource::ModelHandle PrepareCookedModel(
        RVX::Resource::CookedModelLoader& loader,
        const fs::path& path,
        RVX::Resource::ResourceLoadError* outError = nullptr)
    {
        RVX::Resource::PreparedResourceBundle bundle;
        if (!PrepareCookedModelBundle(loader, path, bundle, outError))
            return {};

        std::vector<RVX::Resource::IResource*> resources;
        resources.reserve(bundle.GetEntries().size());
        for (const RVX::Resource::PreparedResourceEntry& entry :
             bundle.GetEntries())
        {
            resources.push_back(entry.resource.Get());
        }
        RVX::Resource::ResourceCache publicationCache;
        if (!publicationCache.StorePreparedBatch(resources))
            return {};

        auto* model = dynamic_cast<RVX::Resource::ModelResource*>(
            bundle.GetRoot().Get());
        return RVX::Resource::ModelHandle(model);
    }

    class ResourceManagerGuard final
    {
    public:
        ResourceManagerGuard(
            const RVX::Resource::ResourceManagerConfig& config,
            RVX::Resource::ResourceManagerDependencies dependencies)
        {
            m_manager.Initialize(config, std::move(dependencies));
        }

        ~ResourceManagerGuard()
        {
            m_manager.Shutdown();
        }

        RVX::Resource::ResourceManager& Get() noexcept
        {
            return m_manager;
        }

    private:
        RVX::Resource::ResourceManager m_manager;
    };

    class LogGuard final
    {
    public:
        LogGuard()
        {
            RVX::Log::Initialize();
        }

        ~LogGuard()
        {
            RVX::Log::Shutdown();
        }
    };

    RVX::Resource::ResourceContentIdentity MakeCookedArtifactIdentity(
        const std::vector<RVX::uint8>& bytes)
    {
        RVX::Resource::ResourceContentIdentity identity;
        identity.schemaVersion =
            RVX::Resource::RVX_RESOURCE_CONTENT_IDENTITY_SCHEMA_VERSION;
        identity.domain = RVX::Resource::ResourceContentIdentityDomain::CookedArtifact;
        identity.scope =
            RVX::Resource::ResourceContentIdentityScope::SelfContainedArtifact;
        identity.algorithm = RVX::Resource::ResourceContentHashAlgorithm::SHA256;
        identity.digest = RVX::Hash::FormatSHA256Digest(
            RVX::Hash::ComputeSHA256(bytes.data(), bytes.size()));
        identity.byteCount = bytes.size();
        identity.fileCount = 1;
        return identity;
    }
} // namespace

TEST(CookedModelProductValidation, RepairMeshRejectsInvalidPositionStreams)
{
    for (const int layout : {0, 1, 2})
    {
        SCOPED_TRACE(layout);
        RVX::Mesh mesh;
        mesh.SetBoundingBox(RVX::Vec3(-1.0f), RVX::Vec3(1.0f));
        mesh.SetIndices(std::vector<RVX::uint32>{0, 1, 2});
        switch (layout)
        {
        case 0:
            mesh.AddAttribute(RVX::VertexBufferNames::Position,
                              std::vector<RVX::Vec2>(3, RVX::Vec2(0.0f)));
            break;
        case 1:
            mesh.AddAttribute(RVX::VertexBufferNames::Position,
                              std::vector<RVX::int32>(9, 0), size_t{3});
            break;
        default:
            mesh.AddAttribute(RVX::VertexBufferNames::Position,
                              std::make_unique<RVX::VertexAttribute>(
                                  nullptr, 3, 3, RVX::AttributeType::Float));
            break;
        }

        // Ensure the unfixed implementation fails before an unsafe consumer runs.
        ASSERT_FALSE(mesh.IsValid());
        EXPECT_FALSE(mesh.ComputeBoundingBox());
        EXPECT_FALSE(mesh.GenerateNormals());
        EXPECT_FALSE(mesh.GenerateFlatNormalsTriList());
        ASSERT_TRUE(mesh.GetBoundingBox().has_value());
        EXPECT_EQ(mesh.GetBoundingBox()->GetMin(), RVX::Vec3(-1.0f));
        EXPECT_EQ(mesh.GetBoundingBox()->GetMax(), RVX::Vec3(1.0f));
        EXPECT_FALSE(mesh.HasAttribute(RVX::VertexBufferNames::Normal));
    }
}

TEST(CookedModelProductValidation, RepairMeshRejectsBadIndicesWithoutPartialBounds)
{
    RVX::Mesh mesh;
    mesh.SetPositions({{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}});
    mesh.SetNormals(std::vector<RVX::Vec3>(3, RVX::Vec3(1.0f, 0.0f, 0.0f)));
    mesh.SetIndices(std::vector<RVX::uint32>{0, 1, 2, 0, 1, 3});
    RVX::SubMesh first;
    first.indexCount = 3;
    first.localBounds = RVX::AABB(RVX::Vec3(-2.0f), RVX::Vec3(-1.0f));
    RVX::SubMesh last;
    last.indexOffset = 3;
    last.indexCount = 3;
    mesh.SetSubMeshes({first, last});

    ASSERT_FALSE(mesh.ValidateSubMeshes());
    mesh.ComputeSubMeshBounds();
    ASSERT_TRUE(mesh.GetSubMeshes()[0].localBounds.has_value());
    EXPECT_EQ(mesh.GetSubMeshes()[0].localBounds->GetMin(), RVX::Vec3(-2.0f));
    EXPECT_FALSE(mesh.GetSubMeshes()[1].localBounds.has_value());

    EXPECT_FALSE(mesh.GenerateNormals());
    const auto* normals = mesh.GetAttribute(RVX::VertexBufferNames::Normal);
    ASSERT_NE(normals, nullptr);
    EXPECT_EQ(normals->GetVector<RVX::Vec3>(0), (RVX::Vec3{1.0f, 0.0f, 0.0f}));

    mesh.SetIndices(std::vector<RVX::uint32>{0, 1, 2});
    first.indexOffset = std::numeric_limits<RVX::uint32>::max();
    mesh.SetSubMeshes({first});
    EXPECT_FALSE(mesh.ValidateSubMeshes());
}

TEST(CookedModelProductValidation, RepairMeshSubMeshBoundsResolveSignedBaseVertex)
{
    struct Case
    {
        RVX::int32 baseVertex;
        std::array<RVX::uint32, 3> rawIndices;
    };
    const std::array cases{
        Case{1, {0, 1, 2}},
        Case{-1, {2, 3, 4}},
    };

    for (const Case& test : cases)
    {
        SCOPED_TRACE(test.baseVertex);
        RVX::Mesh mesh;
        mesh.SetPositions({{9.0f, 9.0f, 9.0f}, {0.0f, 0.0f, 0.0f},
                           {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}});
        mesh.SetNormals(std::vector<RVX::Vec3>(4, RVX::Vec3(1.0f, 0.0f, 0.0f)));
        mesh.SetIndices(std::vector<RVX::uint32>(test.rawIndices.begin(), test.rawIndices.end()));
        RVX::SubMesh subMesh;
        subMesh.indexCount = 3;
        subMesh.baseVertex = test.baseVertex;
        mesh.AddSubMesh(subMesh);

        ASSERT_TRUE(mesh.ValidateSubMeshes());
        mesh.ComputeSubMeshBounds();
        const auto& bounds = mesh.GetSubMeshes().front().localBounds;
        ASSERT_TRUE(bounds.has_value());
        EXPECT_EQ(bounds->GetMin(), RVX::Vec3(0.0f));
        EXPECT_EQ(bounds->GetMax(), (RVX::Vec3{1.0f, 1.0f, 0.0f}));

        // Smooth normal generation uses the whole index stream and rejects
        // per-submesh offsets instead of computing normals for other faces.
        EXPECT_FALSE(mesh.GenerateNormals());
        const auto* normals = mesh.GetAttribute(RVX::VertexBufferNames::Normal);
        ASSERT_NE(normals, nullptr);
        EXPECT_EQ(normals->GetVector<RVX::Vec3>(1), (RVX::Vec3{1.0f, 0.0f, 0.0f}));
    }
}

TEST(CookedModelProductValidation, RepairMeshRejectsExcessiveBaseVertexWithValidRawIndices)
{
    RVX::Mesh mesh;
    mesh.SetPositions({{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}});
    mesh.SetIndices(std::vector<RVX::uint32>{0, 1, 2});

    for (const RVX::int32 baseVertex : {-1, 1})
    {
        SCOPED_TRACE(baseVertex);
        RVX::SubMesh subMesh;
        subMesh.indexCount = 3;
        subMesh.baseVertex = baseVertex;
        subMesh.localBounds = RVX::AABB(RVX::Vec3(-2.0f), RVX::Vec3(-1.0f));
        mesh.SetSubMeshes({subMesh});

        ASSERT_FALSE(mesh.ValidateSubMeshes());
        mesh.ComputeSubMeshBounds();
        const auto& bounds = mesh.GetSubMeshes().front().localBounds;
        ASSERT_TRUE(bounds.has_value());
        EXPECT_EQ(bounds->GetMin(), RVX::Vec3(-2.0f));
        EXPECT_EQ(bounds->GetMax(), RVX::Vec3(-1.0f));
        EXPECT_FALSE(mesh.GenerateNormals());
        EXPECT_FALSE(mesh.HasAttribute(RVX::VertexBufferNames::Normal));
    }
}

TEST(CookedModelProductValidation, RepairMeshTriangleBoundsAndNormalsRemainValid)
{
    RVX::Mesh mesh;
    mesh.SetPositions({{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}});
    mesh.SetIndices(std::vector<RVX::uint16>{0, 1, 2});
    RVX::SubMesh subMesh;
    subMesh.indexCount = 3;
    mesh.AddSubMesh(subMesh);

    ASSERT_TRUE(mesh.IsValid());
    ASSERT_TRUE(mesh.ValidateSubMeshes());
    ASSERT_TRUE(mesh.ComputeBoundingBox());
    mesh.ComputeSubMeshBounds();
    ASSERT_TRUE(mesh.GenerateNormals());
    const auto& bounds = mesh.GetBoundingBox();
    const auto& localBounds = mesh.GetSubMeshes().front().localBounds;
    ASSERT_TRUE(bounds.has_value());
    ASSERT_TRUE(localBounds.has_value());
    EXPECT_EQ(bounds->GetMin(), RVX::Vec3(0.0f));
    EXPECT_EQ(bounds->GetMax(), (RVX::Vec3{1.0f, 1.0f, 0.0f}));
    EXPECT_EQ(localBounds->GetMin(), bounds->GetMin());
    EXPECT_EQ(localBounds->GetMax(), bounds->GetMax());
    const auto* normals = mesh.GetAttribute(RVX::VertexBufferNames::Normal);
    ASSERT_NE(normals, nullptr);
    EXPECT_EQ(normals->GetVector<RVX::Vec3>(2), (RVX::Vec3{0.0f, 0.0f, 1.0f}));
}

TEST(CookedModelProductValidation, VirtualGeometryUsesTheCookedMeshIdentityAndKeepsModelLoadable)
{
    TemporaryDirectory temporary;
    const auto output = temporary.Get() / "Cube.rva";
    RVX::Tools::ModelImporter importer;
    const auto result = importer.Import(
        fs::path(RVX_SOURCE_DIR) / "Tests/Fixtures/Samples/PBRMaterialTextureCube.gltf", output);
    ASSERT_TRUE(result.success) << result.error;
    const auto original = ReadBytes(output);
    RVX::Resource::CookedModelArtifact model;
    std::string error;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(original, model, error)) << error;
    const auto meshBytes = ReadBytes(output.parent_path() / model.meshArtifactPath);
    const auto identity = RVX::Hash::ComputeSHA256(meshBytes.data(), meshBytes.size());
    std::vector<RVX::Resource::CookedMeshRecord> meshes;
    ASSERT_TRUE(RVX::Resource::CookedMeshArtifactReader::ReadBytes(meshBytes, meshes, error)) << error;
    ASSERT_EQ(meshes.size(), 5u);
    for (const auto limit : {64u, 128u})
    {
        std::vector<RVX::uint8> bytes;
        std::vector<RVX::uint8> repeated;
        ASSERT_TRUE(RVX::Tools::BuildVirtualGeometry(meshBytes, limit, bytes, error)) << error;
        ASSERT_TRUE(RVX::Tools::BuildVirtualGeometry(meshBytes, limit, repeated, error)) << error;
        EXPECT_EQ(bytes, repeated);
        RVX::Resource::VirtualGeometryArtifact decoded;
        ASSERT_TRUE(RVX::Resource::DeserializeVirtualGeometryArtifact(
            bytes, identity, meshes, decoded, error)) << error;
        EXPECT_EQ(decoded.clusterSize, limit);
        EXPECT_GE(decoded.clusters.size(), meshes.size());
        size_t triangles = 0;
        for (const auto& record : meshes)
            triangles += record.lodMeshes.front()->GetIndexCount() / 3;
        EXPECT_EQ(decoded.sourceTriangles.size(), triangles);
    }
    EXPECT_EQ(original, ReadBytes(output));
    RVX::Resource::CookedModelLoader loader;
    ASSERT_TRUE(PrepareCookedModel(loader, output));
}

namespace
{
    using Archive = RVX::Resource::VirtualGeometryPageArchive;
    using PageCache = RVX::Resource::VirtualGeometryPageCache;
    using PageStatus = RVX::Resource::VirtualGeometryPageReadStatus;
    using Residency = RVX::Resource::VirtualGeometryPageResidency;
    using Triangle = RVX::Resource::VirtualGeometryPageTriangle;
    using Bytes = std::vector<RVX::uint8>;
    using Digest = RVX::Hash::SHA256Digest;
    namespace Format = RVX::Resource::VirtualGeometryPageFormat;

    bool WriteGeometryFixture(const fs::path& path, const Bytes& bytes)
    {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        file.close();
        return static_cast<bool>(file);
    }

    void StorePageWord(Bytes& bytes, size_t offset, RVX::uint32 value)
    {
        for (size_t i = 0; i != 4; ++i)
            bytes.at(offset+i) = static_cast<RVX::uint8>(value >> (8*i));
    }

    Digest RefreshDirectoryHash(Bytes& bytes, size_t size)
    {
        auto destination = bytes.begin() + Format::RVX_DIRECTORY_HASH_OFFSET;
        std::fill_n(destination, Digest{}.size(), 0);
        const auto hash = RVX::Hash::ComputeSHA256(bytes.data(), size);
        std::copy(hash.begin(), hash.end(), destination);
        return hash;
    }

    class VirtualGeometryPageValidation : public testing::Test
    {
    protected:
        void SetUp() override
        {
            const auto output = directory.Get() / "Cube.rva";
            RVX::Tools::ModelImporter importer;
            const auto result = importer.Import(
                fs::path(RVX_SOURCE_DIR) / "Tests/Fixtures/Samples/PBRMaterialTextureCube.gltf", output);
            ASSERT_TRUE(result.success) << result.error;
            RVX::Resource::CookedModelArtifact model;
            ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(ReadBytes(output), model, error)) << error;
            meshBytes = ReadBytes(output.parent_path() / model.meshArtifactPath);
            source = RVX::Hash::ComputeSHA256(meshBytes.data(), meshBytes.size());
            ASSERT_TRUE(RVX::Resource::CookedMeshArtifactReader::ReadBytes(meshBytes, meshes, error)) << error;
            ASSERT_TRUE(RVX::Tools::BuildVirtualGeometryPages(meshBytes, 128, bytes, pin, error)) << error;
            ASSERT_TRUE(WriteGeometryFixture(path, bytes));
            ASSERT_TRUE(Archive::Open(path, source, pin, archive, error)) << error;
            ASSERT_GE(archive.GetPages().size(), 2u);
        }

        TemporaryDirectory directory;
        fs::path path = directory.Get() / "geometry.rvpages";
        Bytes meshBytes;
        Bytes bytes;
        std::vector<RVX::Resource::CookedMeshRecord> meshes;
        Digest source{};
        Digest pin{};
        Archive archive;
        std::string error;
    };
}

TEST_F(VirtualGeometryPageValidation, IndependentReadsReconstructEverySourceTriangle)
{
    using namespace RVX;
    for (const auto limit : {64u, 128u})
    {
        Bytes data;
        Digest identity{};
        ASSERT_TRUE(Tools::BuildVirtualGeometryPages(meshBytes, limit, data, identity, error)) << error;
        if (limit == 128u)
        {
            EXPECT_EQ(identity, pin);
            EXPECT_EQ(data, bytes);
        }
        ASSERT_TRUE(WriteGeometryFixture(path, data));
        ASSERT_TRUE(Archive::Open(path, source, identity, archive, error)) << error;
        EXPECT_EQ(archive.GetClusterSize(), limit);
        EXPECT_EQ(archive.GetArchiveSize(), data.size());
        ASSERT_GE(archive.GetPages().size(), 2u);
        EXPECT_EQ(archive.GetDirectorySize(), archive.GetPages().front().fileOffset);
        std::vector<std::vector<uint8>> seen;
        for (const auto& mesh : meshes)
            seen.emplace_back(mesh.lodMeshes.front()->GetIndexCount()/3, 0);
        std::vector<Triangle> entries;
        for (size_t i = archive.GetPages().size(); i-- > 0;)
        {
            const auto& page = archive.GetPages()[i];
            ASSERT_LT(page.meshIndex, meshes.size());
            const auto& mesh = *meshes[page.meshIndex].lodMeshes.front();
            ASSERT_LT(page.sectionIndex, mesh.GetSubMeshes().size());
            const auto section = mesh.GetSubMeshes()[page.sectionIndex];
            EXPECT_EQ(page.materialId, section.materialId);
            EXPECT_EQ(page.sectionFirstTriangle, section.indexOffset/3);
            EXPECT_EQ(page.sectionTriangleCount, section.indexCount/3);
            EXPECT_EQ(page.vertexCount, mesh.GetVertexCount());
            EXPECT_LE(page.byteCount, 65536u);
            ASSERT_TRUE(archive.ReadPage(static_cast<uint32>(i), entries, error)) << error;
            ASSERT_EQ(entries.size(), page.triangleCount);
            const auto indices = mesh.GetIndices32();
            for (const auto& t : entries)
            {
                ASSERT_LT(t.sourceTriangle, seen[page.meshIndex].size());
                EXPECT_EQ(seen[page.meshIndex][t.sourceTriangle]++, 0u);
                for (size_t corner = 0; corner != 3; ++corner)
                    EXPECT_EQ(t.indices[corner], indices[3*t.sourceTriangle+corner]);
            }
        }
        for (const auto& mask : seen)
            EXPECT_TRUE(std::all_of(mask.begin(), mask.end(), [](uint8 value) { return value == 1; }));
        EXPECT_FALSE(archive.ReadPage(static_cast<uint32>(archive.GetPages().size()), entries, error));
        EXPECT_TRUE(entries.empty());
        EXPECT_FALSE(error.empty());
    }
}

TEST_F(VirtualGeometryPageValidation, CorruptPageIsLazyAndIsolated)
{
    auto damaged = bytes;
    damaged.at(static_cast<size_t>(archive.GetPages()[0].fileOffset)) ^= 1u;
    ASSERT_TRUE(WriteGeometryFixture(path, damaged));
    Archive reader;
    ASSERT_TRUE(Archive::Open(path, source, pin, reader, error)) << error;
    std::vector<Triangle> out(1);
    EXPECT_FALSE(reader.ReadPage(0, out, error));
    EXPECT_TRUE(out.empty());
    EXPECT_FALSE(error.empty());
    ASSERT_TRUE(reader.ReadPage(1, out, error)) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_FALSE(out.empty());
    damaged.pop_back();
    ASSERT_TRUE(WriteGeometryFixture(path, damaged));
    EXPECT_FALSE(reader.ReadPage(1, out, error));
    EXPECT_TRUE(out.empty());
    EXPECT_FALSE(Archive::Open(path, source, pin, reader, error));
    EXPECT_TRUE(reader.GetPages().empty());
    EXPECT_TRUE(reader.GetClusters().empty());
    EXPECT_FALSE(reader.ReadPage(0, out, error));
}

TEST_F(VirtualGeometryPageValidation, ConcurrentReadsDoNotShareSeekState)
{
    const auto read = [this](RVX::uint32 page)
    {
        std::string localError;
        std::vector<Triangle> entries;
        for (int i = 0; i != 32; ++i)
        {
            if (!archive.ReadPage(page, entries, localError) ||
                entries.size() != archive.GetPages()[page].triangleCount || !localError.empty())
                return false;
        }
        return true;
    };
    auto other = std::async(std::launch::async, read, 0u);
    EXPECT_TRUE(read(1u));
    EXPECT_TRUE(other.get());
}

TEST_F(VirtualGeometryPageValidation, RejectsStalePinsAndMalformedDirectoryBeforeReads)
{
    auto wrong = source;
    wrong.back() ^= 1u;
    Archive reader;
    EXPECT_FALSE(Archive::Open(path, wrong, pin, reader, error));
    EXPECT_FALSE(error.empty());
    wrong = pin;
    wrong[0] ^= 1u;
    EXPECT_FALSE(Archive::Open(path, source, wrong, reader, error));
    const size_t size = static_cast<size_t>(archive.GetDirectorySize());
    const size_t page = Format::RVX_HEADER_BYTES;
    const size_t cluster = page + archive.GetPages().size()*Format::RVX_PAGE_RECORD_BYTES;
    // Re-hash malformed records so that structural checks must reject them.
    for (const auto [offset,value] : std::vector<std::pair<size_t,RVX::uint32>>{
             {8,3}, {16,65535}, {20,96}, {24,0xffffffffu}, {28,0xffffffffu},
             {40,0xffffffffu}, {48,0}, {120,1}, {page+12,1}, {page+16,0},
             {page+20,0}, {page+32,1}, {page+40,65537}, {page+44,0},
             {cluster+12,1}, {cluster+16,0}, {cluster+20,0x7fc00000u}})
    {
        SCOPED_TRACE(offset);
        auto damaged = bytes;
        StorePageWord(damaged, offset, value);
        const auto fresh = RefreshDirectoryHash(damaged, size);
        ASSERT_TRUE(WriteGeometryFixture(path, damaged));
        EXPECT_FALSE(Archive::Open(path, source, fresh, reader, error));
        EXPECT_FALSE(error.empty());
        EXPECT_TRUE(reader.GetPages().empty());
    }
}

TEST_F(VirtualGeometryPageValidation, PageDecoderChecksBoundsBeyondDigest)
{
    const auto& page = archive.GetPages().front();
    const auto offset = static_cast<size_t>(page.fileOffset);
    const auto size = static_cast<size_t>(archive.GetDirectorySize());
    ASSERT_GE(page.triangleCount, 2u);
    for (const auto lane : {0u, 1u, 2u})
    {
        auto damaged = bytes;
        if (lane == 2u)
            std::copy_n(damaged.begin()+offset, 4, damaged.begin()+offset+Format::RVX_TRIANGLE_BYTES);
        else
            StorePageWord(damaged, offset+4*lane, 0xffffffffu);
        const auto digest = RVX::Hash::ComputeSHA256(damaged.data()+offset, page.byteCount);
        std::copy(digest.begin(), digest.end(), damaged.begin()+Format::RVX_HEADER_BYTES+48);
        const auto fresh = RefreshDirectoryHash(damaged, size);
        ASSERT_TRUE(WriteGeometryFixture(path, damaged));
        Archive reader;
        ASSERT_TRUE(Archive::Open(path, source, fresh, reader, error)) << error;
        std::vector<Triangle> out(1);
        EXPECT_FALSE(reader.ReadPage(0, out, error));
        EXPECT_TRUE(out.empty());
        EXPECT_FALSE(error.empty());
    }
}

TEST_F(VirtualGeometryPageValidation, FailedCookClearsAllOutputs)
{
    EXPECT_FALSE(RVX::Tools::BuildVirtualGeometryPages(meshBytes, 0, bytes, pin, error));
    EXPECT_TRUE(bytes.empty());
    EXPECT_EQ(pin, Digest{});
    EXPECT_FALSE(error.empty());
    bytes.push_back(1u);
    pin.front() = 1u;
    EXPECT_FALSE(RVX::Tools::BuildVirtualGeometryPages({}, 128, bytes, pin, error));
    EXPECT_TRUE(bytes.empty());
    EXPECT_EQ(pin, Digest{});
    EXPECT_FALSE(error.empty());
}

namespace
{
    // Two sections deliberately share a material. The short second section
    // must have its own page even when the previous page has free space.
    Bytes MakePageMesh(RVX::uint32 triangles, unsigned baseWidth = 3, unsigned lodWidth = 3,
                       bool wrongCount = false, int nonfiniteLod = -1)
    {
        std::ostringstream data;
        data << "RVX_MESH_PREBAKE_V1\nmeshCount=1\nwrittenLODCount=2\n";
        const auto record = [&](const std::string& prefix, const std::string& tag, unsigned width,
                                RVX::uint32 count, bool base)
        {
            const size_t size = 3u * width * sizeof(float);
            data << tag << "_BEGIN\n"
                 << prefix << ".vertexCount=3\n"
                 << prefix << ".indexCount=" << (3*count + (base && wrongCount ? 1 : 0)) << "\n"
                 << prefix << ".attributeCount=1\n"
                 << prefix << ".attribute.0.name=position\n"
                 << prefix << ".attribute.0.components=" << width << "\n"
                 << prefix << ".attribute.0.type=Float\n"
                 << prefix << ".attribute.0.normalized=0\n"
                 << prefix << ".attribute.0.byteSize=" << size << "\n";
            if (base)
            {
                data << "mesh.0.name=Pages\nmesh.0.indexType=UInt32\nmesh.0.primitive=Triangles\n"
                     << "mesh.0.subMeshCount=2\nmesh.0.writtenLODCount=2\n"
                     << "mesh.0.subMesh.0.indexOffset=0\nmesh.0.subMesh.0.indexCount=" << 3*triangles << "\n"
                     << "mesh.0.subMesh.0.baseVertex=0\nmesh.0.subMesh.0.materialId=5\n"
                     << "mesh.0.subMesh.1.indexOffset=" << 3*triangles << "\nmesh.0.subMesh.1.indexCount=3\n"
                     << "mesh.0.subMesh.1.baseVertex=0\nmesh.0.subMesh.1.materialId=5\n"
                     << "mesh.0.indexDataSize=" << 3*count*sizeof(RVX::uint32) << "\n";
            }
            data << tag << "_INDEX_DATA_BEGIN\n";
            const std::array<RVX::uint32,3> indices{0,1,2};
            for (RVX::uint32 tri = 0; tri < count; ++tri)
                data.write(reinterpret_cast<const char*>(indices.data()), sizeof(indices));
            data << "\n" << tag << "_INDEX_DATA_END\n" << tag << "_ATTRIBUTE_0_DATA_BEGIN name=position\n";
            std::vector<float> values(3u*width);
            values.at(width) = 1.f;
            values.at(2*width+1) = 1.f;
            if (nonfiniteLod == (base ? 0 : 1))
                values.front() = (std::numeric_limits<float>::infinity)();
            data.write(reinterpret_cast<const char*>(values.data()), static_cast<std::streamsize>(size));
            data << "\n" << tag << "_ATTRIBUTE_0_DATA_END\n" << tag << "_END\n";
        };
        record("mesh.0", "RVX_MESH_0", baseWidth, triangles+1, true);
        record("mesh.0.lod.1", "RVX_MESH_0_LOD_1", lodWidth, 1, false);
        data << "RVX_MESH_PREBAKE_END\n";
        const auto text = data.str();
        return Bytes(text.begin(), text.end());
    }
}

TEST_F(VirtualGeometryPageValidation, CacheChecksIdentityCapacityAndInvalidRequests)
{
    EXPECT_FALSE(PageCache::Open(path, source, pin, 0, error));
    EXPECT_FALSE(error.empty());
    auto wrong = source;
    wrong.front() ^= 1u;
    EXPECT_FALSE(PageCache::Open(path, wrong, pin, 1, error));
    EXPECT_FALSE(error.empty());
    wrong = pin;
    wrong.back() ^= 1u;
    EXPECT_FALSE(PageCache::Open(path, source, wrong, 1, error));
    EXPECT_FALSE(error.empty());

    constexpr auto maximum = (std::numeric_limits<RVX::uint32>::max)();
    auto cache = PageCache::Open(path, source, pin, maximum, error);
    ASSERT_TRUE(cache) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(cache->GetPageLimit(), archive.GetPages().size());
    EXPECT_EQ(cache->GetArchive().GetArchiveSize(), bytes.size());
    EXPECT_EQ(cache->GetArchive().GetClusterSize(), 128u);
    EXPECT_EQ(cache->GetResidentPageCount(), 0u);
    EXPECT_EQ(cache->GetResidentPayloadBytes(), 0u);
    EXPECT_EQ(cache->GetResidency(0), Residency::Missing);

    std::span<const Triangle> view;
    std::vector<Triangle> decoded;
    for (const auto invalid : {cache->GetPageLimit(), maximum})
    {
        ASSERT_EQ(cache->Acquire(0, view, error), PageStatus::Ready) << error;
        ASSERT_FALSE(view.empty());
        EXPECT_TRUE(error.empty());
        EXPECT_EQ(cache->GetResidency(invalid), Residency::InvalidPage);
        EXPECT_EQ(cache->Acquire(invalid, view, error), PageStatus::InvalidPage);
        EXPECT_TRUE(view.empty());
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(cache->GetResidency(0), Residency::Resident);
        EXPECT_EQ(cache->GetResidentPageCount(), 1u);
        EXPECT_EQ(cache->GetResidentPayloadBytes(), archive.GetPages()[0].byteCount);

        ASSERT_EQ(archive.ReadPageChecked(0, decoded, error), PageStatus::Ready) << error;
        ASSERT_FALSE(decoded.empty());
        EXPECT_TRUE(error.empty());
        EXPECT_EQ(archive.ReadPageChecked(invalid, decoded, error), PageStatus::InvalidPage);
        EXPECT_TRUE(decoded.empty());
        EXPECT_FALSE(error.empty());
    }
    auto malformed = bytes;
    malformed.front() ^= 1u;
    ASSERT_TRUE(WriteGeometryFixture(path, malformed));
    EXPECT_FALSE(PageCache::Open(path, source, pin, 1, error));
    EXPECT_FALSE(error.empty());
}

TEST_F(VirtualGeometryPageValidation, CacheUsesAccessOrderAndChargesOnlyResidentTriangleBytes)
{
    // Two complete pages, seven triangles, then a separate one-triangle section.
    const auto input = MakePageMesh(8199);
    const auto meshDigest = RVX::Hash::ComputeSHA256(input.data(), input.size());
    const auto file = directory.Get() / "lru.rvpages";
    for (const auto limit : {64u, 128u})
    {
        SCOPED_TRACE(limit);
        Bytes encoded;
        Digest identity{};
        ASSERT_TRUE(RVX::Tools::BuildVirtualGeometryPages(input, limit, encoded, identity, error)) << error;
        ASSERT_TRUE(WriteGeometryFixture(file, encoded));
        auto cache = PageCache::Open(file, meshDigest, identity, 2, error);
        ASSERT_TRUE(cache) << error;
        const auto pages = cache->GetArchive().GetPages();
        ASSERT_EQ(pages.size(), 4u);
        EXPECT_EQ(cache->GetPageLimit(), 2u);
        std::span<const Triangle> view;
        ASSERT_EQ(cache->Acquire(0, view, error), PageStatus::Ready) << error;
        EXPECT_EQ(view.size(), 4096u);
        ASSERT_EQ(cache->Acquire(1, view, error), PageStatus::Ready) << error;
        EXPECT_EQ(view.size(), 4096u);
        EXPECT_EQ(cache->GetResidentPayloadBytes(), 2ull * Format::RVX_MAX_PAGE_BYTES);
        // A real hit protects 0. Merely inspecting 1 must not protect it.
        ASSERT_EQ(cache->Acquire(0, view, error), PageStatus::Ready) << error;
        EXPECT_EQ(cache->GetResidency(1), Residency::Resident);
        EXPECT_EQ(cache->GetResidency(1), Residency::Resident);
        ASSERT_EQ(cache->Acquire(2, view, error), PageStatus::Ready) << error;
        ASSERT_EQ(view.size(), 7u);
        EXPECT_EQ(cache->GetResidency(0), Residency::Resident);
        EXPECT_EQ(cache->GetResidency(1), Residency::Missing);
        EXPECT_EQ(cache->GetResidency(2), Residency::Resident);
        EXPECT_EQ(cache->GetResidentPayloadBytes(), Format::RVX_MAX_PAGE_BYTES + 7u * Format::RVX_TRIANGLE_BYTES);
        // Querying 0 cannot move it ahead of 2, despite its larger payload.
        EXPECT_EQ(cache->GetResidency(0), Residency::Resident);
        ASSERT_EQ(cache->Acquire(3, view, error), PageStatus::Ready) << error;
        ASSERT_EQ(view.size(), 1u);
        EXPECT_EQ(view.front().sourceTriangle, 8199u);
        EXPECT_EQ(view.front().indices, (std::array<RVX::uint32, 3>{0, 1, 2}));
        EXPECT_EQ(cache->GetResidency(0), Residency::Missing);
        EXPECT_EQ(cache->GetResidency(2), Residency::Resident);
        EXPECT_EQ(cache->GetResidency(3), Residency::Resident);
        EXPECT_EQ(cache->GetResidentPageCount(), 2u);
        EXPECT_EQ(cache->GetResidentPayloadBytes(), 8u * Format::RVX_TRIANGLE_BYTES);

        ASSERT_EQ(cache->Acquire(1, view, error), PageStatus::Ready) << error;
        EXPECT_EQ(cache->GetResidency(2), Residency::Missing);
        EXPECT_EQ(cache->GetResidentPayloadBytes(), pages[1].byteCount + pages[3].byteCount);
        std::vector<Triangle> expected;
        ASSERT_TRUE(cache->GetArchive().ReadPage(1, expected, error)) << error;
        ASSERT_EQ(view.size(), expected.size());
        EXPECT_TRUE(std::equal(view.begin(), view.end(), expected.begin(), [](const Triangle& a, const Triangle& b) {
            return a.sourceTriangle == b.sourceTriangle && a.indices == b.indices;
        }));

        // Move the middle slot to the front, hit it again, and force two
        // evictions. This exercises both links of a nonterminal LRU entry.
        auto three = PageCache::Open(file, meshDigest, identity, 3, error);
        ASSERT_TRUE(three) << error;
        for (const auto page : {0u, 1u, 2u, 1u, 1u, 3u})
        {
            ASSERT_EQ(three->Acquire(page, view, error), PageStatus::Ready) << error;
            EXPECT_EQ(view.size(), pages[page].triangleCount);
        }
        EXPECT_EQ(three->GetResidency(0), Residency::Missing);
        ASSERT_EQ(three->Acquire(0, view, error), PageStatus::Ready) << error;
        EXPECT_EQ(three->GetResidency(2), Residency::Missing);
        EXPECT_EQ(three->GetResidency(1), Residency::Resident);
        EXPECT_EQ(three->GetResidency(3), Residency::Resident);
        EXPECT_EQ(three->GetResidentPageCount(), 3u);
        EXPECT_EQ(three->GetResidentPayloadBytes(), 2ull * Format::RVX_MAX_PAGE_BYTES + Format::RVX_TRIANGLE_BYTES);
    }
}

TEST_F(VirtualGeometryPageValidation, CacheRetriesUnavailableWithoutEvictingAResidentPage)
{
    auto cache = PageCache::Open(path, source, pin, 1, error);
    ASSERT_TRUE(cache) << error;
    std::span<const Triangle> view;
    ASSERT_EQ(cache->Acquire(0, view, error), PageStatus::Ready) << error;
    const auto saved = directory.Get() / "offline.rvpages";
    fs::rename(path, saved);
    for (const bool truncated : {false, true})
    {
        SCOPED_TRACE(truncated);
        if (truncated)
        {
            auto shortFile = bytes;
            shortFile.pop_back();
            ASSERT_TRUE(WriteGeometryFixture(path, shortFile));
        }
        // A cache hit is still readable without reopening the backing file.
        ASSERT_EQ(cache->Acquire(0, view, error), PageStatus::Ready) << error;
        ASSERT_FALSE(view.empty());
        EXPECT_TRUE(error.empty());
        EXPECT_EQ(cache->Acquire(1, view, error), PageStatus::Unavailable);
        EXPECT_TRUE(view.empty());
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(cache->GetResidency(0), Residency::Resident);
        EXPECT_EQ(cache->GetResidency(1), Residency::Missing);
        EXPECT_EQ(cache->GetResidentPageCount(), 1u);
        EXPECT_EQ(cache->GetResidentPayloadBytes(), archive.GetPages()[0].byteCount);
        std::vector<Triangle> decoded(1);
        EXPECT_EQ(archive.ReadPageChecked(1, decoded, error), PageStatus::Unavailable);
        EXPECT_TRUE(decoded.empty());
        EXPECT_FALSE(error.empty());
        decoded.resize(1);
        EXPECT_FALSE(archive.ReadPage(1, decoded, error));
        EXPECT_TRUE(decoded.empty());
        EXPECT_FALSE(error.empty());
    }
    ASSERT_TRUE(WriteGeometryFixture(path, bytes));
    ASSERT_EQ(cache->Acquire(1, view, error), PageStatus::Ready) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(view.size(), archive.GetPages()[1].triangleCount);
    EXPECT_EQ(cache->GetResidency(0), Residency::Missing);
    EXPECT_EQ(cache->GetResidency(1), Residency::Resident);
    EXPECT_EQ(cache->GetResidentPayloadBytes(), archive.GetPages()[1].byteCount);
}

TEST_F(VirtualGeometryPageValidation, QuarantineIsLocalToOneOpenAndDoesNotEvictGoodData)
{
    auto damaged = bytes;
    damaged.at(static_cast<size_t>(archive.GetPages()[0].fileOffset)) ^= 1u;
    ASSERT_TRUE(WriteGeometryFixture(path, damaged));
    auto cache = PageCache::Open(path, source, pin, 1, error);
    ASSERT_TRUE(cache) << error;
    EXPECT_EQ(cache->GetResidency(0), Residency::Missing);
    std::span<const Triangle> view;
    ASSERT_EQ(cache->Acquire(1, view, error), PageStatus::Ready) << error;
    ASSERT_FALSE(view.empty());
    EXPECT_EQ(cache->Acquire(0, view, error), PageStatus::Corrupt);
    EXPECT_TRUE(view.empty());
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(cache->GetResidency(0), Residency::Quarantined);
    EXPECT_EQ(cache->GetResidency(1), Residency::Resident);
    EXPECT_EQ(cache->GetResidentPageCount(), 1u);
    EXPECT_EQ(cache->GetResidentPayloadBytes(), archive.GetPages()[1].byteCount);
    std::vector<Triangle> decoded(1);
    EXPECT_EQ(archive.ReadPageChecked(0, decoded, error), PageStatus::Corrupt);
    EXPECT_TRUE(decoded.empty());
    EXPECT_FALSE(error.empty());

    ASSERT_TRUE(WriteGeometryFixture(path, bytes));
    ASSERT_EQ(archive.ReadPageChecked(0, decoded, error), PageStatus::Ready) << error;
    EXPECT_TRUE(error.empty());
    ASSERT_EQ(cache->Acquire(1, view, error), PageStatus::Ready) << error;
    EXPECT_EQ(cache->Acquire(0, view, error), PageStatus::Corrupt);
    EXPECT_TRUE(view.empty());
    EXPECT_FALSE(error.empty());
    auto reopened = PageCache::Open(path, source, pin, 1, error);
    ASSERT_TRUE(reopened) << error;
    EXPECT_EQ(reopened->GetResidentPageCount(), 0u);
    EXPECT_EQ(reopened->GetResidentPayloadBytes(), 0u);
    EXPECT_EQ(reopened->GetResidency(1), Residency::Missing);
    EXPECT_EQ(reopened->GetResidency(0), Residency::Missing);
    ASSERT_EQ(reopened->Acquire(0, view, error), PageStatus::Ready) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(view.size(), decoded.size());
    EXPECT_EQ(cache->GetResidency(0), Residency::Quarantined);
    EXPECT_EQ(cache->GetResidency(1), Residency::Resident);
}

TEST_F(VirtualGeometryPageValidation, CheckedReadsQuarantineMalformedPayloadWithMatchingDigest)
{
    const auto& page = archive.GetPages().front();
    const auto offset = static_cast<size_t>(page.fileOffset);
    auto damaged = bytes;
    StorePageWord(damaged, offset+4, page.vertexCount);
    const auto digest = RVX::Hash::ComputeSHA256(damaged.data()+offset, page.byteCount);
    std::copy(digest.begin(), digest.end(), damaged.begin()+Format::RVX_HEADER_BYTES+48);
    const auto newPin = RefreshDirectoryHash(damaged, static_cast<size_t>(archive.GetDirectorySize()));
    ASSERT_TRUE(WriteGeometryFixture(path, damaged));
    auto cache = PageCache::Open(path, source, newPin, 1, error);
    ASSERT_TRUE(cache) << error;
    std::vector<Triangle> decoded(1);
    EXPECT_EQ(cache->GetArchive().ReadPageChecked(0, decoded, error), PageStatus::Corrupt);
    EXPECT_TRUE(decoded.empty());
    EXPECT_FALSE(error.empty());
    std::span<const Triangle> view;
    EXPECT_EQ(cache->Acquire(0, view, error), PageStatus::Corrupt);
    EXPECT_TRUE(view.empty());
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(cache->GetResidency(0), Residency::Quarantined);
    EXPECT_EQ(cache->GetResidentPayloadBytes(), 0u);
    EXPECT_EQ(cache->GetResidentPageCount(), 0u);
    ASSERT_EQ(cache->Acquire(1, view, error), PageStatus::Ready) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_FALSE(view.empty());
}

namespace RVX::Resource
{
    class VirtualGeometryPageStreamTestAccess final
    {
    public:
        struct Gate
        {
            std::promise<bool> entered;
            std::promise<void> resume;
            std::atomic_bool used{false};
        };

        // Pause after the actual read but before the worker can surrender
        // its reservation. A second worker may complete a newer request.
        static std::shared_ptr<Gate> PauseFirstRead(VirtualGeometryPageStream& stream)
        {
            auto gate = std::make_shared<Gate>();
            stream.m_read = [gate](const VirtualGeometryPageArchive& archive, uint32 index,
                                   std::vector<VirtualGeometryPageTriangle>& decoded, std::string& error)
            {
                const auto status = archive.ReadPageChecked(index, decoded, error);
                if (!gate->used.exchange(true))
                {
                    gate->entered.set_value(JobSystem::Get().IsCurrentThreadWorker());
                    if (gate->resume.get_future().wait_for(std::chrono::seconds(10)) != std::future_status::ready)
                        throw std::runtime_error("Timed out waiting for page stream test owner");
                }
                return status;
            };
            return gate;
        }

        static void ThrowDuringRead(VirtualGeometryPageStream& stream)
        {
            stream.m_read = [](const auto&, uint32, auto&, auto&) -> VirtualGeometryPageReadStatus
            {
                throw std::runtime_error("Injected page read failure");
            };
        }

        static void RestoreReader(VirtualGeometryPageStream& stream)
        {
            stream.m_read = &VirtualGeometryPageArchive::ReadPageChecked;
        }
    };
}

namespace
{
    using PageStream = RVX::Resource::VirtualGeometryPageStream;
    using StreamAccess = RVX::Resource::VirtualGeometryPageStreamTestAccess;
    using StreamResult = RVX::Resource::VirtualGeometryPageResult;
    using StreamStatus = RVX::Resource::VirtualGeometryPageStatus;

    // Both pool workers depend on an owner signal. The timeout is a safety
    // fuse for a broken Stop, not the means by which the test orders the jobs.
    class SaturatedPageWorkers
    {
    public:
        bool OccupyBoth()
        {
            auto signal = m_release.get_future().share();
            for (auto& job : m_blockers)
            {
                std::promise<void> entered;
                auto ready = entered.get_future();
                job = RVX::JobSystem::Get().SubmitWithResult(
                    [started = std::move(entered), signal]() mutable
                    {
                        started.set_value();
                        return signal.wait_for(std::chrono::seconds(5));
                    });
                if (ready.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
                    return false;
            }
            return true;
        }

        ~SaturatedPageWorkers()
        {
            m_release.set_value();
            for (auto& job : m_blockers)
            {
                if (job.valid())
                    EXPECT_EQ(job.get(), std::future_status::ready);
            }
        }

    private:
        std::promise<void> m_release;
        std::array<std::future<std::future_status>, 2> m_blockers;
    };

    class VirtualGeometryPageStreamValidation : public testing::Test
    {
    protected:
        void SetUp() override
        {
            ASSERT_FALSE(RVX::JobSystem::Get().IsInitialized());
            RVX::JobSystem::Get().Initialize(2);
            ownsPool = true;
            const auto mesh = MakePageMesh(4097);
            source = RVX::Hash::ComputeSHA256(mesh.data(), mesh.size());
            ASSERT_TRUE(RVX::Tools::BuildVirtualGeometryPages(mesh, 128, bytes, pin, error)) << error;
            ASSERT_TRUE(WriteGeometryFixture(path, bytes));
            ASSERT_TRUE(Archive::Open(path, source, pin, archive, error)) << error;
            ASSERT_EQ(archive.GetPages().size(), 3u);
            ASSERT_EQ(archive.GetPages()[0].triangleCount, 4096u);
            ASSERT_EQ(archive.GetPages()[1].triangleCount, 1u);
            ASSERT_EQ(archive.GetPages()[2].triangleCount, 1u);
        }

        void TearDown() override
        {
            if (ownsPool)
                RVX::JobSystem::Get().Shutdown();
        }

        static StreamResult Next(PageStream& stream)
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            StreamResult result;
            while (std::chrono::steady_clock::now() < deadline)
            {
                if (stream.Poll(result))
                    return result;
                std::this_thread::yield();
            }
            ADD_FAILURE() << "Page stream did not return a completion";
            return {};
        }

        static StreamResult Read(PageStream& stream, RVX::uint32 page)
        {
            auto request = stream.Request(page);
            if (request.status != StreamStatus::Pending)
                return request;
            auto result = Next(stream);
            EXPECT_EQ(result.ticket, request.ticket);
            return result;
        }

        static bool Entered(const std::shared_ptr<StreamAccess::Gate>& gate)
        {
            auto entered = gate->entered.get_future();
            return entered.wait_for(std::chrono::seconds(5)) == std::future_status::ready && entered.get();
        }

        bool ownsPool = false;
        TemporaryDirectory directory;
        fs::path path = directory.Get() / "stream.rvpages";
        Archive archive;
        Digest source{};
        Digest pin{};
        Bytes bytes;
        std::string error;
        std::shared_ptr<RVX::RenderWorkBudget> budget = std::make_shared<RVX::RenderWorkBudget>();
    };
}

TEST_F(VirtualGeometryPageStreamValidation, RequiresBudgetBoundsAndWorkersWithoutInlineFallback)
{
    EXPECT_FALSE(PageStream(nullptr, 1, 1).Open(path, source, pin, error));
    EXPECT_FALSE(PageStream(budget, 0, 1).Open(path, source, pin, error));
    EXPECT_FALSE(PageStream(budget, 1, 0).Open(path, source, pin, error));
    PageStream stream(budget, 2, 1);
    EXPECT_EQ(stream.Request(0).status, StreamStatus::Closed);
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    EXPECT_EQ(stream.Request(3).status, StreamStatus::InvalidPage);
    RVX::JobSystem::Get().Shutdown();
    ownsPool = false;
    EXPECT_EQ(stream.Request(0).status, StreamStatus::NoWorkers);
    EXPECT_EQ(stream.GetStats().submitted, 0u);
    EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
}

TEST_F(VirtualGeometryPageStreamValidation, ReconstructsCookedSourceAcrossConcurrentPageReads)
{
    PageStream stream(budget, 3, 3);
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    for (RVX::uint32 page : {2u, 0u, 1u})
        ASSERT_EQ(stream.Request(page).status, StreamStatus::Pending);
    std::set<RVX::uint32> seen;
    for (int i = 0; i < 3; ++i)
    {
        auto result = Next(stream);
        ASSERT_EQ(result.status, StreamStatus::Ready);
        ASSERT_TRUE(result.payload);
        ASSERT_TRUE(stream.IsCurrent(result.ticket));
        std::vector<Triangle> expected;
        ASSERT_TRUE(archive.ReadPage(result.ticket.pageIndex, expected, error)) << error;
        const auto& actual = result.payload->GetTriangles();
        ASSERT_EQ(actual.size(), expected.size());
        for (size_t j = 0; j < expected.size(); ++j)
        {
            EXPECT_EQ(actual[j].sourceTriangle, expected[j].sourceTriangle);
            EXPECT_EQ(actual[j].indices, expected[j].indices);
            EXPECT_TRUE(seen.insert(actual[j].sourceTriangle).second);
        }
    }
    ASSERT_EQ(seen.size(), 4098u);
    EXPECT_EQ(*seen.begin(), 0u);
    EXPECT_EQ(*seen.rbegin(), 4097u);
    EXPECT_EQ(stream.GetStats().published, 3u);
    EXPECT_EQ(budget->GetSnapshot().used.decoded, 4098u * sizeof(Triangle));
    EXPECT_EQ(budget->GetSnapshot().used.io, 0u);
}

TEST_F(VirtualGeometryPageStreamValidation, BoundsReadAndDecodeScratchBeforeSubmission)
{
    PageStream stream(budget, 1, 2);
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    budget->SetLimits({.io = 65535, .decoded = 81920});
    EXPECT_EQ(stream.Request(0).status, StreamStatus::TooLarge);
    budget->SetLimits({.io = 65536, .decoded = 81919});
    EXPECT_EQ(stream.Request(0).status, StreamStatus::TooLarge);
    EXPECT_EQ(stream.GetStats().submitted, 0u);
    budget->SetLimits({.io = 65536, .decoded = 81920});
    const auto gate = StreamAccess::PauseFirstRead(stream);
    const auto pending = stream.Request(0);
    ASSERT_EQ(pending.status, StreamStatus::Pending);
    ASSERT_TRUE(Entered(gate));
    const auto peak = budget->GetSnapshot();
    EXPECT_EQ(peak.used.io, 65536u);
    EXPECT_EQ(peak.used.decoded, 81920u);
    EXPECT_EQ(peak.activeLeases, 1u);
    EXPECT_EQ(stream.Request(1).status, StreamStatus::Busy);
    EXPECT_EQ(stream.Request(0).ticket, pending.ticket);
    EXPECT_EQ(stream.GetStats().coalesced, 1u);
    StreamResult unchanged = pending;
    EXPECT_FALSE(stream.Poll(unchanged));
    EXPECT_EQ(unchanged.ticket, pending.ticket);
    gate->resume.set_value();
    auto page = Next(stream);
    ASSERT_EQ(page.status, StreamStatus::Ready);
    EXPECT_EQ(budget->GetSnapshot().used.io, 0u);
    EXPECT_EQ(budget->GetSnapshot().used.decoded, 65536u);
    budget->SetLimits({.decoded = 65536});
    EXPECT_EQ(stream.Request(1).status, StreamStatus::Busy);
    EXPECT_EQ(stream.Request(0).payload, page.payload);
    EXPECT_TRUE(stream.EvictLeastRecentlyUsed());
    EXPECT_FALSE(stream.EvictLeastRecentlyUsed());
    EXPECT_EQ(stream.Request(1).status, StreamStatus::Busy);
    page = {};
    EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
    EXPECT_EQ(Read(stream, 1).status, StreamStatus::Ready);
}

TEST_F(VirtualGeometryPageStreamValidation, CancelledSharedRequestCannotOverwriteItsReplacement)
{
    PageStream stream(budget, 1, 2);
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    const auto gate = StreamAccess::PauseFirstRead(stream);
    const auto prior = stream.Request(0);
    ASSERT_TRUE(Entered(gate));
    const auto duplicate = stream.Request(0);
    ASSERT_EQ(duplicate.ticket, prior.ticket);
    EXPECT_TRUE(stream.Cancel(duplicate.ticket));
    EXPECT_FALSE(stream.Cancel(prior.ticket));
    EXPECT_FALSE(stream.IsCurrent(prior.ticket));
    EXPECT_EQ(budget->GetSnapshot().used.io, 65536u);
    const auto next = stream.Request(0);
    ASSERT_EQ(next.status, StreamStatus::Pending);
    EXPECT_NE(next.ticket, prior.ticket);
    EXPECT_EQ(stream.Request(2).status, StreamStatus::Busy);
    const auto ready = Next(stream);
    ASSERT_EQ(ready.status, StreamStatus::Ready);
    ASSERT_EQ(ready.ticket, next.ticket);
    gate->resume.set_value();
    const auto cancelled = Next(stream);
    EXPECT_EQ(cancelled.status, StreamStatus::Cancelled);
    EXPECT_EQ(cancelled.ticket, prior.ticket);
    EXPECT_FALSE(cancelled.payload);
    EXPECT_EQ(stream.Request(0).payload, ready.payload);
    EXPECT_EQ(stream.GetStats().cancelled, 1u);
    EXPECT_EQ(stream.GetStats().published, 1u);
    EXPECT_EQ(budget->GetSnapshot().activeLeases, 1u);
}

TEST_F(VirtualGeometryPageStreamValidation, ReopenDropsLateCorruptionAndFailedOpenPreservesSession)
{
    PageStream stream(budget, 1, 2);
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    const auto archiveBefore = stream.GetArchive();
    auto damaged = bytes;
    damaged.at(static_cast<size_t>(archive.GetPages()[0].fileOffset)) ^= 1;
    ASSERT_TRUE(WriteGeometryFixture(path, damaged));
    const auto gate = StreamAccess::PauseFirstRead(stream);
    const auto old = stream.Request(0);
    ASSERT_TRUE(Entered(gate));
    ASSERT_TRUE(WriteGeometryFixture(path, bytes));
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    ASSERT_NE(stream.GetArchive(), archiveBefore);
    EXPECT_EQ(archiveBefore->GetPages().size(), 3u);
    const auto newer = Read(stream, 0);
    ASSERT_EQ(newer.status, StreamStatus::Ready);
    EXPECT_NE(newer.ticket.generation, old.ticket.generation);
    gate->resume.set_value();
    const auto stale = Next(stream);
    EXPECT_EQ(stale.status, StreamStatus::Stale);
    EXPECT_FALSE(stale.payload);
    EXPECT_EQ(stream.GetStats().corrupt, 0u);
    EXPECT_EQ(stream.GetStats().stale, 1u);
    auto wrong = pin;
    wrong.front() ^= 1u;
    EXPECT_FALSE(stream.Open(path, source, wrong, error));
    EXPECT_EQ(stream.Request(0).payload, newer.payload);
    EXPECT_TRUE(stream.IsCurrent(newer.ticket));
    EXPECT_FALSE(stream.Cancel(old.ticket));
}

TEST_F(VirtualGeometryPageStreamValidation, InvalidatedBudgetCannotRepublishOrReleaseNewLeases)
{
    PageStream stream(budget, 2, 2);
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    auto held = Read(stream, 1);
    ASSERT_TRUE(held.payload);
    const auto gate = StreamAccess::PauseFirstRead(stream);
    const auto old = stream.Request(0);
    ASSERT_TRUE(Entered(gate));
    budget->Invalidate();
    EXPECT_EQ(stream.Request(1).status, StreamStatus::Stale);
    EXPECT_FALSE(stream.IsCurrent(held.ticket));
    EXPECT_EQ(held.payload->GetTriangles().size(), 1u);
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    ASSERT_EQ(Read(stream, 2).status, StreamStatus::Ready);
    held = {};
    gate->resume.set_value();
    const auto late = Next(stream);
    EXPECT_EQ(late.ticket, old.ticket);
    EXPECT_EQ(late.status, StreamStatus::Stale);
    EXPECT_FALSE(late.payload);
    EXPECT_EQ(budget->GetSnapshot().used.decoded, sizeof(Triangle));
    EXPECT_EQ(budget->GetSnapshot().activeLeases, 1u);
}

TEST_F(VirtualGeometryPageStreamValidation, UnavailableAndExceptionsRetryButCorruptionIsQuarantined)
{
    PageStream stream(budget, 1, 1);
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    const auto good = Read(stream, 1);
    ASSERT_TRUE(good.payload);
    fs::resize_file(path, bytes.size() - 1);
    EXPECT_EQ(Read(stream, 0).status, StreamStatus::Unavailable);
    ASSERT_TRUE(WriteGeometryFixture(path, bytes));
    StreamAccess::ThrowDuringRead(stream);
    EXPECT_EQ(Read(stream, 0).status, StreamStatus::Unavailable);
    EXPECT_EQ(stream.Request(1).payload, good.payload);
    EXPECT_EQ(budget->GetSnapshot().activeLeases, 1u);
    StreamAccess::RestoreReader(stream);
    auto damaged = bytes;
    damaged.at(static_cast<size_t>(archive.GetPages()[0].fileOffset)) ^= 1;
    ASSERT_TRUE(WriteGeometryFixture(path, damaged));
    EXPECT_EQ(Read(stream, 0).status, StreamStatus::Corrupt);
    ASSERT_TRUE(WriteGeometryFixture(path, bytes));
    EXPECT_EQ(stream.Request(0).status, StreamStatus::Corrupt);
    EXPECT_EQ(stream.Request(1).payload, good.payload);
    EXPECT_EQ(stream.GetStats().submitted, 4u);
    EXPECT_EQ(stream.GetStats().evicted, 0u);
    EXPECT_EQ(stream.GetStats().unavailable, 2u);
    EXPECT_EQ(stream.GetStats().corrupt, 1u);
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    EXPECT_EQ(Read(stream, 0).status, StreamStatus::Ready);
}

TEST_F(VirtualGeometryPageStreamValidation, LruHitAndExternalOwnershipSurviveEvictionAndShutdown)
{
    PageStream stream(budget, 2, 2);
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    auto held = Read(stream, 0);
    ASSERT_TRUE(held.payload);
    const auto prior = Read(stream, 1).ticket;
    EXPECT_EQ(stream.Request(0).payload, held.payload);
    ASSERT_EQ(Read(stream, 2).status, StreamStatus::Ready);
    EXPECT_FALSE(stream.IsCurrent(prior));
    EXPECT_TRUE(stream.IsCurrent(held.ticket));
    ASSERT_EQ(Read(stream, 1).status, StreamStatus::Ready);
    EXPECT_FALSE(stream.IsCurrent(held.ticket));
    EXPECT_EQ(stream.GetStats().evicted, 2u);
    EXPECT_EQ(stream.GetStats().submitted, 4u);
    EXPECT_EQ(stream.GetStats().residentPages, 2u);
    EXPECT_EQ(budget->GetSnapshot().activeLeases, 3u);
    stream.Close();
    EXPECT_EQ(stream.GetStats().residentPages, 0u);
    EXPECT_EQ(budget->GetSnapshot().used.decoded, 65536u);
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    ASSERT_EQ(stream.Request(0).status, StreamStatus::Pending);
    stream.Stop();
    stream.Stop();
    EXPECT_EQ(stream.GetStats().inFlight, 0u);
    EXPECT_EQ(stream.Request(0).status, StreamStatus::Closed);
    EXPECT_FALSE(stream.Open(path, source, pin, error));
    EXPECT_EQ(held.payload->GetTriangles().size(), 4096u);
    EXPECT_EQ(budget->GetSnapshot().activeLeases, 1u);
    held = {};
    EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
}

TEST_F(VirtualGeometryPageStreamValidation, StopDoesNotDrainUnrelatedPoolWork)
{
    PageStream stream(budget, 1, 1);
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    std::promise<void> release;
    auto other = RVX::JobSystem::Get().SubmitWithResult([signal = release.get_future()]() mutable
    {
        return signal.wait_for(std::chrono::seconds(5));
    });
    EXPECT_EQ(stream.Request(0).status, StreamStatus::Pending);
    stream.Stop();
    release.set_value();
    EXPECT_EQ(other.get(), std::future_status::ready);
    EXPECT_TRUE(RVX::JobSystem::Get().IsInitialized());
    EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
}

TEST_F(VirtualGeometryPageStreamValidation, StopReleasesUnclaimedInputsBeforeSharedWorkersCanRun)
{
    SaturatedPageWorkers blockers;
    ASSERT_TRUE(blockers.OccupyBoth());
    std::weak_ptr<const Archive> archived;
    std::weak_ptr<StreamAccess::Gate> reader;
    {
        PageStream stream(budget, 2, 2);
        ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
        archived = stream.GetArchive();
        reader = StreamAccess::PauseFirstRead(stream);
        ASSERT_EQ(stream.Request(0).status, StreamStatus::Pending);
        ASSERT_EQ(stream.Request(1).status, StreamStatus::Pending);
        ASSERT_EQ(budget->GetSnapshot().activeLeases, 2u);
        stream.Stop();
        EXPECT_EQ(stream.GetStats().inFlight, 0u);
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
        EXPECT_TRUE(archived.expired());
    }
    EXPECT_TRUE(reader.expired());
    // Only now may the skipped callbacks execute, after the stream died.
}

TEST_F(VirtualGeometryPageStreamValidation, CancelDropsQueuedLeaseButBoundsCallbacksUntilCollected)
{
    PageStream stream(budget, 2, 1);
    ASSERT_TRUE(stream.Open(path, source, pin, error)) << error;
    const auto gate = StreamAccess::PauseFirstRead(stream);
    StreamResult submission;
    {
        SaturatedPageWorkers blockers;
        ASSERT_TRUE(blockers.OccupyBoth());
        submission = stream.Request(0);
        ASSERT_EQ(submission.status, StreamStatus::Pending);
        ASSERT_EQ(budget->GetSnapshot().used.io, 65536u);
        EXPECT_TRUE(stream.Cancel(submission.ticket));
        EXPECT_FALSE(stream.Cancel(submission.ticket));
        EXPECT_FALSE(stream.IsCurrent(submission.ticket));
        EXPECT_EQ(budget->GetSnapshot().activeLeases, 0u);
        EXPECT_EQ(budget->GetSnapshot().used.decoded, 0u);
        for (int i = 0; i < 16; ++i)
        {
            StreamResult unused;
            EXPECT_FALSE(stream.Poll(unused));
            EXPECT_EQ(stream.Request(0).status, StreamStatus::Busy);
        }
        EXPECT_EQ(stream.GetStats().submitted, 1u);
        EXPECT_EQ(stream.GetStats().inFlight, 1u);
    }
    const auto cancelled = Next(stream);
    EXPECT_EQ(cancelled.ticket, submission.ticket);
    EXPECT_EQ(cancelled.status, StreamStatus::Cancelled);
    EXPECT_FALSE(cancelled.payload);
    EXPECT_FALSE(gate->used.load());
    EXPECT_EQ(stream.GetStats().cancelled, 1u);
    StreamAccess::RestoreReader(stream);
    EXPECT_EQ(Read(stream, 0).status, StreamStatus::Ready);
}

TEST(CookedModelProductValidation, VirtualPagesKeepSectionBoundariesAtExactPageCapacity)
{
    TemporaryDirectory folder;
    const auto path = folder.Get() / "multi.rvpages";
    std::string error;
    for (auto triangles : {4095u,4096u,4097u})
    {
        const auto mesh = MakePageMesh(triangles);
        const auto source = RVX::Hash::ComputeSHA256(mesh.data(), mesh.size());
        for (auto size : {64u,128u})
        {
            SCOPED_TRACE(triangles);
            Bytes bytes;
            Digest pin{};
            ASSERT_TRUE(RVX::Tools::BuildVirtualGeometryPages(mesh, size, bytes, pin, error)) << error;
            ASSERT_TRUE(WriteGeometryFixture(path, bytes));
            Archive archive;
            ASSERT_TRUE(Archive::Open(path, source, pin, archive, error)) << error;
            const auto pages = archive.GetPages();
            ASSERT_EQ(pages.size(), triangles > 4096 ? 3u : 2u);
            EXPECT_EQ(pages.front().triangleCount, (std::min)(4096u,triangles));
            EXPECT_EQ(pages.back().materialId, pages.front().materialId);
            EXPECT_EQ(pages.back().sectionIndex, 1u);
            EXPECT_EQ(pages.back().triangleCount, 1u);
            EXPECT_EQ(pages.back().sectionFirstTriangle, triangles);
            std::vector<Triangle> entries;
            std::set<RVX::uint32> all;
            for (size_t i = pages.size(); i-- > 0;)
            {
                ASSERT_TRUE(archive.ReadPage(static_cast<RVX::uint32>(i), entries, error)) << error;
                for (const auto& entry : entries)
                    EXPECT_TRUE(all.insert(entry.sourceTriangle).second);
            }
            EXPECT_EQ(all.size(), triangles + 1);
            if (pages.size() == 3)
            {
                auto damaged = bytes;
                StorePageWord(damaged, Format::RVX_HEADER_BYTES + Format::RVX_PAGE_RECORD_BYTES + 20, 4u);
                const auto fresh = RefreshDirectoryHash(damaged, static_cast<size_t>(archive.GetDirectorySize()));
                ASSERT_TRUE(WriteGeometryFixture(path, damaged));
                EXPECT_FALSE(Archive::Open(path, source, fresh, archive, error));
            }
        }
    }
}

TEST(CookedModelProductValidation, ReaderChecksBaseAndLodPositionsAndIndexShapeBeforeCook)
{
    std::vector<RVX::Resource::CookedMeshRecord> meshes;
    std::string error;
    ASSERT_TRUE(RVX::Resource::CookedMeshArtifactReader::ReadBytes(MakePageMesh(1), meshes, error)) << error;
    ASSERT_EQ(meshes.size(), 1u);
    ASSERT_EQ(meshes.front().lodMeshes.size(), 2u);
    for (const auto& bytes : {MakePageMesh(1,2), MakePageMesh(1,3,2), MakePageMesh(1,3,3,true),
                              MakePageMesh(1,3,3,false,0), MakePageMesh(1,3,3,false,1)})
    {
        EXPECT_FALSE(RVX::Resource::CookedMeshArtifactReader::ReadBytes(bytes, meshes, error));
        EXPECT_TRUE(meshes.empty());
        EXPECT_FALSE(error.empty());
        Bytes result;
        Digest pin{};
        EXPECT_FALSE(RVX::Tools::BuildVirtualGeometryPages(bytes, 128, result, pin, error));
        EXPECT_TRUE(result.empty());
        EXPECT_EQ(pin, Digest{});
    }
}

TEST(CookedModelProductValidation, RejectsImpossibleMeshRecordCount)
{
    const std::string data = "RVX_MESH_PREBAKE_V1\nmeshCount=4294967295\nRVX_MESH_0_BEGIN\n";
    std::vector<RVX::Resource::CookedMeshRecord> meshes;
    std::string error;
    EXPECT_FALSE(RVX::Resource::CookedMeshArtifactReader::ReadBytes(
        std::vector<RVX::uint8>(data.begin(), data.end()), meshes, error));
    EXPECT_TRUE(meshes.empty());
    EXPECT_NE(error.find("count exceeds"), std::string::npos);
}

TEST(CookedModelProductValidation, CookedMeshSourcesTrackExactFilesAndRecordOrder)
{
    using namespace RVX;
    TemporaryDirectory temporary;
    const fs::path output = temporary.Get() / "PBRMaterialTextureCube.rva";
    Tools::ModelImporter importer;
    const auto cook = importer.Import(
        fs::path(RVX_SOURCE_DIR) / "Tests/Fixtures/Samples/PBRMaterialTextureCube.gltf", output);
    ASSERT_TRUE(cook.success) << cook.error;

    Bytes modelBytes = ReadBytes(output);
    Resource::CookedModelArtifact model;
    std::string error;
    ASSERT_TRUE(Resource::DeserializeCookedModelArtifact(modelBytes, model, error)) << error;
    const fs::path meshPath = output.parent_path() / model.meshArtifactPath;
    Bytes meshBytes = ReadBytes(meshPath);
    ASSERT_FALSE(meshBytes.empty());
    const auto digest = [](const Bytes& data) { return Hash::ComputeSHA256(data.data(), data.size()); };
    const Digest originalModel = digest(modelBytes);
    const Digest originalMesh = digest(meshBytes);

    Resource::CookedModelLoader loader;
    const auto verify = [](const Resource::ModelHandle& loaded, const Digest& root, const Digest& package)
    {
        ASSERT_TRUE(loaded);
        ASSERT_EQ(loaded->GetMeshCount(), 5u);
        for (size_t i = 0; i < loaded->GetMeshCount(); ++i)
        {
            const auto mesh = loaded->GetMesh(i);
            ASSERT_TRUE(mesh);
            const auto source = mesh->GetCookedSourceIdentity();
            ASSERT_TRUE(source);
            EXPECT_EQ(source->modelDigest, root);
            EXPECT_EQ(source->meshDigest, package);
            EXPECT_EQ(source->meshIndex, i);
        }
    };
    const auto first = PrepareCookedModel(loader, output);
    ASSERT_NO_FATAL_FAILURE(verify(first, originalModel, originalMesh));

    // Change only the first mesh's metadata, preserving every geometry stream.
    // The entire package digest must change for all five records at this path.
    constexpr std::string_view field = "mesh.0.name=";
    const auto name = std::search(meshBytes.begin(), meshBytes.end(), field.begin(), field.end());
    ASSERT_NE(name, meshBytes.end());
    meshBytes.insert(name + static_cast<std::ptrdiff_t>(field.size()), static_cast<uint8>('X'));
    ASSERT_TRUE(WriteGeometryFixture(meshPath, meshBytes));
    const Digest changedMesh = digest(ReadBytes(meshPath));
    ASSERT_NE(originalMesh, changedMesh);
    const auto second = PrepareCookedModel(loader, output);
    ASSERT_NO_FATAL_FAILURE(verify(second, originalModel, changedMesh));

    // Then change just the root artifact at the same path, with a valid checksum.
    model.logicalAssetId = "Models/Renamed.gltf";
    ASSERT_TRUE(Resource::SerializeCookedModelArtifact(model, modelBytes, error)) << error;
    ASSERT_TRUE(WriteGeometryFixture(output, modelBytes));
    const Digest changedModel = digest(ReadBytes(output));
    ASSERT_NE(originalModel, changedModel);
    const auto third = PrepareCookedModel(loader, output);
    ASSERT_NO_FATAL_FAILURE(verify(third, changedModel, changedMesh));
    ASSERT_NO_FATAL_FAILURE(verify(first, originalModel, originalMesh));
    ASSERT_NO_FATAL_FAILURE(verify(second, originalModel, changedMesh));

    // Even assigning the same objects again invalidates the original binding.
    const auto a = third->GetMesh(0);
    const auto b = third->GetMesh(1);
    a->SetMesh(a->GetMesh());
    b->SetLODMeshes(b->GetLODMeshes());
    EXPECT_FALSE(a->GetCookedSourceIdentity());
    EXPECT_FALSE(b->GetCookedSourceIdentity());
    EXPECT_TRUE(third->GetMesh(2)->GetCookedSourceIdentity());

    meshBytes.front() ^= 1u;
    ASSERT_TRUE(WriteGeometryFixture(meshPath, meshBytes));
    Resource::PreparedResourceBundle rejected;
    Resource::ResourceLoadError failure;
    EXPECT_FALSE(PrepareCookedModelBundle(loader, output, rejected, &failure));
    EXPECT_FALSE(rejected.IsValid());
    EXPECT_TRUE(rejected.GetEntries().empty());
    EXPECT_FALSE(failure.message.empty());
    ASSERT_NO_FATAL_FAILURE(verify(first, originalModel, originalMesh));
}

TEST(CookedModelProductValidation, RootEvictionOnlyRebindsMatchingCookedMeshSources)
{
    using namespace RVX::Resource;
    TemporaryDirectory temporary;
    const auto output = temporary.Get() / "model.rva";
    RVX::Tools::ModelImporter importer;
    const auto cook = importer.Import(
        fs::path(RVX_SOURCE_DIR) / "Tests/Fixtures/Samples/PBRMaterialTextureCube.gltf", output);
    ASSERT_TRUE(cook.success) << cook.error;
    const Bytes rootBytes = ReadBytes(output);
    CookedModelArtifact artifact;
    std::string error;
    ASSERT_TRUE(DeserializeCookedModelArtifact(rootBytes, artifact, error)) << error;
    const auto meshPath = output.parent_path() / artifact.meshArtifactPath;
    const Bytes meshBytes = ReadBytes(meshPath);

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::CookedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireCookedArtifacts = true;
    config.runtimePolicy.cookedRoot = temporary.Get().string();
    LogGuard logGuard;
    ResourceManagerGuard guard(config, CreateRuntimeResourceManagerDependencies());
    auto& manager = guard.Get();
    ASSERT_TRUE(manager.IsInitialized());
    const auto load = [&]()
    {
        auto request = manager.RequestAsync<ModelResource>("cooked://model.rva");
        manager.ProcessCompletedLoads();
        return request;
    };
    auto first = load();
    ASSERT_TRUE(first);
    const auto key = first.GetSnapshot().assetKey;
    const auto root = first.TryGet();
    ASSERT_TRUE(root) << first.GetSnapshot().error.message;
    ASSERT_EQ(root->GetMeshCount(), 5u);
    const auto meshes = root->GetMeshes();
    for (const auto& mesh : meshes)
    {
        ASSERT_TRUE(mesh);
        ASSERT_TRUE(mesh->GetCookedSourceIdentity());
    }
    EXPECT_NE(meshes.front()->GetCookedSourceIdentity(), meshes.back()->GetCookedSourceIdentity());
    const auto verifyEvicted = [&]()
    {
        EXPECT_FALSE(manager.GetCache().Contains(root.GetId()));
        EXPECT_FALSE(manager.IsLoaded(key));
        EXPECT_EQ(manager.FindPublishedAssetKey(root.GetId()), key);
        for (const auto& mesh : meshes)
            EXPECT_EQ(manager.GetCache().Get(mesh.GetId()), mesh.Get());
    };
    const auto reloadSame = [&]()
    {
        auto request = load();
        ASSERT_TRUE(request);
        const auto current = request.TryGet();
        ASSERT_TRUE(current) << request.GetSnapshot().error.message;
        EXPECT_NE(current.Get(), root.Get());
        EXPECT_EQ(current.GetId(), root.GetId());
        ASSERT_EQ(current->GetMeshCount(), meshes.size());
        for (size_t i = 0; i < meshes.size(); ++i)
            EXPECT_EQ(current->GetMesh(i).Get(), meshes[i].Get());
        ASSERT_EQ(manager.Evict(key), AssetResidencyReleaseResult::Unloaded);
        verifyEvicted();
    };
    ASSERT_EQ(manager.Evict(key), AssetResidencyReleaseResult::Unloaded);
    verifyEvicted();
    ASSERT_NO_FATAL_FAILURE(reloadSame());

    const auto rejectConflict = [&]()
    {
        const auto cached = manager.GetCache().GetStats().totalResources;
        const auto registered = manager.GetRegistry()->GetCount();
        const auto metadata = manager.GetRegistry()->FindById(root.GetId());
        ASSERT_TRUE(metadata);
        auto rejected = load();
        ASSERT_TRUE(rejected);
        EXPECT_FALSE(rejected.TryGet());
        const auto snapshot = rejected.GetSnapshot();
        EXPECT_EQ(snapshot.assetKey, key);
        EXPECT_EQ(snapshot.state, ResourceLoadState::Failed);
        EXPECT_EQ(snapshot.error.code, ResourceLoadErrorCode::PublishFailure) << snapshot.error.message;
        EXPECT_NE(snapshot.error.message.find("cached cooked source identity"), std::string::npos);
        verifyEvicted();
        EXPECT_EQ(manager.GetCache().GetStats().totalResources, cached);
        EXPECT_EQ(manager.GetRegistry()->GetCount(), registered);
        const auto after = manager.GetRegistry()->FindById(root.GetId());
        ASSERT_TRUE(after);
        EXPECT_EQ(after->dependencies, metadata->dependencies);
    };

    // A valid mesh with two indices exchanged has the same path, id and root bytes.
    const auto geometry = meshes.front()->GetMesh();
    ASSERT_TRUE(geometry);
    const auto original = meshes.front()->GetCookedSourceIdentity();
    const auto indices = geometry->GetIndexData();
    ASSERT_GE(geometry->GetIndexCount(), 3u);
    const auto stride = indices.size() / geometry->GetIndexCount();
    ASSERT_TRUE(stride == 1u || stride == 2u || stride == 4u);
    constexpr std::string_view marker = "RVX_MESH_0_INDEX_DATA_BEGIN\n";
    Bytes changed = meshBytes;
    const auto start = std::search(changed.begin(), changed.end(), marker.begin(), marker.end());
    ASSERT_NE(start, changed.end());
    const size_t offset = static_cast<size_t>(start - changed.begin()) + marker.size();
    ASSERT_LE(offset + indices.size(), changed.size());
    ASSERT_TRUE(std::equal(indices.begin(), indices.end(), changed.data() + offset));
    for (size_t i = 0; i < stride; ++i)
        std::swap(changed[offset + i], changed[offset + stride + i]);
    ASSERT_NE(changed, meshBytes);
    ASSERT_TRUE(WriteGeometryFixture(meshPath, changed));
    ASSERT_NO_FATAL_FAILURE(rejectConflict());
    EXPECT_EQ(geometry->GetIndexData(), indices);
    EXPECT_EQ(meshes.front()->GetCookedSourceIdentity(), original);
    ASSERT_TRUE(WriteGeometryFixture(meshPath, meshBytes));
    ASSERT_NO_FATAL_FAILURE(reloadSame());

    // The root digest also participates even if the dependency bytes are unchanged.
    artifact.logicalAssetId = "Models/Renamed.gltf";
    Bytes otherRoot;
    ASSERT_TRUE(SerializeCookedModelArtifact(artifact, otherRoot, error)) << error;
    ASSERT_NE(otherRoot, rootBytes);
    ASSERT_TRUE(WriteGeometryFixture(output, otherRoot));
    ASSERT_NO_FATAL_FAILURE(rejectConflict());
    ASSERT_TRUE(WriteGeometryFixture(output, rootBytes));
    ASSERT_NO_FATAL_FAILURE(reloadSame());

    // Fail late in the list. An unmarked dependency cannot acquire a new
    // identity by rebinding, even if it still has the original geometry.
    const auto retained = meshes.back()->GetCookedSourceIdentity();
    meshes.back()->SetLODMeshes(meshes.back()->GetLODMeshes());
    ASSERT_FALSE(meshes.back()->GetCookedSourceIdentity());
    ASSERT_NO_FATAL_FAILURE(rejectConflict());
    EXPECT_TRUE(retained.has_value());
    EXPECT_FALSE(meshes.back()->GetCookedSourceIdentity());
    EXPECT_EQ(meshes.front()->GetCookedSourceIdentity(), original);
}

TEST(CookedModelProductValidation, StandaloneMeshesHaveNoModelSourceAndFailedReadsClearBothOutputs)
{
    using namespace RVX;
    Resource::MeshResource ordinary;
    EXPECT_FALSE(ordinary.GetCookedSourceIdentity());
    TemporaryDirectory temporary;
    const fs::path file = temporary.Get() / "standalone.rva";
    const Bytes valid = MakePageMesh(2);
    ASSERT_TRUE(WriteGeometryFixture(file, valid));

    Resource::MeshLoader loader;
    Resource::ResourceLoadPreparationContext context;
    context.requestedPath = context.resolvedPath = file.string();
    context.assetKey = Resource::MakeAssetKey(context.requestedPath, Resource::ResourceType::Mesh);
    context.resourceIdentityPath = context.assetKey.canonicalPath;
    context.rootResourceId = Resource::GenerateResourceId(context.resourceIdentityPath);
    Resource::PreparedResourceBundle bundle;
    Resource::ResourceLoadError failure;
    ASSERT_TRUE(loader.Prepare(context, bundle, failure)) << failure.message;
    const auto* single = dynamic_cast<const Resource::MeshResource*>(bundle.GetRoot().Get());
    ASSERT_NE(single, nullptr);
    EXPECT_EQ(single->GetLODCount(), 2u);
    EXPECT_FALSE(single->GetCookedSourceIdentity());

    std::vector<Resource::CookedMeshRecord> records;
    Digest digest{};
    std::string error;
    ASSERT_TRUE(Resource::CookedMeshArtifactReader::ReadFileWithDigest(
        file.string(), records, digest, error)) << error;
    ASSERT_EQ(records.size(), 1u);
    const Digest good = Hash::ComputeSHA256(valid.data(), valid.size());
    ASSERT_EQ(digest, good);
    ASSERT_TRUE(WriteGeometryFixture(file, MakePageMesh(2, 3, 2)));
    for (const auto& path : {file, temporary.Get() / "missing.rva"})
    {
        digest = good;
        records.resize(1);
        error.clear();
        EXPECT_FALSE(Resource::CookedMeshArtifactReader::ReadFileWithDigest(
            path.string(), records, digest, error));
        EXPECT_TRUE(records.empty());
        EXPECT_EQ(digest, Digest{});
        EXPECT_FALSE(error.empty());
    }
}

TEST(CookedModelProductValidation, DeterministicRoundTripLoadsWithoutSourceParsing)
{
    const fs::path source =
        fs::path(RVX_SOURCE_DIR) /
        "Tests/Fixtures/Samples/PBRMaterialTextureCube.gltf";
    ASSERT_TRUE(fs::is_regular_file(source));

    TemporaryDirectory temporary;
    const fs::path output = temporary.Get() / "PBRMaterialTextureCube.rva";
    RVX::Tools::ModelImporter importer;
    RVX::Tools::ImportResult first = importer.Import(source, output);
    ASSERT_TRUE(first.success) << first.error;
    ASSERT_GE(first.outputPaths.size(), 3u);
    const std::vector<RVX::uint8> firstBytes = ReadBytes(output);
    ASSERT_FALSE(firstBytes.empty());
    const std::string firstPrefix(
        reinterpret_cast<const char*>(firstBytes.data()),
        std::min<size_t>(firstBytes.size(), 64u));
    EXPECT_TRUE(firstPrefix.starts_with(
        RVX::Resource::RVX_MODEL_ARTIFACT_MAGIC));

    RVX::Tools::ImportResult second = importer.Import(source, output);
    ASSERT_TRUE(second.success) << second.error;
    EXPECT_EQ(ReadBytes(output), firstBytes);

    RVX::Resource::CookedModelArtifact artifact;
    std::string error;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(
        firstBytes, artifact, error)) << error;
    ASSERT_TRUE(artifact.rootNode);
    EXPECT_FALSE(artifact.animationArtifactPath.has_value());
    ASSERT_EQ(artifact.materialArtifacts.size(), 5u);
    std::set<std::string> textureDependencies;
    for (const RVX::Resource::CookedMaterialArtifactReference& reference :
         artifact.materialArtifacts)
    {
        const fs::path materialPath =
            output.parent_path() / reference.packageRelativePath;
        const std::vector<RVX::uint8> materialBytes = ReadBytes(materialPath);
        ASSERT_FALSE(materialBytes.empty()) << materialPath;
        EXPECT_EQ(
            RVX::Hash::ComputeSHA256(
                materialBytes.data(), materialBytes.size()),
            reference.expectedContentHash);
        RVX::Resource::CookedMaterialArtifact materialArtifact;
        ASSERT_TRUE(RVX::Resource::DeserializeCookedMaterialArtifact(
            materialBytes, materialArtifact, error)) << error;
        for (const RVX::Resource::CookedMaterialTextureBinding& binding :
             materialArtifact.textureBindings)
        {
            textureDependencies.insert(binding.artifactPath);
        }
    }
    EXPECT_EQ(textureDependencies.size(), 1u);

    RVX::Resource::GLTFImporter sourceImporter;
    const RVX::Resource::GLTFImportResult sourceResult =
        sourceImporter.Import(source.string());
    ASSERT_TRUE(sourceResult.success) << sourceResult.errorMessage;
    ASSERT_TRUE(sourceResult.model);
    ASSERT_TRUE(artifact.bounds.IsValid());
    EXPECT_EQ(artifact.bounds.GetMin(),
              sourceResult.model->GetBoundingBox().GetMin());
    EXPECT_EQ(artifact.bounds.GetMax(),
              sourceResult.model->GetBoundingBox().GetMax());

    const fs::path meshPath = output.parent_path() /
                              artifact.meshArtifactPath;
    std::vector<RVX::Resource::CookedMeshRecord> meshes;
    ASSERT_TRUE(RVX::Resource::CookedMeshArtifactReader::ReadFile(
        meshPath.string(), meshes, error)) << error;
    EXPECT_EQ(meshes.size(), 5u);
    for (const auto& mesh : meshes)
        ASSERT_FALSE(mesh.lodMeshes.empty());

    RVX::Resource::CookedModelLoader loader;
    RVX::Resource::ModelHandle model = PrepareCookedModel(loader, output);
    ASSERT_TRUE(model);
    EXPECT_EQ(model->GetMeshCount(), 5u);
    EXPECT_EQ(model->GetMaterialCount(), 5u);
    EXPECT_EQ(model->GetNodeCount(), 6u);
    EXPECT_FALSE(model->GetTextureStreamingSnapshot().HasStreamingTextures());
}

TEST(CookedModelProductValidation,
     VerifiedCookedRasterOrderSurvivesRelocationWithoutChangingAssetIds)
{
    using namespace RVX;
    using namespace RVX::Resource;
    TemporaryDirectory temporary;
    const auto original = temporary.Get() / "original";
    const auto relocated = temporary.Get() / "relocated";
    const auto output = original / "model.rva";
    Tools::ModelImporter importer;
    const auto cooked = importer.Import(
        fs::path(RVX_SOURCE_DIR) / "Tests/Fixtures/Samples/PBRMaterialTextureCube.gltf", output);
    ASSERT_TRUE(cooked.success) << cooked.error;
    fs::copy(original, relocated, fs::copy_options::recursive);
    const auto expected = MakeCookedArtifactIdentity(ReadBytes(output));
    ASSERT_TRUE(expected.IsValid());

    struct RasterOrders
    {
        std::vector<ResourceId> meshIds;
        std::vector<ResourceId> materialIds;
        std::vector<uint64> meshKeys;
        std::vector<uint64> materialKeys;
    };

    LogGuard logGuard;
    const auto capture = [&](const fs::path& root, bool enabled, bool verifyContent,
                             ResourceRuntimeMode mode, RasterOrders& orders)
    {
        ResourceManagerConfig config;
        config.asyncThreadCount = 0;
        config.runtimePolicy.mode = mode;
        config.runtimePolicy.allowSourceAssetReads = false;
        config.runtimePolicy.requireCookedArtifacts = true;
        config.runtimePolicy.cookedRoot = root.string();
        config.useCookedRasterOrder = enabled;
        ResourceManagerGuard guard(config, CreateRuntimeResourceManagerDependencies());
        auto& manager = guard.Get();
        ASSERT_TRUE(manager.IsInitialized());
        ModelHandle model;
        if (verifyContent)
        {
            ResourceLoadOptions options;
            options.expectedContentIdentity = expected;
            const auto request = manager.RequestAsync<ModelResource>("cooked://model.rva", options);
            ASSERT_TRUE(request);
            manager.ProcessCompletedLoads();
            model = request.TryGet();
            ASSERT_TRUE(model) << request.GetSnapshot().error.message;
            ASSERT_TRUE(model->GetContentVerificationReceipt().IsVerified());
        }
        else
        {
            model = manager.Load<ModelResource>("cooked://model.rva");
            ASSERT_TRUE(model);
            EXPECT_FALSE(model->GetContentVerificationReceipt().IsVerified());
        }
        ASSERT_EQ(model->GetMeshCount(), 5u);
        ASSERT_EQ(model->GetMaterialCount(), 5u);

        for (const auto& mesh : model->GetMeshes())
        {
            ASSERT_TRUE(mesh);
            const auto build = RenderUploadRequestBuilder::Build(*mesh, {1, 1}, 1, {});
            ASSERT_TRUE(build.request);
            const auto* payload = std::get_if<MeshUploadPayload>(&build.request->GetPayload());
            ASSERT_NE(payload, nullptr);
            EXPECT_EQ(build.request->GetAssetId(), AssetId{mesh.GetId()});
            EXPECT_EQ(payload->cookedRasterOrderKey, mesh->GetCookedRasterOrderKey());
            orders.meshIds.push_back(mesh.GetId());
            orders.meshKeys.push_back(payload->cookedRasterOrderKey);
        }
        const auto resolveTexture = [](AssetId asset, RenderResourceKind kind)
        {
            return asset.IsValid() && kind == RenderResourceKind::Texture
                ? RenderResourceHandle{2, 1} : RenderResourceHandle{};
        };
        for (const auto& material : model->GetMaterials())
        {
            ASSERT_TRUE(material);
            const auto build = RenderUploadRequestBuilder::Build(*material, {1, 1}, 1, resolveTexture);
            ASSERT_TRUE(build.request);
            const auto* payload = std::get_if<MaterialUploadPayload>(&build.request->GetPayload());
            ASSERT_NE(payload, nullptr);
            EXPECT_EQ(build.request->GetAssetId(), AssetId{material.GetId()});
            EXPECT_EQ(payload->cookedRasterOrderKey, material->GetCookedRasterOrderKey());
            orders.materialIds.push_back(material.GetId());
            orders.materialKeys.push_back(payload->cookedRasterOrderKey);
        }
    };

    RasterOrders source, moved, disabled, unverified, editor;
    capture(original, true, true, ResourceRuntimeMode::CookedRuntime, source);
    capture(relocated, true, true, ResourceRuntimeMode::CookedRuntime, moved);
    capture(original, false, true, ResourceRuntimeMode::CookedRuntime, disabled);
    capture(original, true, false, ResourceRuntimeMode::CookedRuntime, unverified);
    capture(original, true, true, ResourceRuntimeMode::Editor, editor);
    EXPECT_EQ(source.meshIds, disabled.meshIds);
    EXPECT_EQ(source.materialIds, disabled.materialIds);
    EXPECT_NE(source.meshIds, moved.meshIds);
    EXPECT_NE(source.materialIds, moved.materialIds);
    EXPECT_EQ(source.meshKeys, moved.meshKeys);
    EXPECT_EQ(source.materialKeys, moved.materialKeys);
    EXPECT_EQ(std::set<uint64>(source.meshKeys.begin(), source.meshKeys.end()).size(), 5u);
    EXPECT_EQ(std::count(source.meshKeys.begin(), source.meshKeys.end(), 0u), 0);
    EXPECT_EQ(std::count(source.materialKeys.begin(), source.materialKeys.end(), 0u), 0);
    for (const RasterOrders* stock : {&disabled, &unverified, &editor})
    {
        EXPECT_EQ(stock->meshKeys, std::vector<uint64>(5, 0));
        EXPECT_EQ(stock->materialKeys, std::vector<uint64>(5, 0));
    }
}

TEST(CookedModelProductValidation,
     VerifiedCookedOrderRejectsPreviouslyLoadedUnkeyedMaterial)
{
    using namespace RVX::Resource;
    TemporaryDirectory temporary;
    const auto output = temporary.Get() / "model.rva";
    RVX::Tools::ModelImporter importer;
    const auto cooked = importer.Import(
        fs::path(RVX_SOURCE_DIR) / "Tests/Fixtures/ModelViewer/R7Triangle.gltf", output);
    ASSERT_TRUE(cooked.success) << cooked.error;
    ResourceLoadOptions options;
    options.expectedContentIdentity = MakeCookedArtifactIdentity(ReadBytes(output));

    LogGuard logGuard;
    for (const bool enabled : {false, true})
    {
        SCOPED_TRACE(enabled);
        size_t lifecycleEvents = 0;
        ResourceManagerConfig config;
        config.asyncThreadCount = 0;
        config.runtimePolicy.mode = ResourceRuntimeMode::CookedRuntime;
        config.runtimePolicy.allowSourceAssetReads = false;
        config.runtimePolicy.requireCookedArtifacts = true;
        config.runtimePolicy.cookedRoot = temporary.Get().string();
        config.useCookedRasterOrder = enabled;
        ResourceManagerGuard guard(config, CreateRuntimeResourceManagerDependencies());
        auto& manager = guard.Get();
        ASSERT_TRUE(manager.IsInitialized());
        manager.SetLifecycleEventCallback([&lifecycleEvents](const ResourceLifecycleEvent&)
        {
            ++lifecycleEvents;
        });
        const auto legacy = manager.Load<ModelResource>("cooked://model.rva");
        ASSERT_TRUE(legacy);
        manager.ProcessCompletedLoads();
        ASSERT_EQ(legacy->GetMaterialCount(), 1u);
        const auto material = legacy->GetMaterial(0);
        ASSERT_TRUE(material);
        ASSERT_EQ(material->GetCookedRasterOrderKey(), 0u);
        const auto count = manager.GetCache().GetStats().totalResources;
        const auto registrations = manager.GetRegistry()->GetCount();
        const auto priorEvents = lifecycleEvents;

        const auto request = manager.RequestAsync<ModelResource>("cooked://model.rva", options);
        ASSERT_TRUE(request);
        manager.ProcessCompletedLoads();
        const auto status = request.GetSnapshot();
        if (enabled)
        {
            EXPECT_EQ(status.state, ResourceLoadState::Failed);
            EXPECT_EQ(status.error.code, ResourceLoadErrorCode::PublishFailure);
            EXPECT_NE(status.error.message.find("missing or different cooked raster order key"), std::string::npos);
            EXPECT_FALSE(request.TryGet());
            EXPECT_FALSE(manager.IsLoaded(status.assetKey));
            EXPECT_EQ(manager.GetCache().GetStats().totalResources, count);
            EXPECT_EQ(manager.GetRegistry()->GetCount(), registrations);
            EXPECT_EQ(lifecycleEvents, priorEvents);
        }
        else
        {
            const auto verified = request.TryGet();
            ASSERT_TRUE(verified) << status.error.message;
            EXPECT_TRUE(verified->GetContentVerificationReceipt().IsVerified());
            EXPECT_EQ(verified->GetMaterial(0).Get(), material.Get());
            EXPECT_NE(verified.GetId(), legacy.GetId());
        }

        EXPECT_EQ(manager.GetCache().Get(legacy.GetId()), legacy.Get());
        EXPECT_EQ(manager.GetCache().Get(material.GetId()), material.Get());
        EXPECT_EQ(legacy->GetMaterial(0).Get(), material.Get());
        EXPECT_EQ(material->GetCookedRasterOrderKey(), 0u);
    }
}

TEST(CookedModelProductValidation,
     VerifiedCookedOrderReusesOnlyMatchingCanonicalMaterial)
{
    using namespace RVX::Resource;
    TemporaryDirectory temporary;
    const auto output = temporary.Get() / "model.rva";
    RVX::Tools::ModelImporter importer;
    const auto cooked = importer.Import(
        fs::path(RVX_SOURCE_DIR) / "Tests/Fixtures/ModelViewer/R7Triangle.gltf", output);
    ASSERT_TRUE(cooked.success) << cooked.error;
    ASSERT_TRUE(fs::copy_file(output, temporary.Get() / "alias.rva"));

    ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = ResourceRuntimeMode::CookedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireCookedArtifacts = true;
    config.runtimePolicy.cookedRoot = temporary.Get().string();
    config.useCookedRasterOrder = true;
    LogGuard logGuard;
    size_t lifecycleEvents = 0;
    ResourceManagerGuard guard(config, CreateRuntimeResourceManagerDependencies());
    auto& manager = guard.Get();
    ASSERT_TRUE(manager.IsInitialized());
    manager.SetLifecycleEventCallback([&lifecycleEvents](const ResourceLifecycleEvent&)
    {
        ++lifecycleEvents;
    });
    const auto requestVerified = [&manager](const char* path, const Bytes& bytes)
    {
        ResourceLoadOptions options;
        options.expectedContentIdentity = MakeCookedArtifactIdentity(bytes);
        auto request = manager.RequestAsync<ModelResource>(path, options);
        manager.ProcessCompletedLoads();
        return request;
    };
    const auto modelBytes = ReadBytes(output);
    const auto first = requestVerified("cooked://model.rva", modelBytes);
    const auto model = first.TryGet();
    ASSERT_TRUE(model) << first.GetSnapshot().error.message;
    ASSERT_EQ(model->GetMaterialCount(), 1u);
    const auto material = model->GetMaterial(0);
    ASSERT_TRUE(material);
    const auto originalKey = material->GetCookedRasterOrderKey();
    const auto originalColor = material->GetBaseColor();
    ASSERT_NE(originalKey, 0u);

    const auto aliasRequest = requestVerified("cooked://alias.rva", modelBytes);
    const auto alias = aliasRequest.TryGet();
    ASSERT_TRUE(alias) << aliasRequest.GetSnapshot().error.message;
    EXPECT_NE(alias.GetId(), model.GetId());
    EXPECT_EQ(alias->GetMaterial(0).Get(), material.Get());

    // A different, valid .rvmat at the same contained path keeps the physical
    // AssetId. The newly verified model must not rewrite the canonical material.
    CookedModelArtifact replacement;
    std::string error;
    ASSERT_TRUE(DeserializeCookedModelArtifact(modelBytes, replacement, error)) << error;
    ASSERT_EQ(replacement.materialArtifacts.size(), 1u);
    auto& reference = replacement.materialArtifacts.front();
    const auto materialPath = temporary.Get() / reference.packageRelativePath;
    CookedMaterialArtifact changedMaterial;
    ASSERT_TRUE(DeserializeCookedMaterialArtifact(ReadBytes(materialPath), changedMaterial, error)) << error;
    changedMaterial.material.parameters.baseColorFactor.x = originalColor.x * 0.5f;
    ASSERT_TRUE(FinalizeCookedMaterialArtifact(changedMaterial, error)) << error;
    Bytes changedMaterialBytes;
    ASSERT_TRUE(SerializeCookedMaterialArtifact(changedMaterial, changedMaterialBytes, error)) << error;
    const auto changedDigest = RVX::Hash::ComputeSHA256(
        changedMaterialBytes.data(), changedMaterialBytes.size());
    ASSERT_NE(changedDigest, reference.expectedContentHash);
    reference.expectedContentHash = changedDigest;
    Bytes replacementBytes;
    ASSERT_TRUE(SerializeCookedModelArtifact(replacement, replacementBytes, error)) << error;
    const auto write = [](const fs::path& path, const Bytes& bytes)
    {
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.close();
        return static_cast<bool>(out);
    };
    ASSERT_TRUE(write(materialPath, changedMaterialBytes));
    ASSERT_TRUE(write(temporary.Get() / "replacement.rva", replacementBytes));
    const auto count = manager.GetCache().GetStats().totalResources;
    const auto registrations = manager.GetRegistry()->GetCount();
    const auto priorEvents = lifecycleEvents;

    const auto conflict = requestVerified("cooked://replacement.rva", replacementBytes);
    const auto status = conflict.GetSnapshot();
    EXPECT_EQ(status.state, ResourceLoadState::Failed);
    EXPECT_EQ(status.error.code, ResourceLoadErrorCode::PublishFailure);
    EXPECT_NE(status.error.message.find("missing or different cooked raster order key"), std::string::npos);
    EXPECT_FALSE(conflict.TryGet());
    EXPECT_FALSE(manager.IsLoaded(status.assetKey));
    EXPECT_EQ(manager.GetCache().GetStats().totalResources, count);
    EXPECT_EQ(manager.GetRegistry()->GetCount(), registrations);
    EXPECT_EQ(lifecycleEvents, priorEvents);
    EXPECT_EQ(manager.GetCache().Get(material.GetId()), material.Get());
    EXPECT_EQ(model->GetMaterial(0).Get(), material.Get());
    EXPECT_EQ(alias->GetMaterial(0).Get(), material.Get());
    EXPECT_EQ(material->GetCookedRasterOrderKey(), originalKey);
    EXPECT_EQ(material->GetBaseColor(), originalColor);
}

TEST(CookedModelProductValidation,
     ResourceManagerVerifiesOnlyObservedRootModelArtifactIdentity)
{
    const fs::path source =
        fs::path(RVX_SOURCE_DIR) /
        "Tests/Fixtures/ModelViewer/R7Triangle.gltf";
    TemporaryDirectory temporary;
    const fs::path output = temporary.Get() / "R7Triangle.rva";
    RVX::Tools::ModelImporter importer;
    ASSERT_TRUE(importer.Import(source, output).success);

    const RVX::Resource::ResourceContentIdentity expected =
        MakeCookedArtifactIdentity(ReadBytes(output));
    ASSERT_TRUE(expected.IsValid());

    RVX::Resource::ResourceManagerConfig config;
    config.asyncThreadCount = 0;
    config.runtimePolicy.mode = RVX::Resource::ResourceRuntimeMode::CookedRuntime;
    config.runtimePolicy.allowSourceAssetReads = false;
    config.runtimePolicy.requireCookedArtifacts = true;
    config.runtimePolicy.cookedRoot = temporary.Get().string();
    config.useCookedRasterOrder = true;
    LogGuard logGuard;
    RVX::Resource::ResourceManagerDependencies dependencies =
        RVX::Resource::CreateRuntimeResourceManagerDependencies();
    ResourceManagerGuard guard(
        config,
        std::move(dependencies));
    ASSERT_TRUE(guard.Get().IsInitialized());

    RVX::Resource::ResourceLoadOptions verifiedOptions;
    verifiedOptions.expectedContentIdentity = expected;
    auto verified = guard.Get().RequestAsync<RVX::Resource::ModelResource>(
        "cooked://R7Triangle.rva", verifiedOptions);
    ASSERT_TRUE(verified);
    guard.Get().ProcessCompletedLoads();
    const RVX::Resource::ModelHandle model = verified.TryGet();
    ASSERT_TRUE(model) << verified.GetSnapshot().error.message;
    const RVX::Resource::ResourceContentVerificationReceipt& receipt =
        model->GetContentVerificationReceipt();
    EXPECT_TRUE(receipt.IsVerified());
    EXPECT_EQ(receipt.expected, expected);
    EXPECT_EQ(receipt.observed, expected);
    EXPECT_EQ(receipt.observed.scope,
              RVX::Resource::ResourceContentIdentityScope::SelfContainedArtifact);
    EXPECT_EQ(receipt.observed.fileCount, 1u);
    ASSERT_TRUE(model->GetMesh(0));
    EXPECT_NE(model->GetMesh(0)->GetCookedRasterOrderKey(), 0u);

    RVX::Resource::ResourceContentIdentity mismatch = expected;
    mismatch.digest[0] = mismatch.digest[0] == '0' ? '1' : '0';
    RVX::Resource::ResourceLoadOptions mismatchOptions;
    mismatchOptions.expectedContentIdentity = mismatch;
    auto mismatched = guard.Get().RequestAsync<RVX::Resource::ModelResource>(
        "cooked://R7Triangle.rva", mismatchOptions);
    ASSERT_TRUE(mismatched);
    guard.Get().ProcessCompletedLoads();
    EXPECT_EQ(mismatched.GetSnapshot().state,
              RVX::Resource::ResourceLoadState::Failed);
    EXPECT_EQ(mismatched.GetSnapshot().error.code,
              RVX::Resource::ResourceLoadErrorCode::ContentIdentityMismatch);
    EXPECT_FALSE(mismatched.TryGet());
}

TEST(CookedModelProductValidation,
     SharedCookedTextureDependencyProducesOneHandleAndOneBundleEntry)
{
    const fs::path source =
        fs::path(RVX_SOURCE_DIR) /
        "Tests/Fixtures/Samples/PBRMaterialTextureCube.gltf";
    TemporaryDirectory temporary;
    const fs::path output = temporary.Get() / "PBRMaterialTextureCube.rva";
    RVX::Tools::ModelImporter importer;
    ASSERT_TRUE(importer.Import(source, output).success);

    RVX::Resource::CookedModelLoader loader;
    RVX::Resource::PreparedResourceBundle bundle;
    RVX::Resource::ResourceLoadError error;
    ASSERT_TRUE(PrepareCookedModelBundle(loader, output, bundle, &error))
        << error.message;
    ASSERT_TRUE(bundle.IsValid());

    auto* model = dynamic_cast<RVX::Resource::ModelResource*>(
        bundle.GetRoot().Get());
    ASSERT_NE(model, nullptr);
    ASSERT_GE(model->GetMaterialCount(), 2u);

    size_t materialsUsingSharedTexture = 0;
    RVX::Resource::TextureHandle sharedTexture;
    for (size_t index = 0; index < model->GetMaterialCount(); ++index)
    {
        const RVX::Resource::MaterialHandle material = model->GetMaterial(index);
        ASSERT_TRUE(material);
        for (const auto& [slot, texture] : material->GetTextures())
        {
            (void)slot;
            if (!texture)
                continue;
            ++materialsUsingSharedTexture;
            if (!sharedTexture)
                sharedTexture = texture;
            else
                EXPECT_EQ(texture.Get(), sharedTexture.Get());
        }
    }
    EXPECT_GE(materialsUsingSharedTexture, 2u);
    EXPECT_TRUE(sharedTexture);

    size_t textureDependencyCount = 0;
    for (const RVX::Resource::PreparedResourceEntry& entry : bundle.GetEntries())
    {
        if (!entry.isRoot &&
            dynamic_cast<RVX::Resource::TextureResource*>(entry.resource.Get()) != nullptr)
        {
            ++textureDependencyCount;
        }
    }
    EXPECT_EQ(textureDependencyCount, 1u);
}

TEST(CookedModelProductValidation,
     IndexedModelBoundsResolveSingularAndExplicitPrimitivesWithTransforms)
{
    const auto makeMesh = [](const RVX::Vec3& min, const RVX::Vec3& max)
    {
        auto mesh = std::make_shared<RVX::Mesh>();
        mesh->SetBoundingBox(min, max);
        return mesh;
    };

    RVX::Model model;
    auto root = std::make_shared<RVX::Node>("Root");
    root->GetLocalTransform().SetPosition({10.0f, 2.0f, -1.0f});
    root->SetMeshIndices({0, 1, 1});
    auto child = std::make_shared<RVX::Node>("SingularChild");
    child->GetLocalTransform().SetPosition({6.0f, 0.0f, 0.0f});
    child->SetMeshIndex(2);
    root->AddChild(child);
    model.SetRootNode(root);

    const std::vector<RVX::Mesh::Ptr> meshes{
        makeMesh({0.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 1.0f}),
        makeMesh({-3.0f, -1.0f, 1.0f}, {-2.0f, 2.0f, 2.0f}),
        makeMesh({0.0f, 0.0f, 0.0f}, {2.0f, 1.0f, 1.0f}),
    };

    ASSERT_TRUE(model.ComputeBoundingBox(meshes));
    EXPECT_EQ(model.GetBoundingBox().GetMin(), (RVX::Vec3{7.0f, 1.0f, -1.0f}));
    EXPECT_EQ(model.GetBoundingBox().GetMax(), (RVX::Vec3{18.0f, 4.0f, 1.0f}));

    EXPECT_FALSE(model.ComputeBoundingBox({}));
    EXPECT_FALSE(model.GetBoundingBox().IsValid());
    EXPECT_FALSE(model.ComputeBoundingBox({meshes[0]}));
    EXPECT_FALSE(model.GetBoundingBox().IsValid());

    std::vector<RVX::Mesh::Ptr> missingBounds = meshes;
    missingBounds[1] = std::make_shared<RVX::Mesh>();
    EXPECT_FALSE(model.ComputeBoundingBox(missingBounds));
    EXPECT_FALSE(model.GetBoundingBox().IsValid());
}

TEST(CookedModelProductValidation, PersistedAssetTypeValuesRemainStable)
{
    EXPECT_EQ(static_cast<RVX::uint8>(RVX::Tools::AssetType::Unknown), 0u);
    EXPECT_EQ(static_cast<RVX::uint8>(RVX::Tools::AssetType::Texture), 1u);
    EXPECT_EQ(static_cast<RVX::uint8>(RVX::Tools::AssetType::Mesh), 2u);
    EXPECT_EQ(static_cast<RVX::uint8>(RVX::Tools::AssetType::Material), 3u);
    EXPECT_EQ(static_cast<RVX::uint8>(RVX::Tools::AssetType::Script), 10u);
    EXPECT_EQ(static_cast<RVX::uint8>(RVX::Tools::AssetType::Model), 11u);
}

TEST(CookedModelProductValidation,
     StrictV3RoundTripsContentBoundOrderedMaterialDependencies)
{
    RVX::Resource::CookedModelArtifact source = MakeMinimalArtifact();
    source.materialArtifacts.push_back({
        "Minimal.rvdeps/materials/material_1.rvmat",
        RVX::Hash::ComputeSHA256("minimal-material-1")});
    source.rootNode->SetMeshIndex(0);
    source.rootNode->SetMeshIndices({0, 1});
    source.rootNode->SetMaterialIndices({1, 0});

    std::vector<RVX::uint8> bytes;
    std::string error;
    ASSERT_TRUE(RVX::Resource::SerializeCookedModelArtifact(
        source, bytes, error)) << error;

    RVX::Resource::CookedModelArtifact decoded;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(
        bytes, decoded, error)) << error;
    ASSERT_EQ(decoded.materialArtifacts.size(), 2u);
    EXPECT_EQ(decoded.materialArtifacts[0].packageRelativePath,
              source.materialArtifacts[0].packageRelativePath);
    EXPECT_EQ(decoded.materialArtifacts[0].expectedContentHash,
              source.materialArtifacts[0].expectedContentHash);
    EXPECT_EQ(decoded.materialArtifacts[1].packageRelativePath,
              source.materialArtifacts[1].packageRelativePath);
    EXPECT_EQ(decoded.materialArtifacts[1].expectedContentHash,
              source.materialArtifacts[1].expectedContentHash);
    ASSERT_TRUE(decoded.rootNode);
    EXPECT_EQ(decoded.rootNode->GetMaterialIndices(),
              (std::vector<int>{1, 0}));

    const std::string firstMaterialPath =
        source.materialArtifacts[0].packageRelativePath;
    const std::vector<RVX::uint8> duplicatePathBytes = RewriteModelPayload(
        bytes,
        [&firstMaterialPath](std::vector<std::string>& lines)
        {
            ASSERT_TRUE(RewriteField(
                lines,
                "materialArtifact.1.path",
                HexEncode(firstMaterialPath)));
        });
    EXPECT_FALSE(RVX::Resource::DeserializeCookedModelArtifact(
        duplicatePathBytes, decoded, error));

    source.materialArtifacts[1].packageRelativePath = firstMaterialPath;
    EXPECT_FALSE(RVX::Resource::SerializeCookedModelArtifact(
        source, bytes, error));
    source.materialArtifacts[1].packageRelativePath =
        "Minimal.rvdeps/materials/material_1.rvmat";
    source.rootNode->SetMaterialIndices({2, 0});
    EXPECT_FALSE(RVX::Resource::SerializeCookedModelArtifact(
        source, bytes, error));
}

TEST(CookedModelProductValidation,
     StrictV3RejectsLegacyUnknownDuplicateAndEscapingMetadata)
{
    RVX::Resource::CookedModelArtifact source = MakeMinimalArtifact();
    std::vector<RVX::uint8> valid;
    std::string error;
    ASSERT_TRUE(RVX::Resource::SerializeCookedModelArtifact(
        source, valid, error)) << error;

    const auto expectRejected = [&error](const std::vector<RVX::uint8>& bytes)
    {
        RVX::Resource::CookedModelArtifact artifact;
        error.clear();
        EXPECT_FALSE(RVX::Resource::DeserializeCookedModelArtifact(
            bytes, artifact, error));
        EXPECT_FALSE(error.empty());
    };

    for (const std::string legacy : {
             "RVX_MODEL_" "PREBAKE_V1\n",
             "RVX_MODEL_" "PREBAKE_V2\n",
             "RVX_MODEL_ARTIFACT_" "V2\n",
             "RVX_GLTF_MODEL_" "WITH_ANIMATION_V2\n"})
    {
        expectRejected(std::vector<RVX::uint8>(legacy.begin(), legacy.end()));
    }

    expectRejected(RewriteModelPayload(
        valid,
        [](std::vector<std::string>& lines)
        {
            lines.push_back("futureRequiredField=1");
        }));
    expectRejected(RewriteModelPayload(
        valid,
        [](std::vector<std::string>& lines)
        {
            const auto found = std::find_if(
                lines.begin(), lines.end(),
                [](const std::string& line)
                {
                    return line.starts_with("meshArtifact=");
                });
            ASSERT_NE(found, lines.end());
            lines.push_back(*found);
        }));

    for (const std::string invalidPath : {
             "../outside.rva", "/absolute/mesh.rva",
             "C:/outside/mesh.rva", "//server/share/mesh.rva",
             "folder\\mesh.rva", "folder/./mesh.rva"})
    {
        SCOPED_TRACE(invalidPath);
        expectRejected(RewriteModelPayload(
            valid,
            [&invalidPath](std::vector<std::string>& lines)
            {
                ASSERT_TRUE(RewriteField(
                    lines, "meshArtifact", HexEncode(invalidPath)));
            }));
        RVX::Resource::CookedModelArtifact invalid = source;
        invalid.meshArtifactPath = invalidPath;
        std::vector<RVX::uint8> ignored;
        EXPECT_FALSE(RVX::Resource::SerializeCookedModelArtifact(
            invalid, ignored, error));
    }

    for (const std::string invalidPath : {
             "../outside.rvmat", "/absolute/material.rvmat",
             "C:/outside/material.rvmat", "//server/share/material.rvmat",
             "folder\\material.rvmat", "folder/./material.rvmat",
             "folder/material.rva", "folder/material.RVMAT"})
    {
        SCOPED_TRACE(invalidPath);
        expectRejected(RewriteModelPayload(
            valid,
            [&invalidPath](std::vector<std::string>& lines)
            {
                ASSERT_TRUE(RewriteField(
                    lines,
                    "materialArtifact.0.path",
                    HexEncode(invalidPath)));
            }));
        RVX::Resource::CookedModelArtifact invalid = source;
        invalid.materialArtifacts[0].packageRelativePath = invalidPath;
        std::vector<RVX::uint8> ignored;
        EXPECT_FALSE(RVX::Resource::SerializeCookedModelArtifact(
            invalid, ignored, error));
    }

    RVX::Resource::CookedModelArtifact zeroHash = source;
    zeroHash.materialArtifacts[0].expectedContentHash = {};
    std::vector<RVX::uint8> ignored;
    EXPECT_FALSE(RVX::Resource::SerializeCookedModelArtifact(
        zeroHash, ignored, error));

    expectRejected(RewriteModelPayload(
        valid,
        [](std::vector<std::string>& lines)
        {
            ASSERT_TRUE(RewriteField(
                lines,
                "materialArtifact.0.contentHash",
                std::string(RVX::Hash::RVX_SHA256_DIGEST_SIZE * 2u, '0')));
        }));
    expectRejected(RewriteModelPayload(
        valid,
        [](std::vector<std::string>& lines)
        {
            ASSERT_TRUE(RewriteField(
                lines,
                "materialArtifact.0.contentHash",
                std::string(RVX::Hash::RVX_SHA256_DIGEST_SIZE * 2u, 'g')));
        }));
    expectRejected(RewriteModelPayload(
        valid,
        [](std::vector<std::string>& lines)
        {
            ASSERT_TRUE(RewriteField(
                lines,
                "materialArtifact.0.contentHash",
                std::string(RVX::Hash::RVX_SHA256_DIGEST_SIZE * 2u - 1u,
                            'a')));
        }));
}

TEST(CookedModelProductValidation,
     StrictV3EnforcesCountStringDepthAndCheckedBoundaryLimits)
{
    RVX::Resource::CookedModelArtifact source = MakeMinimalArtifact();
    auto child = std::make_shared<RVX::Node>("Child");
    source.rootNode->AddChild(child);
    std::vector<RVX::uint8> valid;
    std::string error;
    ASSERT_TRUE(RVX::Resource::SerializeCookedModelArtifact(
        source, valid, error)) << error;

    const auto deserialize = [&error](const std::vector<RVX::uint8>& bytes)
    {
        RVX::Resource::CookedModelArtifact artifact;
        error.clear();
        return RVX::Resource::DeserializeCookedModelArtifact(
            bytes, artifact, error);
    };
    for (const auto& [key, boundary, tooMany] :
         std::vector<std::tuple<std::string, std::string, std::string>>{
             {"materialArtifactCount", "16384", "16385"},
             {"nodeCount", "1048576", "1048577"}})
    {
        EXPECT_FALSE(deserialize(RewriteModelPayload(
            valid,
            [&](std::vector<std::string>& lines)
            {
                ASSERT_TRUE(RewriteField(lines, key, boundary));
            })));
        EXPECT_EQ(error.find("exceeds the configured limit"),
                  std::string::npos);
        EXPECT_FALSE(deserialize(RewriteModelPayload(
            valid,
            [&](std::vector<std::string>& lines)
            {
                ASSERT_TRUE(RewriteField(lines, key, tooMany));
            })));
        EXPECT_NE(error.find("exceeds the configured limit"),
                  std::string::npos);
    }

    EXPECT_FALSE(deserialize(RewriteModelPayload(
        valid,
        [](std::vector<std::string>& lines)
        {
            ASSERT_TRUE(RewriteField(lines, "node.1.parent", "1"));
        })));

    std::vector<RVX::uint8> overflow = valid;
    std::string overflowText(
        reinterpret_cast<const char*>(overflow.data()), overflow.size());
    const std::string payloadSize = "payloadSize=";
    const size_t sizeOffset = overflowText.find(payloadSize);
    ASSERT_NE(sizeOffset, std::string::npos);
    const size_t sizeEnd = overflowText.find('\n', sizeOffset);
    overflowText.replace(sizeOffset + payloadSize.size(),
                         sizeEnd - sizeOffset - payloadSize.size(),
                         "18446744073709551615");
    overflow.assign(overflowText.begin(), overflowText.end());
    EXPECT_FALSE(deserialize(overflow));
    EXPECT_NE(error.find("boundary"), std::string::npos);

    RVX::Resource::CookedModelArtifact stringBoundary = MakeMinimalArtifact();
    stringBoundary.logicalAssetId.assign(1024u * 1024u, 'a');
    std::vector<RVX::uint8> boundaryBytes;
    ASSERT_TRUE(RVX::Resource::SerializeCookedModelArtifact(
        stringBoundary, boundaryBytes, error)) << error;
    EXPECT_TRUE(deserialize(boundaryBytes)) << error;
    stringBoundary.logicalAssetId.push_back('b');
    EXPECT_FALSE(RVX::Resource::SerializeCookedModelArtifact(
        stringBoundary, boundaryBytes, error));

    RVX::Resource::CookedModelArtifact depthBoundary = MakeMinimalArtifact();
    RVX::Node::Ptr cursor = depthBoundary.rootNode;
    for (RVX::uint32 depth = 1; depth < 512; ++depth)
    {
        auto next = std::make_shared<RVX::Node>("Node");
        cursor->AddChild(next);
        cursor = std::move(next);
    }
    ASSERT_TRUE(RVX::Resource::SerializeCookedModelArtifact(
        depthBoundary, boundaryBytes, error)) << error;
    EXPECT_TRUE(deserialize(boundaryBytes)) << error;
    cursor->AddChild(std::make_shared<RVX::Node>("TooDeep"));
    EXPECT_FALSE(RVX::Resource::SerializeCookedModelArtifact(
        depthBoundary, boundaryBytes, error));
}

TEST(CookedModelProductValidation,
     StrictV3BoundsRawFieldsBeforeBuildingTheLookupTable)
{
    RVX::Resource::CookedModelArtifact source = MakeMinimalArtifact();
    std::vector<RVX::uint8> valid;
    std::string error;
    ASSERT_TRUE(RVX::Resource::SerializeCookedModelArtifact(
        source, valid, error)) << error;

    RVX::Resource::CookedModelArtifact decoded;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(
        valid, decoded, error)) << error;

    const auto expectRejected = [&error](const std::vector<RVX::uint8>& bytes,
                                         std::string_view expectedDiagnostic)
    {
        RVX::Resource::CookedModelArtifact artifact;
        error.clear();
        EXPECT_FALSE(RVX::Resource::DeserializeCookedModelArtifact(
            bytes, artifact, error));
        EXPECT_NE(error.find(expectedDiagnostic), std::string::npos)
            << error;
    };

    expectRejected(RewriteModelPayload(
        valid,
        [](std::vector<std::string>& lines)
        {
            lines.push_back(std::string(257u, 'k') + "=1");
        }),
        "key or value exceeds");

    expectRejected(RewriteModelPayload(
        valid,
        [](std::vector<std::string>& lines)
        {
            lines.push_back("unknown=" +
                            std::string(2u * 1024u * 1024u + 1u, 'v'));
        }),
        "key or value exceeds");

    std::vector<std::string> tooManyHeaderFields;
    for (size_t index = 0; index < 12u; ++index)
        tooManyHeaderFields.push_back("unknown" + std::to_string(index) + "=1");
    expectRejected(AppendModelHeaderFields(valid, tooManyHeaderFields),
                   "field count exceeds");

    const std::vector<std::string> oversizedHeaderFields{
        "unknownA=" + std::string(24576u, 'a'),
        "unknownB=" + std::string(24576u, 'b'),
        "unknownC=" + std::string(24576u, 'c')};
    expectRejected(AppendModelHeaderFields(valid, oversizedHeaderFields),
                   "aggregate raw field bytes");
}

TEST(CookedModelProductValidation, IncompleteSkinWithoutAnimationFailsAtCookTime)
{
    const fs::path source =
        fs::path(RVX_SOURCE_DIR) /
        "Tests/Fixtures/ModelViewer/R7Triangle.gltf";
    std::ifstream sourceFile(source, std::ios::binary);
    std::string gltf{std::istreambuf_iterator<char>(sourceFile),
                     std::istreambuf_iterator<char>()};
    const size_t closingBrace = gltf.find_last_of('}');
    ASSERT_NE(closingBrace, std::string::npos);
    gltf.insert(closingBrace, ",\n  \"skins\": [{\"joints\": [0]}]\n");

    TemporaryDirectory temporary;
    const fs::path skinnedSource = temporary.Get() / "Skinned.gltf";
    std::ofstream skinnedFile(skinnedSource, std::ios::binary);
    skinnedFile.write(gltf.data(), static_cast<std::streamsize>(gltf.size()));
    skinnedFile.close();

    RVX::Tools::ModelImporter importer;
    const RVX::Tools::ImportResult result =
        importer.Import(skinnedSource, temporary.Get() / "Skinned.rva");
    EXPECT_FALSE(result.success);
    EXPECT_FALSE(result.error.empty());
    EXPECT_FALSE(fs::exists(temporary.Get() / "Skinned.rva"));
    EXPECT_FALSE(fs::exists(temporary.Get() / "Skinned.rvdeps"));
}

TEST(CookedModelProductValidation,
     GLTFTextureTransformPreservesSupportedValuesAndRejectsMalformedValues)
{
    LogGuard logGuard;
    const fs::path baseSource =
        fs::path(RVX_SOURCE_DIR) /
        "Tests/Fixtures/ModelViewer/R7Triangle.gltf";
    std::ifstream baseFile(baseSource, std::ios::binary);
    ASSERT_TRUE(baseFile.is_open());
    std::string gltf{std::istreambuf_iterator<char>(baseFile),
                     std::istreambuf_iterator<char>()};

    const size_t uv0Attribute = gltf.find("\"TEXCOORD_0\": 2");
    ASSERT_NE(uv0Attribute, std::string::npos);
    gltf.replace(
        uv0Attribute,
        std::string_view("\"TEXCOORD_0\": 2").size(),
        "\"TEXCOORD_0\": 2,\n            \"TEXCOORD_1\": 2");

    const size_t materialsStart = gltf.find("  \"materials\": ");
    const size_t buffersStart = gltf.find("  \"buffers\": ");
    ASSERT_NE(materialsStart, std::string::npos);
    ASSERT_NE(buffersStart, std::string::npos);
    ASSERT_LT(materialsStart, buffersStart);

    constexpr std::string_view materialAndTextureSection = R"json(  "materials": [
    {
      "name": "TextureTransformMaterial",
      "pbrMetallicRoughness": {
        "baseColorTexture": {
          "index": 0,
          "texCoord": 0,
          "extensions": {
            "KHR_texture_transform": {
              "offset": [0.125, -0.25],
              "scale": [-2.0, 0.5],
              "rotation": 0.25,
              "texCoord": 1,
              "extensions": {},
              "extras": { "authoringTag": "fixture-metadata" },
              "futureOptionalProperty": { "ignored": true }
            }
          }
        },
        "metallicRoughnessTexture": {
          "index": 1,
          "texCoord": 1,
          "extensions": {
            "KHR_texture_transform": {
              "offset": [-0.5, 0.75],
              "scale": [0.25, -1.5],
              "rotation": -0.5
            }
          }
        }
      },
      "normalTexture": {
        "index": 2,
        "texCoord": 1,
        "extensions": {
          "KHR_texture_transform": {
            "offset": [0.0, 0.5],
            "scale": [1.0, 1.0],
            "rotation": 0.0
          }
        }
      },
      "occlusionTexture": {
        "index": 3,
        "texCoord": 1,
        "extensions": {
          "KHR_texture_transform": {
            "offset": [0.25, 0.0],
            "scale": [1.0, 1.0],
            "texCoord": 0
          }
        }
      },
      "emissiveTexture": {
        "index": 4,
        "texCoord": 0,
        "extensions": {
          "KHR_texture_transform": {
            "offset": [0.0, -0.25],
            "scale": [1.0, -1.0],
            "rotation": -0.75
          }
        }
      }
    }
  ],
  "textures": [
    { "source": 0 },
    { "source": 1 },
    { "source": 2 },
    { "source": 3 },
    { "source": 4 }
  ],
  "images": [
    { "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII=" },
    { "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII=" },
    { "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII=" },
    { "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII=" },
    { "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII=" }
  ],
  "extensionsUsed": ["KHR_texture_transform"],
  "extensionsRequired": ["KHR_texture_transform"],
)json";
    gltf.replace(materialsStart,
                 buffersStart - materialsStart,
                 materialAndTextureSection);

    const auto writeVariant =
        [](const fs::path& path, const std::string& source)
    {
        std::ofstream output(path, std::ios::binary);
        output.write(source.data(), static_cast<std::streamsize>(source.size()));
        return output.good();
    };

    TemporaryDirectory temporary;
    const fs::path validSource = temporary.Get() / "TextureTransform.gltf";
    ASSERT_TRUE(writeVariant(validSource, gltf));

    RVX::Resource::GLTFImporter importer;
    const RVX::Resource::GLTFImportResult valid = importer.Import(validSource.string());
    ASSERT_TRUE(valid.success) << valid.errorMessage;
    ASSERT_EQ(valid.materials.size(), 1u);
    ASSERT_NE(valid.materials[0], nullptr);

    const RVX::Material& material = *valid.materials[0];
    const auto expectTexture = [](const std::optional<RVX::TextureInfo>& texture,
                                  RVX::int32 uvSet,
                                  const RVX::Vec2& offset,
                                  const RVX::Vec2& scale,
                                  float rotation)
    {
        ASSERT_TRUE(texture.has_value());
        EXPECT_EQ(texture->uvSet, uvSet);
        EXPECT_FLOAT_EQ(texture->offset.x, offset.x);
        EXPECT_FLOAT_EQ(texture->offset.y, offset.y);
        EXPECT_FLOAT_EQ(texture->scale.x, scale.x);
        EXPECT_FLOAT_EQ(texture->scale.y, scale.y);
        EXPECT_FLOAT_EQ(texture->rotation, rotation);
    };
    expectTexture(material.GetBaseColorTexture(),
                  1,
                  RVX::Vec2(0.125f, -0.25f),
                  RVX::Vec2(-2.0f, 0.5f),
                  0.25f);
    expectTexture(material.GetMetallicRoughnessTexture(),
                  1,
                  RVX::Vec2(-0.5f, 0.75f),
                  RVX::Vec2(0.25f, -1.5f),
                  -0.5f);
    expectTexture(material.GetNormalTexture(),
                  1,
                  RVX::Vec2(0.0f, 0.5f),
                  RVX::Vec2(1.0f),
                  0.0f);
    expectTexture(material.GetOcclusionTexture(),
                  0,
                  RVX::Vec2(0.25f, 0.0f),
                  RVX::Vec2(1.0f),
                  0.0f);
    expectTexture(material.GetEmissiveTexture(),
                  0,
                  RVX::Vec2(0.0f, -0.25f),
                  RVX::Vec2(1.0f, -1.0f),
                  -0.75f);

    std::string conflictingInterpretation = gltf;
    const size_t dataImage =
        conflictingInterpretation.find("{ \"source\": 1 }");
    ASSERT_NE(dataImage, std::string::npos);
    conflictingInterpretation.replace(
        dataImage,
        std::string_view("{ \"source\": 1 }").size(),
        "{ \"source\": 0 }");
    const fs::path conflictingSource =
        temporary.Get() / "ConflictingTextureInterpretation.gltf";
    ASSERT_TRUE(writeVariant(conflictingSource, conflictingInterpretation));
    const RVX::Resource::GLTFImportResult conflicting =
        importer.Import(conflictingSource.string());
    EXPECT_FALSE(conflicting.success);
    EXPECT_NE(conflicting.errorMessage.find(
                  "incompatible texture interpretations"),
              std::string::npos)
        << conflicting.errorMessage;

    const fs::path cookedOutput = temporary.Get() / "TextureTransform.rva";
    RVX::Tools::ModelImporter productImporter;
    const RVX::Tools::ImportResult cooked =
        productImporter.Import(validSource, cookedOutput);
    ASSERT_TRUE(cooked.success) << cooked.error;
    RVX::Resource::CookedModelArtifact cookedModel;
    std::string cookedError;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(
        ReadBytes(cookedOutput), cookedModel, cookedError)) << cookedError;
    ASSERT_EQ(cookedModel.materialArtifacts.size(), 1u);
    const fs::path cookedMaterialPath =
        cookedOutput.parent_path() /
        cookedModel.materialArtifacts.front().packageRelativePath;
    RVX::Resource::CookedMaterialArtifact cookedMaterial;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedMaterialArtifact(
        ReadBytes(cookedMaterialPath), cookedMaterial, cookedError))
        << cookedError;
    const auto baseColorBinding = std::find_if(
        cookedMaterial.textureBindings.begin(),
        cookedMaterial.textureBindings.end(),
        [](const RVX::Resource::CookedMaterialTextureBinding& binding)
        {
            return binding.definition.slot ==
                   RVX::MaterialTextureSlot::BaseColor;
        });
    ASSERT_NE(baseColorBinding, cookedMaterial.textureBindings.end());
    EXPECT_EQ(baseColorBinding->definition.uvSet, 1u);
    EXPECT_EQ(baseColorBinding->definition.offset,
              RVX::Vec2(0.125f, -0.25f));
    EXPECT_EQ(baseColorBinding->definition.scale,
              RVX::Vec2(-2.0f, 0.5f));
    EXPECT_FLOAT_EQ(baseColorBinding->definition.rotation, 0.25f);

    RVX::Resource::GLTFImportOptions flippedOptions;
    flippedOptions.flipUVs = true;
    const RVX::Resource::GLTFImportResult flipped =
        importer.Import(validSource.string(), flippedOptions);
    EXPECT_FALSE(flipped.success);
    EXPECT_NE(flipped.errorMessage.find(
                  "flipUVs cannot be combined with KHR_texture_transform"),
              std::string::npos)
        << flipped.errorMessage;

    std::string unsupportedRequired = gltf;
    const size_t requiredExtension = unsupportedRequired.find(
        "\"extensionsRequired\": [\"KHR_texture_transform\"]");
    ASSERT_NE(requiredExtension, std::string::npos);
    unsupportedRequired.replace(
        requiredExtension,
        std::string_view(
            "\"extensionsRequired\": [\"KHR_texture_transform\"]").size(),
        "\"extensionsRequired\": [\"KHR_materials_sheen\"]");
    const fs::path unsupportedRequiredSource =
        temporary.Get() / "UnsupportedRequiredExtension.gltf";
    ASSERT_TRUE(writeVariant(unsupportedRequiredSource, unsupportedRequired));
    const RVX::Tools::ImportResult unsupportedRequiredCook =
        productImporter.Import(
            unsupportedRequiredSource,
            temporary.Get() / "UnsupportedRequiredExtension.rva");
    EXPECT_FALSE(unsupportedRequiredCook.success);
    EXPECT_NE(unsupportedRequiredCook.error.find(
                  "cannot satisfy required glTF extension: "
                  "KHR_materials_sheen"),
              std::string::npos)
        << unsupportedRequiredCook.error;

    std::string malformed = gltf;
    const size_t validOffset = malformed.find("[0.125, -0.25]");
    ASSERT_NE(validOffset, std::string::npos);
    malformed.replace(validOffset,
                      std::string_view("[0.125, -0.25]").size(),
                      "[0.125]");
    const fs::path malformedSource = temporary.Get() / "MalformedTransform.gltf";
    ASSERT_TRUE(writeVariant(malformedSource, malformed));
    const RVX::Resource::GLTFImportResult malformedResult =
        importer.Import(malformedSource.string());
    EXPECT_FALSE(malformedResult.success);
    EXPECT_NE(malformedResult.errorMessage.find("KHR_texture_transform.offset"),
              std::string::npos)
        << malformedResult.errorMessage;

    std::string unsupportedUvSet = gltf;
    const size_t transformUvSet = unsupportedUvSet.find("\"texCoord\": 1");
    ASSERT_NE(transformUvSet, std::string::npos);
    unsupportedUvSet.replace(transformUvSet,
                             std::string_view("\"texCoord\": 1").size(),
                             "\"texCoord\": 2");
    const fs::path unsupportedUvSource = temporary.Get() / "UnsupportedUvSet.gltf";
    ASSERT_TRUE(writeVariant(unsupportedUvSource, unsupportedUvSet));
    const RVX::Resource::GLTFImportResult unsupportedUvResult =
        importer.Import(unsupportedUvSource.string());
    EXPECT_FALSE(unsupportedUvResult.success);
    EXPECT_NE(unsupportedUvResult.errorMessage.find(
                  "KHR_texture_transform.texCoord must be UV set 0 or 1"),
              std::string::npos)
        << unsupportedUvResult.errorMessage;

    std::string zeroScale = gltf;
    const size_t normalScale = zeroScale.find("\"scale\": [1.0, 1.0]");
    ASSERT_NE(normalScale, std::string::npos);
    zeroScale.replace(normalScale,
                      std::string_view("\"scale\": [1.0, 1.0]").size(),
                      "\"scale\": [0.0, 1.0]");
    const fs::path zeroScaleSource = temporary.Get() / "ZeroScale.gltf";
    ASSERT_TRUE(writeVariant(zeroScaleSource, zeroScale));
    const RVX::Resource::GLTFImportResult zeroScaleResult =
        importer.Import(zeroScaleSource.string());
    EXPECT_FALSE(zeroScaleResult.success);
    EXPECT_NE(zeroScaleResult.errorMessage.find(
                  "normal texture KHR_texture_transform.scale"),
              std::string::npos)
        << zeroScaleResult.errorMessage;
    const RVX::Tools::ImportResult zeroScaleCook = productImporter.Import(
        zeroScaleSource, temporary.Get() / "ZeroScale.rva");
    EXPECT_FALSE(zeroScaleCook.success);
    EXPECT_NE(zeroScaleCook.error.find(
                  "normal texture KHR_texture_transform.scale"),
              std::string::npos)
        << zeroScaleCook.error;

    std::string rotatedNormal = gltf;
    const size_t normalRotation = rotatedNormal.find("\"rotation\": 0.0");
    ASSERT_NE(normalRotation, std::string::npos);
    rotatedNormal.replace(
        normalRotation,
        std::string_view("\"rotation\": 0.0").size(),
        "\"rotation\": 0.25");
    const fs::path rotatedNormalSource =
        temporary.Get() / "RotatedNormal.gltf";
    ASSERT_TRUE(writeVariant(rotatedNormalSource, rotatedNormal));
    const RVX::Resource::GLTFImportResult rotatedNormalResult =
        importer.Import(rotatedNormalSource.string());
    EXPECT_FALSE(rotatedNormalResult.success);
    EXPECT_NE(rotatedNormalResult.errorMessage.find(
                  "normal texture KHR_texture_transform.rotation"),
              std::string::npos)
        << rotatedNormalResult.errorMessage;

}

TEST(CookedModelProductValidation,
     GLTFImporterPreservesKhronosPbrExtensionFactors)
{
    const fs::path source =
        fs::path(RVX_SOURCE_DIR) /
        "Tests/Fixtures/ModelViewer/R7Triangle.gltf";
    const std::vector<RVX::uint8> sourceBytes = ReadBytes(source);
    std::string gltf(
        reinterpret_cast<const char*>(sourceBytes.data()),
        sourceBytes.size());

    const std::string materialNeedle =
        "      \"name\": \"R7Red\",\n"
        "      \"pbrMetallicRoughness\": {";
    const std::string materialReplacement =
        "      \"name\": \"R7Red\",\n"
        "      \"emissiveFactor\": [1.0, 0.5, 0.25],\n"
        "      \"extensions\": {\n"
        "        \"KHR_materials_specular\": {\n"
        "          \"specularFactor\": 0.25,\n"
        "          \"specularColorFactor\": [1.25, 0.75, 0.5]\n"
        "        },\n"
        "        \"KHR_materials_clearcoat\": {\n"
        "          \"clearcoatFactor\": 0.8,\n"
        "          \"clearcoatRoughnessFactor\": 0.2\n"
        "        },\n"
        "        \"KHR_materials_transmission\": {\n"
        "          \"transmissionFactor\": 0.6\n"
        "        },\n"
        "        \"KHR_materials_volume\": {\n"
        "          \"thicknessFactor\": 0.35,\n"
        "          \"attenuationDistance\": 2.5,\n"
        "          \"attenuationColor\": [0.8, 0.9, 1.0]\n"
        "        },\n"
        "        \"KHR_materials_ior\": { \"ior\": 1.33 },\n"
        "        \"KHR_materials_emissive_strength\": {\n"
        "          \"emissiveStrength\": 4.0\n"
        "        }\n"
        "      },\n"
        "      \"pbrMetallicRoughness\": {";
    const size_t materialPosition = gltf.find(materialNeedle);
    ASSERT_NE(materialPosition, std::string::npos);
    gltf.replace(
        materialPosition, materialNeedle.size(), materialReplacement);

    const std::string buffersNeedle = "  \"buffers\": [";
    const size_t buffersPosition = gltf.find(buffersNeedle);
    ASSERT_NE(buffersPosition, std::string::npos);
    gltf.insert(
        buffersPosition,
        "  \"extensionsUsed\": [\n"
        "    \"KHR_materials_specular\",\n"
        "    \"KHR_materials_clearcoat\",\n"
        "    \"KHR_materials_transmission\",\n"
        "    \"KHR_materials_volume\",\n"
        "    \"KHR_materials_ior\",\n"
        "    \"KHR_materials_emissive_strength\"\n"
        "  ],\n"
        "  \"extensionsRequired\": [\n"
        "    \"KHR_materials_specular\",\n"
        "    \"KHR_materials_clearcoat\",\n"
        "    \"KHR_materials_transmission\",\n"
        "    \"KHR_materials_volume\",\n"
        "    \"KHR_materials_ior\",\n"
        "    \"KHR_materials_emissive_strength\"\n"
        "  ],\n");

    TemporaryDirectory temporary;
    const fs::path validPath = temporary.Get() / "PbrExtensions.gltf";
    {
        std::ofstream output(validPath, std::ios::binary);
        output.write(gltf.data(), static_cast<std::streamsize>(gltf.size()));
        ASSERT_TRUE(output.good());
    }

    RVX::Resource::GLTFImporter importer;
    const RVX::Resource::GLTFImportResult imported =
        importer.Import(validPath.string());
    ASSERT_TRUE(imported.success) << imported.errorMessage;
    ASSERT_EQ(imported.materials.size(), 1u);
    ASSERT_NE(imported.materials[0], nullptr);
    const RVX::Material& material = *imported.materials[0];
    EXPECT_FLOAT_EQ(material.GetSpecularFactor(), 0.25f);
    EXPECT_EQ(material.GetSpecularColor(), RVX::Vec3(1.25f, 0.75f, 0.5f));
    EXPECT_FLOAT_EQ(material.GetClearcoatFactor(), 0.8f);
    EXPECT_FLOAT_EQ(material.GetClearcoatRoughness(), 0.2f);
    EXPECT_FLOAT_EQ(material.GetTransmissionFactor(), 0.6f);
    EXPECT_FLOAT_EQ(material.GetThicknessFactor(), 0.35f);
    EXPECT_FLOAT_EQ(material.GetAttenuationDistance(), 2.5f);
    EXPECT_EQ(material.GetAttenuationColor(), RVX::Vec3(0.8f, 0.9f, 1.0f));
    EXPECT_FLOAT_EQ(material.GetIndexOfRefraction(), 1.33f);
    EXPECT_FLOAT_EQ(material.GetEmissiveStrength(), 4.0f);

    const fs::path cookedPath = temporary.Get() / "PbrExtensions.rva";
    RVX::Tools::ModelImporter productImporter;
    const RVX::Tools::ImportResult cooked =
        productImporter.Import(validPath, cookedPath);
    ASSERT_TRUE(cooked.success) << cooked.error;
    RVX::Resource::CookedModelArtifact cookedModel;
    std::string cookedError;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(
        ReadBytes(cookedPath), cookedModel, cookedError))
        << cookedError;
    ASSERT_EQ(cookedModel.materialArtifacts.size(), 1u);
    const fs::path cookedMaterialPath =
        cookedPath.parent_path() /
        cookedModel.materialArtifacts.front().packageRelativePath;
    const std::vector<RVX::uint8> cookedMaterialBytes =
        ReadBytes(cookedMaterialPath);
    ASSERT_FALSE(cookedMaterialBytes.empty());
    EXPECT_TRUE(ReadPrefix(cookedMaterialPath, 64).starts_with(
        RVX::Resource::RVX_MATERIAL_ARTIFACT_MAGIC));
    RVX::Resource::CookedMaterialArtifact cookedMaterial;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedMaterialArtifact(
        cookedMaterialBytes, cookedMaterial, cookedError))
        << cookedError;
    EXPECT_EQ(cookedMaterial.material.descriptor.shadingModel,
              RVX::MaterialShadingModel::ThinTransmission);
    EXPECT_EQ(cookedMaterial.material.descriptor.blendMode,
              RVX::MaterialBlendMode::AlphaBlend);
    EXPECT_FLOAT_EQ(cookedMaterial.material.parameters.specularFactor, 0.25f);
    EXPECT_EQ(cookedMaterial.material.parameters.specularColor,
              RVX::Vec3(1.25f, 0.75f, 0.5f));
    EXPECT_FLOAT_EQ(
        cookedMaterial.material.parameters.clearcoatFactor, 0.8f);
    EXPECT_FLOAT_EQ(
        cookedMaterial.material.parameters.clearcoatRoughness, 0.2f);
    EXPECT_FLOAT_EQ(cookedMaterial.material.parameters.transmission, 0.6f);
    EXPECT_FLOAT_EQ(cookedMaterial.material.parameters.thickness, 0.35f);
    EXPECT_FLOAT_EQ(
        cookedMaterial.material.parameters.attenuationDistance, 2.5f);
    EXPECT_FLOAT_EQ(
        cookedMaterial.material.parameters.indexOfRefraction, 1.33f);
    EXPECT_FLOAT_EQ(
        cookedMaterial.material.parameters.emissiveStrength, 4.0f);
    const RVX::uint64 extensionFeatures =
        RVX::RVX_MATERIAL_FEATURE_SPECULAR |
        RVX::RVX_MATERIAL_FEATURE_CLEARCOAT |
        RVX::RVX_MATERIAL_FEATURE_TRANSMISSION |
        RVX::RVX_MATERIAL_FEATURE_VOLUME |
        RVX::RVX_MATERIAL_FEATURE_IOR;
    EXPECT_EQ(cookedMaterial.material.descriptor.featureMask &
                  extensionFeatures,
              extensionFeatures);
    EXPECT_EQ(
        cookedMaterial.permutation,
        RVX::Resource::GetCookedMaterialPermutation(
            cookedMaterial.material.descriptor));

    const fs::path toonCookedPath =
        temporary.Get() / "PbrExtensionsToon.rva";
    RVX::Tools::ModelImportOptions toonOptions;
    toonOptions.overrideAllMaterialsToToonLit = true;
    const RVX::Tools::ImportResult toonCooked =
        productImporter.Import(validPath, toonCookedPath, &toonOptions);
    ASSERT_TRUE(toonCooked.success) << toonCooked.error;
    const auto toonReplacementWarning = std::find_if(
        toonCooked.warnings.begin(),
        toonCooked.warnings.end(),
        [](const std::string& warning)
        {
            return warning.find("explicit ToonLit cook profile replaces") !=
                       std::string::npos &&
                   warning.find("KHR_materials_specular") !=
                       std::string::npos &&
                   warning.find("KHR_materials_clearcoat") !=
                       std::string::npos &&
                   warning.find("KHR_materials_transmission") !=
                       std::string::npos &&
                   warning.find("KHR_materials_volume") !=
                       std::string::npos &&
                   warning.find("KHR_materials_ior") !=
                       std::string::npos;
        });
    EXPECT_NE(toonReplacementWarning, toonCooked.warnings.end());

    RVX::Resource::CookedModelArtifact toonCookedModel;
    cookedError.clear();
    ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(
        ReadBytes(toonCookedPath), toonCookedModel, cookedError))
        << cookedError;
    ASSERT_EQ(toonCookedModel.materialArtifacts.size(), 1u);
    const fs::path toonCookedMaterialPath =
        toonCookedPath.parent_path() /
        toonCookedModel.materialArtifacts.front().packageRelativePath;
    RVX::Resource::CookedMaterialArtifact toonCookedMaterial;
    cookedError.clear();
    ASSERT_TRUE(RVX::Resource::DeserializeCookedMaterialArtifact(
        ReadBytes(toonCookedMaterialPath), toonCookedMaterial, cookedError))
        << cookedError;
    const RVX::MaterialDefinition& toonMaterial = toonCookedMaterial.material;
    EXPECT_EQ(toonMaterial.descriptor.shadingModel,
              RVX::MaterialShadingModel::ToonLit);
    EXPECT_EQ(toonMaterial.descriptor.featureMask & extensionFeatures, 0u);
    EXPECT_FLOAT_EQ(toonMaterial.parameters.specularFactor, 1.0f);
    EXPECT_EQ(toonMaterial.parameters.specularColor,
              RVX::Vec3(1.0f, 1.0f, 1.0f));
    EXPECT_FLOAT_EQ(toonMaterial.parameters.clearcoatFactor, 0.0f);
    EXPECT_FLOAT_EQ(toonMaterial.parameters.clearcoatRoughness, 0.0f);
    EXPECT_FLOAT_EQ(toonMaterial.parameters.clearcoatNormalScale, 1.0f);
    EXPECT_FLOAT_EQ(toonMaterial.parameters.transmission, 0.0f);
    EXPECT_FLOAT_EQ(toonMaterial.parameters.indexOfRefraction, 1.5f);
    EXPECT_FLOAT_EQ(toonMaterial.parameters.thickness, 0.0f);
    EXPECT_EQ(toonMaterial.parameters.attenuationColor,
              RVX::Vec3(1.0f, 1.0f, 1.0f));
    EXPECT_FLOAT_EQ(toonMaterial.parameters.attenuationDistance, 0.0f);

    std::string invalidIor = gltf;
    const size_t ior = invalidIor.find("\"ior\": 1.33");
    ASSERT_NE(ior, std::string::npos);
    invalidIor.replace(
        ior,
        std::string_view("\"ior\": 1.33").size(),
        "\"ior\": 0.5");
    const fs::path invalidPath = temporary.Get() / "InvalidIor.gltf";
    {
        std::ofstream output(invalidPath, std::ios::binary);
        output.write(
            invalidIor.data(),
            static_cast<std::streamsize>(invalidIor.size()));
        ASSERT_TRUE(output.good());
    }
    const RVX::Resource::GLTFImportResult rejected =
        importer.Import(invalidPath.string());
    EXPECT_FALSE(rejected.success);
    EXPECT_NE(rejected.errorMessage.find("KHR_materials_ior.ior"),
              std::string::npos)
        << rejected.errorMessage;
}

TEST(CookedModelProductValidation,
     ModelCookPreservesActiveMaterialV2ExtensionTextureBindings)
{
    const fs::path baseSource =
        fs::path(RVX_SOURCE_DIR) /
        "Tests/Fixtures/ModelViewer/R7Triangle.gltf";
    const std::vector<RVX::uint8> baseBytes = ReadBytes(baseSource);
    std::string gltf(
        reinterpret_cast<const char*>(baseBytes.data()), baseBytes.size());
    const size_t materialsStart = gltf.find("  \"materials\": ");
    const size_t buffersStart = gltf.find("  \"buffers\": ");
    ASSERT_NE(materialsStart, std::string::npos);
    ASSERT_NE(buffersStart, std::string::npos);
    ASSERT_LT(materialsStart, buffersStart);

    constexpr std::string_view extensionMaterialAndTextures = R"json(  "materials": [
    {
      "name": "ExtensionTextureMaterial",
      "pbrMetallicRoughness": {
        "baseColorFactor": [0.8, 0.25, 0.15, 1.0],
        "metallicFactor": 0.0,
        "roughnessFactor": 0.8
      },
      "extensions": {
        "KHR_materials_specular": {
          "specularFactor": 0.5,
          "specularTexture": {
            "index": 0,
            "texCoord": 0,
            "extensions": {
              "KHR_texture_transform": {
                "offset": [0.125, -0.25],
                "scale": [1.5, 0.75],
                "rotation": 0.0,
                "texCoord": 0
              }
            }
          },
          "specularColorTexture": { "index": 1, "texCoord": 0 }
        },
        "KHR_materials_clearcoat": {
          "clearcoatFactor": 0.8,
          "clearcoatRoughnessFactor": 0.3,
          "clearcoatTexture": { "index": 2, "texCoord": 0 },
          "clearcoatRoughnessTexture": { "index": 3, "texCoord": 0 },
          "clearcoatNormalTexture": { "index": 4, "texCoord": 0 }
        },
        "KHR_materials_transmission": {
          "transmissionFactor": 0.6,
          "transmissionTexture": { "index": 5, "texCoord": 0 }
        },
        "KHR_materials_volume": {
          "thicknessFactor": 0.2,
          "attenuationColor": [0.8, 0.9, 1.0],
          "attenuationDistance": 2.0,
          "thicknessTexture": { "index": 6, "texCoord": 0 }
        }
      }
    }
  ],
  "samplers": [{
    "magFilter": 9728,
    "minFilter": 9985,
    "wrapS": 33071,
    "wrapT": 33648
  }],
  "textures": [
    { "source": 0, "sampler": 0 },
    { "source": 1, "sampler": 0 },
    { "source": 2, "sampler": 0 },
    { "source": 3, "sampler": 0 },
    { "source": 4, "sampler": 0 },
    { "source": 5, "sampler": 0 },
    { "source": 6, "sampler": 0 }
  ],
  "images": [
    { "name": "SpecularData", "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII=" },
    { "name": "SpecularColor", "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII=" },
    { "name": "Clearcoat", "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII=" },
    { "name": "ClearcoatRoughness", "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII=" },
    { "name": "ClearcoatNormal", "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII=" },
    { "name": "Transmission", "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII=" },
    { "name": "Thickness", "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII=" }
  ],
  "extensionsUsed": [
    "KHR_texture_transform",
    "KHR_materials_specular",
    "KHR_materials_clearcoat",
    "KHR_materials_transmission",
    "KHR_materials_volume"
  ],
  "extensionsRequired": [
    "KHR_texture_transform",
    "KHR_materials_specular",
    "KHR_materials_clearcoat",
    "KHR_materials_transmission",
    "KHR_materials_volume"
  ],
)json";
    gltf.replace(
        materialsStart,
        buffersStart - materialsStart,
        extensionMaterialAndTextures);

    TemporaryDirectory temporary;
    const fs::path sourcePath = temporary.Get() / "ExtensionTextures.gltf";
    {
        std::ofstream output(sourcePath, std::ios::binary);
        output.write(gltf.data(), static_cast<std::streamsize>(gltf.size()));
        ASSERT_TRUE(output.good());
    }

    const auto cookAndReadMaterial = [&temporary, &sourcePath](
                                         std::string_view directoryName,
                                         RVX::Resource::CookedMaterialArtifact& outMaterial,
                                         std::vector<RVX::uint8>& outModelBytes)
    {
        const fs::path outputDirectory = temporary.Get() / directoryName;
        fs::create_directories(outputDirectory);
        const fs::path outputPath = outputDirectory / "ExtensionTextures.rva";
        RVX::Tools::ModelImporter importer;
        const RVX::Tools::ImportResult cooked =
            importer.Import(sourcePath, outputPath);
        EXPECT_TRUE(cooked.success) << cooked.error;
        if (!cooked.success)
            return fs::path{};
        std::string error;
        RVX::Resource::CookedModelArtifact model;
        outModelBytes = ReadBytes(outputPath);
        EXPECT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(
            outModelBytes, model, error)) << error;
        if (model.materialArtifacts.size() != 1u)
            return fs::path{};
        const fs::path materialPath =
            outputPath.parent_path() /
            model.materialArtifacts.front().packageRelativePath;
        error.clear();
        EXPECT_TRUE(RVX::Resource::DeserializeCookedMaterialArtifact(
            ReadBytes(materialPath), outMaterial, error)) << error;
        return materialPath;
    };

    RVX::Resource::CookedMaterialArtifact firstMaterial;
    std::vector<RVX::uint8> firstModelBytes;
    const fs::path firstMaterialPath =
        cookAndReadMaterial("First", firstMaterial, firstModelBytes);
    ASSERT_FALSE(firstMaterialPath.empty());
    ASSERT_EQ(firstMaterial.textureBindings.size(), 7u);
    const RVX::uint64 requiredFeatures =
        RVX::RVX_MATERIAL_FEATURE_SPECULAR |
        RVX::RVX_MATERIAL_FEATURE_CLEARCOAT |
        RVX::RVX_MATERIAL_FEATURE_TRANSMISSION |
        RVX::RVX_MATERIAL_FEATURE_VOLUME;
    EXPECT_EQ(firstMaterial.material.descriptor.featureMask & requiredFeatures,
              requiredFeatures);

    struct ExpectedBinding
    {
        RVX::MaterialTextureSlot slot;
        RVX::Resource::TextureUsage usage;
        bool isSRGB;
        RVX::Resource::TextureFallbackSemantic fallback;
    };
    const std::array<ExpectedBinding, 7> expectedBindings{{
        {RVX::MaterialTextureSlot::Specular, RVX::Resource::TextureUsage::Data,
         false, RVX::Resource::TextureFallbackSemantic::White},
        {RVX::MaterialTextureSlot::SpecularColor, RVX::Resource::TextureUsage::Color,
         true, RVX::Resource::TextureFallbackSemantic::White},
        {RVX::MaterialTextureSlot::Clearcoat, RVX::Resource::TextureUsage::Data,
         false, RVX::Resource::TextureFallbackSemantic::White},
        {RVX::MaterialTextureSlot::ClearcoatRoughness, RVX::Resource::TextureUsage::Data,
         false, RVX::Resource::TextureFallbackSemantic::White},
        {RVX::MaterialTextureSlot::ClearcoatNormal, RVX::Resource::TextureUsage::Normal,
         false, RVX::Resource::TextureFallbackSemantic::FlatNormal},
        {RVX::MaterialTextureSlot::Transmission, RVX::Resource::TextureUsage::Data,
         false, RVX::Resource::TextureFallbackSemantic::White},
        {RVX::MaterialTextureSlot::Thickness, RVX::Resource::TextureUsage::Data,
         false, RVX::Resource::TextureFallbackSemantic::White},
    }};
    for (const ExpectedBinding& expected : expectedBindings)
    {
        const auto binding = std::find_if(
            firstMaterial.textureBindings.begin(),
            firstMaterial.textureBindings.end(),
            [&expected](const RVX::Resource::CookedMaterialTextureBinding& value)
            {
                return value.definition.slot == expected.slot;
            });
        ASSERT_NE(binding, firstMaterial.textureBindings.end());
        EXPECT_EQ(binding->usage, expected.usage);
        EXPECT_EQ(binding->isSRGB, expected.isSRGB);
        EXPECT_EQ(binding->fallbackSemantic, expected.fallback);
        EXPECT_NE(binding->expectedContentHash, RVX::Hash::SHA256Digest{});
        const fs::path texturePath =
            firstMaterialPath.parent_path() / binding->artifactPath;
        const std::vector<RVX::uint8> textureBytes = ReadBytes(texturePath);
        ASSERT_FALSE(textureBytes.empty()) << texturePath;
        EXPECT_EQ(RVX::Hash::ComputeSHA256(
                      textureBytes.data(), textureBytes.size()),
                  binding->expectedContentHash);
        EXPECT_NE(ReadPrefix(texturePath).find("RVX_TEXTURE_PREBAKE_V1"),
                  std::string::npos);
    }
    const auto specularBinding = std::find_if(
        firstMaterial.textureBindings.begin(),
        firstMaterial.textureBindings.end(),
        [](const RVX::Resource::CookedMaterialTextureBinding& binding)
        {
            return binding.definition.slot == RVX::MaterialTextureSlot::Specular;
        });
    ASSERT_NE(specularBinding, firstMaterial.textureBindings.end());
    EXPECT_EQ(specularBinding->definition.uvSet, 0u);
    EXPECT_EQ(specularBinding->definition.offset,
              RVX::Vec2(0.125f, -0.25f));
    EXPECT_EQ(specularBinding->definition.scale, RVX::Vec2(1.5f, 0.75f));
    EXPECT_FLOAT_EQ(specularBinding->definition.rotation, 0.0f);
    EXPECT_EQ(specularBinding->definition.wrapS,
              RVX::MaterialSamplerWrap::ClampToEdge);
    EXPECT_EQ(specularBinding->definition.wrapT,
              RVX::MaterialSamplerWrap::MirrorRepeat);
    EXPECT_EQ(specularBinding->definition.minFilter,
              RVX::MaterialSamplerFilter::LinearMipmapNearest);
    EXPECT_EQ(specularBinding->definition.magFilter,
              RVX::MaterialSamplerFilter::Nearest);

    RVX::Resource::CookedMaterialArtifact secondMaterial;
    std::vector<RVX::uint8> secondModelBytes;
    const fs::path secondMaterialPath =
        cookAndReadMaterial("Second", secondMaterial, secondModelBytes);
    ASSERT_FALSE(secondMaterialPath.empty());
    EXPECT_EQ(firstModelBytes, secondModelBytes);
    EXPECT_EQ(ReadBytes(firstMaterialPath), ReadBytes(secondMaterialPath));

    std::string inactive = gltf;
    const size_t clearcoatFactor = inactive.find("\"clearcoatFactor\": 0.8");
    ASSERT_NE(clearcoatFactor, std::string::npos);
    inactive.replace(clearcoatFactor,
                     std::string_view("\"clearcoatFactor\": 0.8").size(),
                     "\"clearcoatFactor\": 0.0");
    const size_t transmissionFactor =
        inactive.find("\"transmissionFactor\": 0.6");
    ASSERT_NE(transmissionFactor, std::string::npos);
    inactive.replace(transmissionFactor,
                     std::string_view("\"transmissionFactor\": 0.6").size(),
                     "\"transmissionFactor\": 0.0");
    const fs::path inactiveSource = temporary.Get() / "InactiveExtensions.gltf";
    {
        std::ofstream output(inactiveSource, std::ios::binary);
        output.write(inactive.data(), static_cast<std::streamsize>(inactive.size()));
        ASSERT_TRUE(output.good());
    }
    const fs::path inactiveOutput = temporary.Get() / "InactiveExtensions.rva";
    RVX::Tools::ModelImporter inactiveImporter;
    const RVX::Tools::ImportResult inactiveCook =
        inactiveImporter.Import(inactiveSource, inactiveOutput);
    ASSERT_TRUE(inactiveCook.success) << inactiveCook.error;
    RVX::Resource::CookedModelArtifact inactiveModel;
    std::string inactiveError;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(
        ReadBytes(inactiveOutput), inactiveModel, inactiveError)) << inactiveError;
    ASSERT_EQ(inactiveModel.materialArtifacts.size(), 1u);
    RVX::Resource::CookedMaterialArtifact inactiveMaterial;
    const fs::path inactiveMaterialPath =
        inactiveOutput.parent_path() /
        inactiveModel.materialArtifacts.front().packageRelativePath;
    inactiveError.clear();
    ASSERT_TRUE(RVX::Resource::DeserializeCookedMaterialArtifact(
        ReadBytes(inactiveMaterialPath), inactiveMaterial, inactiveError))
        << inactiveError;
    const RVX::uint64 inactiveFeatures =
        RVX::RVX_MATERIAL_FEATURE_CLEARCOAT |
        RVX::RVX_MATERIAL_FEATURE_TRANSMISSION |
        RVX::RVX_MATERIAL_FEATURE_VOLUME;
    EXPECT_EQ(inactiveMaterial.material.descriptor.featureMask & inactiveFeatures,
              0u);
    for (const RVX::Resource::CookedMaterialTextureBinding& binding :
         inactiveMaterial.textureBindings)
    {
        EXPECT_NE(binding.definition.slot, RVX::MaterialTextureSlot::Clearcoat);
        EXPECT_NE(binding.definition.slot,
                  RVX::MaterialTextureSlot::ClearcoatRoughness);
        EXPECT_NE(binding.definition.slot,
                  RVX::MaterialTextureSlot::ClearcoatNormal);
        EXPECT_NE(binding.definition.slot,
                  RVX::MaterialTextureSlot::Transmission);
        EXPECT_NE(binding.definition.slot, RVX::MaterialTextureSlot::Thickness);
    }
}

TEST(CookedModelProductValidation,
     MissingTangentsUseNormalTextureEffectiveUVSetAndSurviveCook)
{
    TemporaryDirectory temporary;
    const fs::path geometryPath = temporary.Get() / "TangentUV.bin";
    const std::vector<float> positions = {
        0.0f, 0.0f, 0.0f,
        1.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f};
    const std::vector<float> normals = {
        0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 1.0f};
    const std::vector<float> uv0 = {
        0.0f, 0.0f,
        1.0f, 0.0f,
        0.0f, 1.0f};
    // Rotating the authored coordinate axes makes a UV1-generated tangent
    // point along +Y instead of the +X tangent produced from UV0.
    const std::vector<float> uv1 = {
        0.0f, 0.0f,
        0.0f, 1.0f,
        1.0f, 0.0f};
    const std::vector<RVX::uint16> indices = {0, 1, 2};
    std::vector<RVX::uint8> geometry;
    const auto appendBytes = [&geometry](const auto& values)
    {
        const auto* begin = reinterpret_cast<const RVX::uint8*>(values.data());
        geometry.insert(
            geometry.end(),
            begin,
            begin + values.size() * sizeof(values.front()));
    };
    appendBytes(positions);
    appendBytes(normals);
    appendBytes(uv0);
    appendBytes(uv1);
    appendBytes(indices);
    ASSERT_EQ(geometry.size(), 126u);
    {
        std::ofstream output(geometryPath, std::ios::binary);
        output.write(
            reinterpret_cast<const char*>(geometry.data()),
            static_cast<std::streamsize>(geometry.size()));
        ASSERT_TRUE(output.good());
    }

    constexpr std::string_view source = R"json({
  "asset": {"version": "2.0"},
  "scene": 0,
  "scenes": [{"nodes": [0]}],
  "nodes": [{"mesh": 0}],
  "meshes": [{"primitives": [{
    "attributes": {
      "POSITION": 0,
      "NORMAL": 1,
      "TEXCOORD_0": 2,
      "TEXCOORD_1": 3
    },
    "indices": 4,
    "material": 0,
    "mode": 4
  }]}],
  "materials": [{
    "normalTexture": {
      "index": 0,
      "texCoord": 0,
      "extensions": {
        "KHR_texture_transform": {
          "texCoord": 1,
          "offset": [0.125, 0.25],
          "rotation": 0.0,
          "scale": [1.5, 0.75]
        }
      }
    }
  }],
  "textures": [{"source": 0}],
  "images": [{
    "uri": "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+/p9sAAAAASUVORK5CYII="
  }],
  "extensionsUsed": ["KHR_texture_transform"],
  "extensionsRequired": ["KHR_texture_transform"],
  "buffers": [{"byteLength": 126, "uri": "TangentUV.bin"}],
  "bufferViews": [
    {"buffer": 0, "byteOffset": 0, "byteLength": 36, "target": 34962},
    {"buffer": 0, "byteOffset": 36, "byteLength": 36, "target": 34962},
    {"buffer": 0, "byteOffset": 72, "byteLength": 24, "target": 34962},
    {"buffer": 0, "byteOffset": 96, "byteLength": 24, "target": 34962},
    {"buffer": 0, "byteOffset": 120, "byteLength": 6, "target": 34963}
  ],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0,0,0], "max": [1,1,0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"},
    {"bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC2"},
    {"bufferView": 3, "componentType": 5126, "count": 3, "type": "VEC2"},
    {"bufferView": 4, "componentType": 5123, "count": 3, "type": "SCALAR"}
  ]
})json";
    const fs::path sourcePath = temporary.Get() / "TangentUV.gltf";
    {
        std::ofstream output(sourcePath, std::ios::binary);
        output.write(source.data(), static_cast<std::streamsize>(source.size()));
        ASSERT_TRUE(output.good());
    }

    const auto expectUV1Tangent = [](const RVX::Mesh& mesh)
    {
        const RVX::VertexAttribute* tangent =
            mesh.GetAttribute(RVX::VertexBufferNames::Tangent);
        ASSERT_NE(tangent, nullptr);
        ASSERT_EQ(tangent->GetVertexCount(), 3u);
        const auto* values = static_cast<const float*>(tangent->GetData());
        ASSERT_NE(values, nullptr);
        EXPECT_NEAR(values[0], 0.0f, 1.0e-5f);
        EXPECT_NEAR(values[1], 1.0f, 1.0e-5f);
        EXPECT_NEAR(values[2], 0.0f, 1.0e-5f);
        EXPECT_NEAR(values[3], -1.0f, 1.0e-5f);
    };
    const auto expectFiniteDegenerateFallback = [](const RVX::Mesh& mesh)
    {
        const RVX::VertexAttribute* tangent =
            mesh.GetAttribute(RVX::VertexBufferNames::Tangent);
        ASSERT_NE(tangent, nullptr);
        ASSERT_EQ(tangent->GetVertexCount(), 3u);
        const auto* values = static_cast<const float*>(tangent->GetData());
        ASSERT_NE(values, nullptr);
        for (size_t vertex = 0; vertex < tangent->GetVertexCount(); ++vertex)
        {
            const size_t offset = vertex * 4u;
            const float lengthSquared =
                values[offset] * values[offset] +
                values[offset + 1u] * values[offset + 1u] +
                values[offset + 2u] * values[offset + 2u];
            EXPECT_TRUE(std::isfinite(lengthSquared));
            EXPECT_NEAR(lengthSquared, 1.0f, 1.0e-5f);
            // The fixture normal is +Z, so a valid fallback remains in its
            // tangent plane even when UV derivatives are unavailable.
            EXPECT_NEAR(values[offset + 2u], 0.0f, 1.0e-5f);
            EXPECT_NEAR(std::abs(values[offset + 3u]), 1.0f, 1.0e-5f);
        }
    };

    RVX::Resource::GLTFImporter importer;
    const RVX::Resource::GLTFImportResult imported =
        importer.Import(sourcePath.string());
    ASSERT_TRUE(imported.success) << imported.errorMessage;
    ASSERT_EQ(imported.meshes.size(), 1u);
    ASSERT_NE(imported.meshes[0], nullptr);
    expectUV1Tangent(*imported.meshes[0]);

    std::string rotatedNormalSource{source};
    const size_t normalRotation =
        rotatedNormalSource.find("\"rotation\": 0.0");
    ASSERT_NE(normalRotation, std::string::npos);
    rotatedNormalSource.replace(
        normalRotation,
        std::string_view("\"rotation\": 0.0").size(),
        "\"rotation\": 0.25");
    const fs::path rotatedNormalPath =
        temporary.Get() / "RotatedNormal.gltf";
    {
        std::ofstream output(rotatedNormalPath, std::ios::binary);
        output.write(
            rotatedNormalSource.data(),
            static_cast<std::streamsize>(rotatedNormalSource.size()));
        ASSERT_TRUE(output.good());
    }
    const RVX::Resource::GLTFImportResult rotatedNormalRejected =
        importer.Import(rotatedNormalPath.string());
    EXPECT_FALSE(rotatedNormalRejected.success);
    EXPECT_NE(rotatedNormalRejected.errorMessage.find(
                  "normal texture KHR_texture_transform.rotation"),
              std::string::npos)
        << rotatedNormalRejected.errorMessage;

    std::string mirroredNormalSource{source};
    const size_t normalScale =
        mirroredNormalSource.find("\"scale\": [1.5, 0.75]");
    ASSERT_NE(normalScale, std::string::npos);
    mirroredNormalSource.replace(
        normalScale,
        std::string_view("\"scale\": [1.5, 0.75]").size(),
        "\"scale\": [1.5, -0.75]");
    const fs::path mirroredNormalPath =
        temporary.Get() / "MirroredNormal.gltf";
    {
        std::ofstream output(mirroredNormalPath, std::ios::binary);
        output.write(
            mirroredNormalSource.data(),
            static_cast<std::streamsize>(mirroredNormalSource.size()));
        ASSERT_TRUE(output.good());
    }
    const RVX::Resource::GLTFImportResult mirroredNormalRejected =
        importer.Import(mirroredNormalPath.string());
    EXPECT_FALSE(mirroredNormalRejected.success);
    EXPECT_NE(mirroredNormalRejected.errorMessage.find(
                  "normal texture KHR_texture_transform.scale"),
              std::string::npos)
        << mirroredNormalRejected.errorMessage;

    std::string rotatedClearcoatNormalSource{source};
    const std::string materialTail = "    }\n  }],\n  \"textures\"";
    const size_t materialTailPosition =
        rotatedClearcoatNormalSource.find(materialTail);
    ASSERT_NE(materialTailPosition, std::string::npos);
    rotatedClearcoatNormalSource.replace(
        materialTailPosition,
        materialTail.size(),
        "    },\n"
        "    \"extensions\": {\n"
        "      \"KHR_materials_clearcoat\": {\n"
        "        \"clearcoatNormalTexture\": {\n"
        "          \"index\": 0,\n"
        "          \"texCoord\": 1,\n"
        "          \"extensions\": {\n"
        "            \"KHR_texture_transform\": {\n"
        "              \"rotation\": 0.25,\n"
        "              \"scale\": [1.0, 1.0]\n"
        "            }\n"
        "          }\n"
        "        }\n"
        "      }\n"
        "    }\n"
        "  }],\n"
        "  \"textures\"");
    const fs::path rotatedClearcoatNormalPath =
        temporary.Get() / "RotatedClearcoatNormal.gltf";
    {
        std::ofstream output(rotatedClearcoatNormalPath, std::ios::binary);
        output.write(
            rotatedClearcoatNormalSource.data(),
            static_cast<std::streamsize>(
                rotatedClearcoatNormalSource.size()));
        ASSERT_TRUE(output.good());
    }
    const RVX::Resource::GLTFImportResult rotatedClearcoatNormalRejected =
        importer.Import(rotatedClearcoatNormalPath.string());
    EXPECT_FALSE(rotatedClearcoatNormalRejected.success);
    EXPECT_NE(rotatedClearcoatNormalRejected.errorMessage.find(
                  "KHR_materials_clearcoat.clearcoatNormalTexture "
                  "KHR_texture_transform.rotation"),
              std::string::npos)
        << rotatedClearcoatNormalRejected.errorMessage;

    std::vector<RVX::uint8> degenerateUvGeometry = geometry;
    ASSERT_GE(degenerateUvGeometry.size(), 120u);
    std::fill(
        degenerateUvGeometry.begin() + 96u,
        degenerateUvGeometry.begin() + 120u,
        static_cast<RVX::uint8>(0u));
    const fs::path degenerateUvGeometryPath =
        temporary.Get() / "DegenerateUV.bin";
    {
        std::ofstream output(degenerateUvGeometryPath, std::ios::binary);
        output.write(
            reinterpret_cast<const char*>(degenerateUvGeometry.data()),
            static_cast<std::streamsize>(degenerateUvGeometry.size()));
        ASSERT_TRUE(output.good());
    }

    std::string degenerateNormalMappedSource(source);
    const size_t tangentUvUri =
        degenerateNormalMappedSource.find("TangentUV.bin");
    ASSERT_NE(tangentUvUri, std::string::npos);
    degenerateNormalMappedSource.replace(
        tangentUvUri,
        std::string_view("TangentUV.bin").size(),
        "DegenerateUV.bin");
    const fs::path degenerateNormalMappedPath =
        temporary.Get() / "DegenerateNormalMapped.gltf";
    {
        std::ofstream output(degenerateNormalMappedPath, std::ios::binary);
        output.write(
            degenerateNormalMappedSource.data(),
            static_cast<std::streamsize>(degenerateNormalMappedSource.size()));
        ASSERT_TRUE(output.good());
    }
    const RVX::Resource::GLTFImportResult degenerateNormalMappedImported =
        importer.Import(degenerateNormalMappedPath.string());
    ASSERT_TRUE(degenerateNormalMappedImported.success)
        << degenerateNormalMappedImported.errorMessage;
    ASSERT_EQ(degenerateNormalMappedImported.meshes.size(), 1u);
    ASSERT_NE(degenerateNormalMappedImported.meshes[0], nullptr);
    expectFiniteDegenerateFallback(*degenerateNormalMappedImported.meshes[0]);
    const auto fallbackWarning = std::find_if(
        degenerateNormalMappedImported.warnings.begin(),
        degenerateNormalMappedImported.warnings.end(),
        [](const std::string& warning)
        {
            return warning.find("glTF tangent fallback: mesh=") !=
                       std::string::npos &&
                   warning.find("primitive=0") != std::string::npos &&
                   warning.find("degenerateGeometryTriangles=0") !=
                       std::string::npos &&
                   warning.find("degenerateUVTriangles=1") !=
                       std::string::npos;
        });
    EXPECT_NE(fallbackWarning, degenerateNormalMappedImported.warnings.end());

    const fs::path fallbackCookedPath =
        temporary.Get() / "DegenerateNormalMapped.rva";
    RVX::Tools::ModelImporter fallbackProductImporter;
    const RVX::Tools::ImportResult fallbackCooked =
        fallbackProductImporter.Import(
            degenerateNormalMappedPath, fallbackCookedPath);
    ASSERT_TRUE(fallbackCooked.success) << fallbackCooked.error;
    EXPECT_NE(std::find_if(
                  fallbackCooked.warnings.begin(),
                  fallbackCooked.warnings.end(),
                  [](const std::string& warning)
                  {
                      return warning.find("glTF tangent fallback: mesh=") !=
                             std::string::npos;
                  }),
              fallbackCooked.warnings.end());

    std::string degenerateCorePbrSource = degenerateNormalMappedSource;
    const size_t degenerateMaterialStart =
        degenerateCorePbrSource.find("  \"materials\": [{");
    const size_t degenerateTextureStart =
        degenerateCorePbrSource.find("  \"textures\":", degenerateMaterialStart);
    ASSERT_NE(degenerateMaterialStart, std::string::npos);
    ASSERT_NE(degenerateTextureStart, std::string::npos);
    degenerateCorePbrSource.replace(
        degenerateMaterialStart,
        degenerateTextureStart - degenerateMaterialStart,
        "  \"materials\": [{}],\n");
    const fs::path degenerateCorePbrPath =
        temporary.Get() / "DegenerateCorePbr.gltf";
    {
        std::ofstream output(degenerateCorePbrPath, std::ios::binary);
        output.write(
            degenerateCorePbrSource.data(),
            static_cast<std::streamsize>(degenerateCorePbrSource.size()));
        ASSERT_TRUE(output.good());
    }
    const RVX::Resource::GLTFImportResult degenerateCorePbrImported =
        importer.Import(degenerateCorePbrPath.string());
    ASSERT_TRUE(degenerateCorePbrImported.success)
        << degenerateCorePbrImported.errorMessage;
    ASSERT_EQ(degenerateCorePbrImported.meshes.size(), 1u);
    ASSERT_NE(degenerateCorePbrImported.meshes[0], nullptr);
    EXPECT_FALSE(degenerateCorePbrImported.meshes[0]->HasAttribute(
        RVX::VertexBufferNames::Tangent));

    std::string vertexColorSource(source);
    const size_t uv1Attribute =
        vertexColorSource.find("      \"TEXCOORD_1\": 3\n");
    ASSERT_NE(uv1Attribute, std::string::npos);
    vertexColorSource.replace(
        uv1Attribute,
        std::string_view("      \"TEXCOORD_1\": 3\n").size(),
        "      \"TEXCOORD_1\": 3,\n      \"COLOR_0\": 3\n");
    const fs::path vertexColorPath = temporary.Get() / "VertexColor.gltf";
    {
        std::ofstream output(vertexColorPath, std::ios::binary);
        output.write(
            vertexColorSource.data(),
            static_cast<std::streamsize>(vertexColorSource.size()));
        ASSERT_TRUE(output.good());
    }
    const RVX::Resource::GLTFImportResult vertexColorRejected =
        importer.Import(vertexColorPath.string());
    EXPECT_FALSE(vertexColorRejected.success);
    EXPECT_NE(vertexColorRejected.errorMessage.find("COLOR_0"),
              std::string::npos)
        << vertexColorRejected.errorMessage;
    RVX::Tools::ModelImporter vertexColorProductImporter;
    const RVX::Tools::ImportResult vertexColorCookRejected =
        vertexColorProductImporter.Import(
            vertexColorPath, temporary.Get() / "VertexColor.rva");
    EXPECT_FALSE(vertexColorCookRejected.success);
    EXPECT_NE(vertexColorCookRejected.error.find("COLOR_0"),
              std::string::npos)
        << vertexColorCookRejected.error;

    RVX::Resource::GLTFImportOptions noGeneration;
    noGeneration.generateTangents = false;
    const RVX::Resource::GLTFImportResult rejected =
        importer.Import(sourcePath.string(), noGeneration);
    EXPECT_FALSE(rejected.success);
    EXPECT_NE(rejected.errorMessage.find("tangent generation is disabled"),
              std::string::npos)
        << rejected.errorMessage;

    std::string missingNormal(source);
    const size_t normalAttribute = missingNormal.find("      \"NORMAL\": 1,\n");
    ASSERT_NE(normalAttribute, std::string::npos);
    missingNormal.erase(
        normalAttribute,
        std::string_view("      \"NORMAL\": 1,\n").size());
    const fs::path missingNormalPath = temporary.Get() / "MissingNormal.gltf";
    {
        std::ofstream output(missingNormalPath, std::ios::binary);
        output.write(
            missingNormal.data(),
            static_cast<std::streamsize>(missingNormal.size()));
        ASSERT_TRUE(output.good());
    }
    RVX::Resource::GLTFImportOptions noNormalGeneration;
    noNormalGeneration.generateNormals = false;
    const RVX::Resource::GLTFImportResult missingNormalRejected =
        importer.Import(missingNormalPath.string(), noNormalGeneration);
    EXPECT_FALSE(missingNormalRejected.success);
    EXPECT_NE(missingNormalRejected.errorMessage.find(
                  "normal generation is disabled"),
              std::string::npos)
        << missingNormalRejected.errorMessage;

    std::string unlitMissingNormal = missingNormal;
    const size_t materialStart =
        unlitMissingNormal.find("  \"materials\": [{");
    const size_t textureStart =
        unlitMissingNormal.find("  \"textures\":", materialStart);
    ASSERT_NE(materialStart, std::string::npos);
    ASSERT_NE(textureStart, std::string::npos);
    unlitMissingNormal.replace(
        materialStart,
        textureStart - materialStart,
        "  \"materials\": [{}],\n");
    const fs::path unlitMissingNormalPath =
        temporary.Get() / "UnlitMissingNormal.gltf";
    {
        std::ofstream output(unlitMissingNormalPath, std::ios::binary);
        output.write(
            unlitMissingNormal.data(),
            static_cast<std::streamsize>(unlitMissingNormal.size()));
        ASSERT_TRUE(output.good());
    }
    const RVX::Resource::GLTFImportResult unlitMissingNormalRejected =
        importer.Import(unlitMissingNormalPath.string(), noNormalGeneration);
    EXPECT_FALSE(unlitMissingNormalRejected.success);
    EXPECT_NE(unlitMissingNormalRejected.errorMessage.find(
                  "flat-normal generation is disabled"),
              std::string::npos)
        << unlitMissingNormalRejected.errorMessage;

    std::vector<RVX::uint8> geometryWithAuthoredTangents = geometry;
    const std::vector<float> authoredTangents = {
        1.0f, 0.0f, 0.0f, 1.0f,
        1.0f, 0.0f, 0.0f, 1.0f,
        1.0f, 0.0f, 0.0f, 1.0f};
    const auto* tangentBegin = reinterpret_cast<const RVX::uint8*>(
        authoredTangents.data());
    geometryWithAuthoredTangents.insert(
        geometryWithAuthoredTangents.end(),
        tangentBegin,
        tangentBegin + authoredTangents.size() * sizeof(float));
    ASSERT_EQ(geometryWithAuthoredTangents.size(), 174u);
    const fs::path authoredTangentGeometryPath =
        temporary.Get() / "MissingNormalAuthoredTangent.bin";
    {
        std::ofstream output(authoredTangentGeometryPath, std::ios::binary);
        output.write(
            reinterpret_cast<const char*>(geometryWithAuthoredTangents.data()),
            static_cast<std::streamsize>(geometryWithAuthoredTangents.size()));
        ASSERT_TRUE(output.good());
    }

    std::string rebuildTangent = missingNormal;
    const size_t positionProperty =
        rebuildTangent.find("      \"POSITION\": 0,\n");
    ASSERT_NE(positionProperty, std::string::npos);
    rebuildTangent.insert(
        positionProperty + std::string_view("      \"POSITION\": 0,\n").size(),
        "      \"TANGENT\": 5,\n");
    const size_t bufferDeclaration = rebuildTangent.find(
        "{\"byteLength\": 126, \"uri\": \"TangentUV.bin\"}");
    ASSERT_NE(bufferDeclaration, std::string::npos);
    rebuildTangent.replace(
        bufferDeclaration,
        std::string_view(
            "{\"byteLength\": 126, \"uri\": \"TangentUV.bin\"}").size(),
        "{\"byteLength\": 174, \"uri\": "
        "\"MissingNormalAuthoredTangent.bin\"}");
    const size_t lastBufferView = rebuildTangent.find(
        "    {\"buffer\": 0, \"byteOffset\": 120, \"byteLength\": 6, "
        "\"target\": 34963}\n");
    ASSERT_NE(lastBufferView, std::string::npos);
    rebuildTangent.insert(
        lastBufferView + std::string_view(
            "    {\"buffer\": 0, \"byteOffset\": 120, \"byteLength\": 6, "
            "\"target\": 34963}").size(),
        ",\n    {\"buffer\": 0, \"byteOffset\": 126, \"byteLength\": 48, "
        "\"target\": 34962}");
    const size_t lastAccessor = rebuildTangent.find(
        "    {\"bufferView\": 4, \"componentType\": 5123, \"count\": 3, "
        "\"type\": \"SCALAR\"}\n");
    ASSERT_NE(lastAccessor, std::string::npos);
    rebuildTangent.insert(
        lastAccessor + std::string_view(
            "    {\"bufferView\": 4, \"componentType\": 5123, \"count\": 3, "
            "\"type\": \"SCALAR\"}").size(),
        ",\n    {\"bufferView\": 5, \"componentType\": 5126, \"count\": 3, "
        "\"type\": \"VEC4\"}");
    const fs::path rebuildTangentPath =
        temporary.Get() / "MissingNormalAuthoredTangent.gltf";
    {
        std::ofstream output(rebuildTangentPath, std::ios::binary);
        output.write(
            rebuildTangent.data(),
            static_cast<std::streamsize>(rebuildTangent.size()));
        ASSERT_TRUE(output.good());
    }
    const RVX::Resource::GLTFImportResult rebuiltTangentResult =
        importer.Import(rebuildTangentPath.string());
    ASSERT_TRUE(rebuiltTangentResult.success)
        << rebuiltTangentResult.errorMessage;
    ASSERT_EQ(rebuiltTangentResult.meshes.size(), 1u);
    ASSERT_NE(rebuiltTangentResult.meshes[0], nullptr);
    expectUV1Tangent(*rebuiltTangentResult.meshes[0]);

    std::string failedNormalGeneration = missingNormal;
    const size_t indicesProperty =
        failedNormalGeneration.find("    \"indices\": 4,\n");
    ASSERT_NE(indicesProperty, std::string::npos);
    failedNormalGeneration.erase(
        indicesProperty,
        std::string_view("    \"indices\": 4,\n").size());
    const size_t triangleMode = failedNormalGeneration.find("    \"mode\": 4");
    ASSERT_NE(triangleMode, std::string::npos);
    failedNormalGeneration.replace(
        triangleMode,
        std::string_view("    \"mode\": 4").size(),
        "    \"mode\": 1");
    const fs::path failedNormalPath =
        temporary.Get() / "FailedNormalGeneration.gltf";
    {
        std::ofstream output(failedNormalPath, std::ios::binary);
        output.write(
            failedNormalGeneration.data(),
            static_cast<std::streamsize>(failedNormalGeneration.size()));
        ASSERT_TRUE(output.good());
    }
    const RVX::Resource::GLTFImportResult failedNormalRejected =
        importer.Import(failedNormalPath.string());
    EXPECT_FALSE(failedNormalRejected.success);
    EXPECT_NE(failedNormalRejected.errorMessage.find(
                  "Failed to generate flat vertex normals"),
              std::string::npos)
        << failedNormalRejected.errorMessage;

    const fs::path cookedPath = temporary.Get() / "TangentUV.rva";
    RVX::Tools::ModelImporter productImporter;
    const RVX::Tools::ImportResult cooked =
        productImporter.Import(sourcePath, cookedPath);
    ASSERT_TRUE(cooked.success) << cooked.error;
    RVX::Resource::CookedModelArtifact modelArtifact;
    std::string error;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(
        ReadBytes(cookedPath), modelArtifact, error)) << error;
    std::vector<RVX::Resource::CookedMeshRecord> cookedMeshes;
    ASSERT_TRUE(RVX::Resource::CookedMeshArtifactReader::ReadFile(
        (cookedPath.parent_path() / modelArtifact.meshArtifactPath).string(),
        cookedMeshes,
        error)) << error;
    ASSERT_EQ(cookedMeshes.size(), 1u);
    ASSERT_FALSE(cookedMeshes[0].lodMeshes.empty());
    ASSERT_NE(cookedMeshes[0].lodMeshes[0], nullptr);
    expectUV1Tangent(*cookedMeshes[0].lodMeshes[0]);
}

namespace
{
    // Two primitives, one generated normal-map tangent and one authored
    // tangent. Swapping the material assignment must change eligibility.
    bool WriteTransportModel(const fs::path& path, bool bothDirectional = false,
                             float tangentX = 1.0f, float tangentZ = 0.0f, float handedness = 1.0f)
    {
        const float attributes[] = {
            0,0,0, 1,0,0, 0,1,0,
            0,0,1, 0,0,1, 0,0,1,
            0,0, 1,0, 0,1,
            tangentX,0,tangentZ,handedness, 1,0,0,1, 1,0,0,-1
        };
        std::ofstream mesh(path.parent_path() / "Basis.bin", std::ios::binary);
        mesh.write(reinterpret_cast<const char*>(attributes), sizeof(attributes));
        mesh.close();
        if (!mesh)
            return false;
        std::ofstream out(path, std::ios::binary);
        out << R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],
            "meshes":[{"primitives":[
              {"attributes":{"POSITION":0,"NORMAL":1,"TEXCOORD_0":2},"material":)" << (bothDirectional ? 1 : 0)
            << R"(},
              {"attributes":{"POSITION":0,"NORMAL":1,"TEXCOORD_0":2,"TANGENT":3},"material":1}]}],
            "materials":[{"name":"Base","normalTexture":{"index":0}},{"name":"Cloth","normalTexture":{"index":0}}],
            "images":[{"uri":"data:image/png;base64,)" << CoveragePng4x4 << R"("}],"textures":[{"source":0}],
            "buffers":[{"byteLength":144,"uri":"Basis.bin"}],
            "bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},
                           {"buffer":0,"byteOffset":36,"byteLength":36},
                           {"buffer":0,"byteOffset":72,"byteLength":24},
                           {"buffer":0,"byteOffset":96,"byteLength":48}],
            "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},
                         {"bufferView":1,"componentType":5126,"count":3,"type":"VEC3"},
                         {"bufferView":2,"componentType":5126,"count":3,"type":"VEC2"},
                         {"bufferView":3,"componentType":5126,"count":3,"type":"VEC4"}]})";
        out.close();
        return static_cast<bool>(out);
    }
}

TEST(CookedModelProductValidation, TransportRequiresAuthoredBasisOnEveryAffectedPrimitive)
{
    using namespace RVX;
    TemporaryDirectory temporary;
    const auto source = temporary.Get() / "Basis.gltf";
    const auto output = temporary.Get() / "Basis.rva";
    ASSERT_TRUE(WriteTransportModel(source));
    Resource::GLTFImporter gltf;
    auto imported = gltf.Import(source.string());
    ASSERT_TRUE(imported.success) << imported.errorMessage;
    ASSERT_EQ(imported.authoredTangentBases, (std::vector<bool>{false, true}));
    ASSERT_EQ(imported.meshes.size(), 2u);
    EXPECT_TRUE(imported.meshes[0]->HasAttribute(VertexBufferNames::Tangent));
    imported.Clear();
    EXPECT_TRUE(imported.authoredTangentBases.empty());

    Tools::ModelImporter importer;
    Tools::ModelImportOptions options;
    auto& item = options.materialOverrides.emplace_back();
    item.materialName = "Cloth";
    item.transport.flags = RVX_MATERIAL_TRANSPORT_ANISOTROPY | RVX_MATERIAL_TRANSPORT_SHEEN;
    item.transport.anisotropyStrength = 0.7f;
    item.transport.anisotropyRotation = -0.5f;
    item.transport.sheenColor = Vec3(0.3f, 0.2f, 0.1f);
    item.transport.sheenRoughness = 0.25f;
    auto cooked = importer.Import(source, output, &options);
    ASSERT_TRUE(cooked.success) << cooked.error;
    EXPECT_TRUE(ReadPrefix(temporary.Get() / "Basis.rvdeps/material_0.rvmat").starts_with(
        Resource::RVX_MATERIAL_ARTIFACT_MAGIC));
    const auto material = temporary.Get() / "Basis.rvdeps/material_1.rvmat";
    Resource::CookedMaterialArtifact decoded;
    std::string error;
    ASSERT_TRUE(Resource::DeserializeCookedMaterialArtifact(ReadBytes(material), decoded, error)) << error;
    EXPECT_EQ(decoded.material.parameters.transport, item.transport);
    EXPECT_EQ(decoded.material.descriptor.parameterLayoutHash, GetMaterialParameterLayoutHashV3());
    EXPECT_EQ(decoded.material.descriptor.featureMask & RVX_MATERIAL_TRANSPORT_FEATURE_MASK,
              static_cast<uint64>(item.transport.flags) << RVX_MATERIAL_TRANSPORT_FEATURE_SHIFT);

    item.transport = {};
    item.transport.flags = RVX_MATERIAL_TRANSPORT_FIBER;
    item.transport.fiberAbsorption = Vec3(1.0f, 0.2f, 3.0f);
    item.transport.longitudinalRoughness = 0.2f;
    item.transport.azimuthalRoughness = 0.65f;
    cooked = importer.Import(source, output, &options);
    ASSERT_TRUE(cooked.success) << cooked.error;
    ASSERT_TRUE(Resource::DeserializeCookedMaterialArtifact(ReadBytes(material), decoded, error)) << error;
    EXPECT_EQ(decoded.material.parameters.transport, item.transport);
    const auto good = ReadBytes(material);
    const auto original = ReadBytes(output);
    item.materialName = "Base";
    EXPECT_FALSE(importer.Import(source, output, &options).success);
    item.materialName = "Cloth";
    ASSERT_TRUE(WriteTransportModel(source, true));
    const auto mixed = importer.Import(source, output, &options);
    EXPECT_FALSE(mixed.success);
    EXPECT_NE(mixed.error.find("Cloth"), std::string::npos) << mixed.error;
    ASSERT_TRUE(WriteTransportModel(source, false, 0, 1));
    EXPECT_FALSE(importer.Import(source, output, &options).success);
    ASSERT_TRUE(WriteTransportModel(source, false, 1, 0, 0));
    EXPECT_FALSE(importer.Import(source, output, &options).success);
    const auto invalid = gltf.Import(source.string());
    EXPECT_FALSE(invalid.success);
    EXPECT_TRUE(invalid.authoredTangentBases.empty());
    EXPECT_TRUE(invalid.meshes.empty());
    EXPECT_EQ(ReadBytes(output), original);
    EXPECT_EQ(ReadBytes(material), good);
}

TEST(CookedModelProductValidation, TransportChangesOnlyExplicitMaterialAndCookRecipe)
{
    using namespace RVX;
    TemporaryDirectory temporary;
    const auto source = temporary.Get() / "input";
    const auto output = temporary.Get() / "cooked";
    fs::create_directory(source);
    fs::copy_file(fs::path(RVX_SOURCE_DIR) / "Tests/Fixtures/ModelViewer/R7Triangle.gltf", source / "Plane.gltf");
    Tools::AssetPipeline pipeline;
    pipeline.RegisterImporter(std::make_unique<Tools::ModelImporter>());
    Tools::ModelImportOptions options;
    const auto cook = [&]()
    {
        return pipeline.CookDirectory(source, output, true, {}, nullptr,
            [&](const fs::path&, Tools::AssetType) -> const void* { return &options; });
    };
    const auto baseline = cook();
    ASSERT_EQ(baseline.entries.size(), 1u) << baseline.manifestError;
    ASSERT_TRUE(baseline.entries[0].success) << baseline.entries[0].error;
    const auto root = output / "Plane.rva";
    const auto path = output / "Plane.rvdeps/material_0.rvmat";
    const auto original = ReadBytes(root);
    const auto v2 = ReadBytes(path);
    ASSERT_TRUE(ReadPrefix(path).starts_with(Resource::RVX_MATERIAL_ARTIFACT_MAGIC));
    ASSERT_EQ(baseline.entries[0].canonicalCookSettings.find("transport"), std::string::npos);
    auto& item = options.materialOverrides.emplace_back();
    item.materialName = "R7Red";
    item.transport.flags = RVX_MATERIAL_TRANSPORT_SHEEN;
    item.transport.sheenColor = Vec3(0.25f, 0.5f, 1.0f);
    const auto sheen = cook();
    ASSERT_EQ(sheen.entries.size(), 1u) << sheen.manifestError;
    ASSERT_TRUE(sheen.entries[0].success) << sheen.entries[0].error;
    EXPECT_NE(sheen.entries[0].canonicalCookSettings.find(Resource::RVX_MATERIAL_ARTIFACT_WRITER_ABI_V3),
              std::string::npos);
    EXPECT_NE(sheen.entries[0].recipeHash, baseline.entries[0].recipeHash);
    EXPECT_TRUE(ReadPrefix(path).starts_with(Resource::RVX_MATERIAL_ARTIFACT_MAGIC_V3));
    EXPECT_TRUE(ReadPrefix(root).starts_with(Resource::RVX_MODEL_ARTIFACT_MAGIC));
    const auto first = ReadBytes(path);
    item.transport.sheenColor.z = 0.75f;
    const auto changed = cook();
    ASSERT_EQ(changed.entries.size(), 1u);
    ASSERT_TRUE(changed.entries[0].success) << changed.entries[0].error;
    EXPECT_NE(changed.entries[0].cookSettingsHash, sheen.entries[0].cookSettingsHash);
    EXPECT_NE(changed.entries[0].recipeHash, sheen.entries[0].recipeHash);
    EXPECT_NE(ReadBytes(path), first);
    options.materialOverrides.clear();
    const auto restored = cook();
    ASSERT_EQ(restored.entries.size(), 1u);
    ASSERT_TRUE(restored.entries[0].success) << restored.entries[0].error;
    EXPECT_EQ(restored.entries[0].recipeHash, baseline.entries[0].recipeHash);
    EXPECT_EQ(restored.entries[0].cookSettingsHash, baseline.entries[0].cookSettingsHash);
    EXPECT_EQ(ReadBytes(root), original);
    EXPECT_EQ(ReadBytes(path), v2);
}

TEST(CookedModelProductValidation, TransportRejectsWrongModelsRangesAndDisabledFields)
{
    using namespace RVX;
    TemporaryDirectory temporary;
    const auto source = fs::path(RVX_SOURCE_DIR) / "Tests/Fixtures/ModelViewer/R7Triangle.gltf";
    const auto root = temporary.Get() / "Panel.rva";
    const auto path = temporary.Get() / "Panel.rvdeps/material_0.rvmat";
    Tools::ModelImporter importer;
    Tools::ModelImportOptions options;
    auto& item = options.materialOverrides.emplace_back();
    item.materialName = "R7Red";
    const auto reject = [&]()
    {
        const auto result = importer.Import(source, root, &options);
        EXPECT_FALSE(result.success);
        EXPECT_FALSE(result.error.empty());
    };
    const auto accept = [&](SurfacePathEligibility route)
    {
        const auto result = importer.Import(source, root, &options);
        ASSERT_TRUE(result.success) << result.error;
        Resource::CookedMaterialArtifact material;
        std::string error;
        ASSERT_TRUE(Resource::DeserializeCookedMaterialArtifact(ReadBytes(path), material, error)) << error;
        EXPECT_EQ(material.material.parameters.transport, item.transport);
        EXPECT_EQ(ClassifySurfacePathEligibility(material.material.descriptor), route);
    };
    item.transport.flags = RVX_MATERIAL_TRANSPORT_ANISOTROPY;
    reject(); // No authored tangent on the source triangle.
    item.transport.flags = RVX_MATERIAL_TRANSPORT_LEAF;
    item.transport.leafColor = Vec3(0.2f, 0.9f, 0.1f);
    item.transport.leafWeight = 0.75f;
    reject(); // Leaf transport requires a double-sided source or explicit override.
    item.cullMode = MaterialCullMode::NoCull;
    accept(SurfacePathEligibility::ForwardSpecialOpaque);
    item.transport.leafWeight = 1.01f;
    reject();
    item.transport.leafWeight = 0.5f;
    item.transport.flags |= RVX_MATERIAL_TRANSPORT_SHEEN;
    reject();
    item.transport = {};
    item.transport.flags = RVX_MATERIAL_TRANSPORT_SUBSURFACE;
    item.transport.subsurfaceWeight = 0.7f;
    item.transport.meanFreePathMeters = Vec3(0.002f, 0.001f, 0.0005f);
    accept(SurfacePathEligibility::ForwardSpecialOpaque);
    item.transport.meanFreePathMeters.x = 0.0f;
    reject();
    item.transport.meanFreePathMeters.x = std::numeric_limits<float>::quiet_NaN();
    reject();
    item.transport = {};
    item.transport.flags = 1u << 31u;
    reject();
    item.transport.flags = 0;
    item.transport.anisotropyStrength = 0.4f;
    reject();
    item.transport.flags = RVX_MATERIAL_TRANSPORT_SHEEN;
    reject(); // Data in an inactive anisotropy field.
    item.transport.anisotropyStrength = 0;
    item.shadingModel = MaterialShadingModel::Unlit;
    reject();
    item.shadingModel = MaterialShadingModel::ToonLit;
    reject();
    item.shadingModel.reset();
    options.overrideAllMaterialsToToonLit = true;
    reject();
    options.overrideAllMaterialsToToonLit = false;
    item.transport.flags = RVX_MATERIAL_TRANSPORT_SOLID;
    item.transmission = 0.8f;
    item.indexOfRefraction = 1.4f;
    item.thickness = 0.02f;
    reject(); // No implicit conversion from StandardLit.
    item.shadingModel = MaterialShadingModel::ThinTransmission;
    item.blendMode = MaterialBlendMode::AlphaBlend;
    item.translucencyPhase = MaterialTranslucencyPhase::Standard;
    item.shadowPolicy = MaterialShadowPolicy::Receive;
    accept(SurfacePathEligibility::ForwardTranslucency);
    item.thickness = 0.0f;
    reject();
    item.thickness = 0.01f;
    item.transmission = 0.0f;
    reject();

    // Even an explicit profile cannot claim support for an unimplemented
    // source extension, including a payload omitted from extensionsUsed.
    const auto unsupported = temporary.Get() / "Unsupported.gltf";
    item = {};
    item.materialName = "R7Red";
    item.transport.flags = RVX_MATERIAL_TRANSPORT_SHEEN;
    ASSERT_TRUE(WriteCoverageGltf(unsupported, CoveragePng4x4,
        R"({"name":"R7Red","extensions":{"KHR_materials_sheen":{"sheenRoughnessFactor":0.5}}})"));
    const auto result = importer.Import(unsupported, root, &options);
    EXPECT_FALSE(result.success);
    EXPECT_NE(result.error.find("KHR_materials_sheen"), std::string::npos) << result.error;
}

TEST(CookedModelProductValidation, TextureProductsUseModelPlatformCompressionContract)
{
    const fs::path source =
        fs::path(RVX_SOURCE_DIR) /
        "Tests/Fixtures/ModelViewer/PBRMaterialSwatch.gltf";
    TemporaryDirectory temporary;
    const fs::path output = temporary.Get() / "PBRMaterialSwatch.rva";
    RVX::Tools::ModelImporter importer;
    const RVX::Tools::ImportResult result = importer.Import(source, output);
    ASSERT_TRUE(result.success) << result.error;

    RVX::Resource::CookedModelArtifact artifact;
    std::string error;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(
        ReadBytes(output), artifact, error)) << error;
    size_t textureBindingCount = 0;
    for (const RVX::Resource::CookedMaterialArtifactReference& reference :
         artifact.materialArtifacts)
    {
        const fs::path materialPath =
            output.parent_path() / reference.packageRelativePath;
        RVX::Resource::CookedMaterialArtifact materialArtifact;
        ASSERT_TRUE(RVX::Resource::DeserializeCookedMaterialArtifact(
            ReadBytes(materialPath), materialArtifact, error)) << error;
        for (const RVX::Resource::CookedMaterialTextureBinding& texture :
             materialArtifact.textureBindings)
        {
            ++textureBindingCount;
            const std::string prefix = ReadPrefix(
                materialPath.parent_path() / texture.artifactPath);
            EXPECT_NE(prefix.find("RVX_TEXTURE_PREBAKE_V1"),
                      std::string::npos);
            const char* expected =
                texture.usage == RVX::Resource::TextureUsage::Normal
                    ? "format=BC5"
                    : "format=BC7";
            EXPECT_NE(prefix.find(expected), std::string::npos)
                << texture.artifactPath;
        }
    }
    EXPECT_GT(textureBindingCount, 0u);
}

TEST(CookedModelProductValidation, OptInMaskPreservesCookedMipCoverageAndLinearColor)
{
    LogGuard logGuard;
    TemporaryDirectory temporary;
    const auto source = temporary.Get() / "OptedIn.gltf";
    const auto cooked = temporary.Get() / "OptedIn.rva";
    const auto material = CoverageMaterial(
        ",\"extras\":{\"rvxPreserveAlphaCoverage\":true}", "MASK", "0.65", "0.8");
    ASSERT_TRUE(WriteCoverageGltf(source, CoveragePng4x4, material));
    RVX::Tools::ModelImporter importer;
    const auto result = importer.Import(source, cooked);
    ASSERT_TRUE(result.success) << result.error;
    RVX::Resource::CookedTextureArtifact texture;
    std::string error;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedTextureArtifact(
        ReadBytes(CoverageTexturePath(cooked)), texture, error)) << error;
    EXPECT_EQ(texture.metadata.format, RVX::Resource::TextureFormat::RGBA8);
    EXPECT_TRUE(texture.metadata.isSRGB);
    EXPECT_EQ(texture.metadata.mipLevels, 3u);
    ASSERT_EQ(texture.pixels.size(), 84u);
    const auto coverage = [&](size_t begin, size_t count)
    {
        size_t passing = 0;
        for (size_t pixel = begin; pixel < begin + count; ++pixel)
        {
            if (static_cast<float>(texture.pixels[pixel * 4 + 3]) / 255.0f * .8f >= .65f)
            {
                ++passing;
            }
        }
        return passing;
    };
    EXPECT_EQ(coverage(0, 16), 4u);
    EXPECT_EQ(coverage(16, 4), 1u);
    EXPECT_EQ(coverage(20, 1), 0u);
    // The transparent blue pixels contribute area to alpha but cannot bleed
    // into the red color of the covered pixels.
    EXPECT_EQ(texture.pixels[2], 0u);
    EXPECT_EQ(texture.pixels[6], 255u);
    EXPECT_EQ(texture.pixels[72], 255u);
    EXPECT_EQ(texture.pixels[73], 0u);
    EXPECT_EQ(texture.pixels[74], 0u);
    EXPECT_GE(texture.pixels[75], 208u);
}

TEST(CookedModelProductValidation, MaskCoverageMipIncludesOddBorderAndPreservesFlatColor)
{
    LogGuard logGuard;
    TemporaryDirectory temporary;
    const auto source = temporary.Get() / "Odd.gltf";
    const auto cooked = temporary.Get() / "Odd.rva";
    const auto material = CoverageMaterial(
        ",\"extras\":{\"rvxPreserveAlphaCoverage\":true}", "MASK", "0.5");
    ASSERT_TRUE(WriteCoverageGltf(source, CoveragePng5x3, material));
    RVX::Tools::ModelImporter importer;
    const auto result = importer.Import(source, cooked);
    ASSERT_TRUE(result.success) << result.error;
    RVX::Resource::CookedTextureArtifact odd;
    std::string error;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedTextureArtifact(
        ReadBytes(CoverageTexturePath(cooked)), odd, error)) << error;
    EXPECT_EQ(odd.metadata.width, 5u);
    EXPECT_EQ(odd.metadata.height, 3u);
    ASSERT_EQ(odd.pixels.size(), 72u);
    EXPECT_EQ(odd.pixels[60], 255u);
    EXPECT_EQ(odd.pixels[63], 85u);
    EXPECT_EQ(odd.pixels[67], 153u);
    EXPECT_EQ(odd.pixels[71], 119u);

    RVX::Resource::TextureResource flat;
    constexpr std::array<RVX::uint8, 4> rgba{91, 127, 151, 166};
    std::vector<RVX::uint8> pixels;
    for (size_t i = 0; i < 16; ++i)
    {
        pixels.insert(pixels.end(), rgba.begin(), rgba.end());
    }
    flat.SetData(std::move(pixels), {.width = 4, .height = 4});
    ASSERT_TRUE(RVX::Resource::TextureLoader::BakeAlphaCoverageMipChain(
        flat, .5f, .8f, error)) << error;
    ASSERT_EQ(flat.GetData().size(), 84u);
    for (size_t i = 0; i < flat.GetData().size(); ++i)
    {
        EXPECT_EQ(flat.GetData()[i], rgba[i % rgba.size()]);
    }
}

TEST(CookedModelProductValidation, MaskMipPolicyRejectsConflictingUseAndInvalidOptIn)
{
    LogGuard logGuard;
    TemporaryDirectory temporary;
    constexpr std::string_view enable = ",\"extras\":{\"rvxPreserveAlphaCoverage\":true}";
    const std::string first = CoverageMaterial(enable, "MASK", "0.65", "0.8");
    RVX::Tools::ModelImporter importer;
    const auto source = temporary.Get() / "Reuse.gltf";
    const auto shared = temporary.Get() / "Shared.rva";
    ASSERT_TRUE(WriteCoverageGltf(source, CoveragePng4x4, first + "," + first));
    const auto reuse = importer.Import(source, shared);
    ASSERT_TRUE(reuse.success) << reuse.error;
    EXPECT_TRUE(fs::exists(CoverageTexturePath(shared)));
    EXPECT_FALSE(fs::exists(CoverageTexturePath(shared).parent_path() / "texture_1.rva"));

    const std::array invalid{
        std::pair{first + "," + CoverageMaterial(enable, "MASK", "0.66", "0.8"), "incompatible"},
        std::pair{first + "," + CoverageMaterial(enable, "MASK", "0.65", "0.9"), "incompatible"},
        std::pair{first + "," + CoverageMaterial("", "BLEND", "0.65", "0.8"), "incompatible"},
        std::pair{first + ",{\"emissiveTexture\":{\"index\":0}}", "incompatible"},
        std::pair{CoverageMaterial(enable, "BLEND", "0.6"), "requires a MASK"},
        std::pair{CoverageMaterial(enable, "MASK", "1.1"), "alphaCutoff"},
        std::pair{CoverageMaterial(enable, "MASK", "0.6", "-0.1"), "baseColorFactor alpha"},
        std::pair{CoverageMaterial(",\"extras\":{\"rvxPreserveAlphaCoverage\":1}", "MASK", "0.6"), "boolean"}
    };
    for (size_t i = 0; i < invalid.size(); ++i)
    {
        SCOPED_TRACE(i);
        ASSERT_TRUE(WriteCoverageGltf(source, CoveragePng4x4, invalid[i].first));
        const auto output = temporary.Get() / ("Rejected" + std::to_string(i) + ".rva");
        const auto result = importer.Import(source, output);
        EXPECT_FALSE(result.success);
        EXPECT_NE(result.error.find(invalid[i].second), std::string::npos) << result.error;
        EXPECT_FALSE(fs::exists(output));
    }
}

TEST(CookedModelProductValidation, DisabledMaskMipPolicyKeepsLegacyTextureBytes)
{
    LogGuard logGuard;
    TemporaryDirectory temporary;
    const auto source = temporary.Get() / "Legacy.gltf";
    const auto implicit = temporary.Get() / "Implicit.rva";
    const auto explicitFalse = temporary.Get() / "False.rva";
    RVX::Tools::ModelImporter importer;
    ASSERT_TRUE(WriteCoverageGltf(source, CoveragePng4x4, CoverageMaterial("", "MASK", "0.65", "0.8")));
    const auto baseline = importer.Import(source, implicit);
    ASSERT_TRUE(baseline.success) << baseline.error;
    ASSERT_TRUE(WriteCoverageGltf(source, CoveragePng4x4, CoverageMaterial(
        ",\"extras\":{\"rvxPreserveAlphaCoverage\":false}", "MASK", "0.65", "0.8")));
    const auto disabled = importer.Import(source, explicitFalse);
    ASSERT_TRUE(disabled.success) << disabled.error;
    EXPECT_EQ(ReadBytes(CoverageTexturePath(implicit)), ReadBytes(CoverageTexturePath(explicitFalse)));
    EXPECT_NE(ReadPrefix(CoverageTexturePath(explicitFalse)).find("format=BC7"), std::string::npos);
}

TEST(CookedModelProductValidation, CorruptionAndDependencyEscapeFailClosed)
{
    const fs::path source =
        fs::path(RVX_SOURCE_DIR) /
        "Tests/Fixtures/ModelViewer/R7Triangle.gltf";
    TemporaryDirectory temporary;
    const fs::path output = temporary.Get() / "R7Triangle.rva";
    RVX::Tools::ModelImporter importer;
    ASSERT_TRUE(importer.Import(source, output).success);

    std::vector<RVX::uint8> bytes = ReadBytes(output);
    ASSERT_GT(bytes.size(), 64u);
    bytes[bytes.size() - 32] ^= 0x1u;
    RVX::Resource::CookedModelArtifact artifact;
    std::string error;
    EXPECT_FALSE(RVX::Resource::DeserializeCookedModelArtifact(
        bytes, artifact, error));
    EXPECT_NE(error.find("hash"), std::string::npos);

    std::vector<RVX::uint8> trailingBytes = ReadBytes(output);
    trailingBytes.push_back(0u);
    EXPECT_FALSE(RVX::Resource::DeserializeCookedModelArtifact(
        trailingBytes, artifact, error));
    EXPECT_NE(error.find("boundary"), std::string::npos);

    ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(
        ReadBytes(output), artifact, error)) << error;
    RVX::Resource::CookedModelArtifact invalidBounds = artifact;
    invalidBounds.bounds.SetMax(RVX::Vec3(
        std::numeric_limits<float>::infinity()));
    std::vector<RVX::uint8> invalidBoundsBytes;
    EXPECT_FALSE(RVX::Resource::SerializeCookedModelArtifact(
        invalidBounds, invalidBoundsBytes, error));

    RVX::Resource::CookedModelArtifact invalidTransform = artifact;
    invalidTransform.rootNode->GetLocalTransform().SetPosition(
        RVX::Vec3(std::numeric_limits<float>::infinity()));
    EXPECT_FALSE(RVX::Resource::SerializeCookedModelArtifact(
        invalidTransform, invalidBoundsBytes, error));

    ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(
        ReadBytes(output), artifact, error)) << error;

    ASSERT_FALSE(artifact.materialArtifacts.empty());
    RVX::Resource::CookedModelArtifact mismatchedMaterial = artifact;
    mismatchedMaterial.materialArtifacts[0].expectedContentHash[0] ^= 1u;
    std::vector<RVX::uint8> mismatchedMaterialBytes;
    ASSERT_TRUE(RVX::Resource::SerializeCookedModelArtifact(
        mismatchedMaterial, mismatchedMaterialBytes, error)) << error;
    const fs::path mismatchedRoot = temporary.Get() / "MaterialHashMismatch.rva";
    std::ofstream mismatchedFile(mismatchedRoot, std::ios::binary);
    ASSERT_TRUE(mismatchedFile.is_open());
    mismatchedFile.write(
        reinterpret_cast<const char*>(mismatchedMaterialBytes.data()),
        static_cast<std::streamsize>(mismatchedMaterialBytes.size()));
    mismatchedFile.close();
    RVX::Resource::CookedModelLoader loader;
    RVX::Resource::ResourceLoadError loadError;
    EXPECT_FALSE(PrepareCookedModel(loader, mismatchedRoot, &loadError));
    EXPECT_NE(loadError.message.find("content hash"), std::string::npos);

    artifact.meshArtifactPath = "../outside.rva";
    std::vector<RVX::uint8> escapedBytes;
    EXPECT_FALSE(RVX::Resource::SerializeCookedModelArtifact(
        artifact, escapedBytes, error));
}

TEST(CookedModelProductValidation, ResolvedDependencyMustRemainInsideProductDirectory)
{
    const fs::path source =
        fs::path(RVX_SOURCE_DIR) /
        "Tests/Fixtures/ModelViewer/R7Triangle.gltf";
    TemporaryDirectory temporary;
    const fs::path productDirectory = temporary.Get() / "product";
    const fs::path output = productDirectory / "R7Triangle.rva";
    RVX::Tools::ModelImporter importer;
    ASSERT_TRUE(importer.Import(source, output).success);

    RVX::Resource::CookedModelArtifact artifact;
    std::string error;
    ASSERT_TRUE(RVX::Resource::DeserializeCookedModelArtifact(
        ReadBytes(output), artifact, error)) << error;
    const RVX::Resource::CookedModelArtifact originalArtifact = artifact;

    const fs::path outsideDirectory = temporary.Get() / "outside";
    fs::create_directories(outsideDirectory);
    fs::copy_file(productDirectory / artifact.meshArtifactPath,
                  outsideDirectory / "meshes.rva");
    const fs::path linkPath = productDirectory / "linked";
    std::error_code linkError;
    ASSERT_TRUE(RVX::TestSupport::CreateDirectoryLink(
        outsideDirectory,
        linkPath,
        linkError)) << linkError.message();
    const RVX::TestSupport::ScopedDirectoryLink linkCleanup(linkPath);

    artifact.meshArtifactPath = "linked/meshes.rva";
    std::vector<RVX::uint8> escapedBytes;
    ASSERT_TRUE(RVX::Resource::SerializeCookedModelArtifact(
        artifact, escapedBytes, error)) << error;
    const fs::path escapedRoot = productDirectory / "ResolvedEscape.rva";
    std::ofstream escapedFile(escapedRoot, std::ios::binary);
    escapedFile.write(reinterpret_cast<const char*>(escapedBytes.data()),
                      static_cast<std::streamsize>(escapedBytes.size()));
    escapedFile.close();

    RVX::Log::Initialize();
    RVX::Resource::CookedModelLoader loader;
    EXPECT_FALSE(PrepareCookedModel(loader, escapedRoot));

    ASSERT_FALSE(originalArtifact.materialArtifacts.empty());
    const fs::path originalMaterial = productDirectory /
        originalArtifact.materialArtifacts[0].packageRelativePath;
    fs::copy_file(
        originalMaterial,
        outsideDirectory / "material.rvmat",
        fs::copy_options::overwrite_existing);
    RVX::Resource::CookedModelArtifact escapedMaterial = originalArtifact;
    escapedMaterial.materialArtifacts[0].packageRelativePath =
        "linked/material.rvmat";
    std::vector<RVX::uint8> escapedMaterialBytes;
    ASSERT_TRUE(RVX::Resource::SerializeCookedModelArtifact(
        escapedMaterial, escapedMaterialBytes, error)) << error;
    const fs::path escapedMaterialRoot =
        productDirectory / "ResolvedMaterialEscape.rva";
    std::ofstream escapedMaterialFile(
        escapedMaterialRoot, std::ios::binary);
    escapedMaterialFile.write(
        reinterpret_cast<const char*>(escapedMaterialBytes.data()),
        static_cast<std::streamsize>(escapedMaterialBytes.size()));
    escapedMaterialFile.close();
    EXPECT_FALSE(PrepareCookedModel(loader, escapedMaterialRoot));
    RVX::Log::Shutdown();
}
