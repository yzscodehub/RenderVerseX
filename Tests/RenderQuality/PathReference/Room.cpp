#include "Scene.h"

#include "Core/Hash/SHA256.h"
#include "Resource/Cooked/CookedMaterialArtifact.h"
#include "Resource/Cooked/CookedMeshArtifactReader.h"
#include "Resource/Cooked/CookedModelArtifact.h"
#include "Resource/Cooked/CookedTextureArtifact.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <stdexcept>

namespace RVX::Reference
{
namespace
{
    namespace fs = std::filesystem;

    void Require(bool ok, const std::string& message)
    {
        if (!ok) throw std::runtime_error("Room: " + message);
    }

    fs::path Dependency(const fs::path& root, const fs::path& name)
    {
        Require(!name.has_root_path() && !name.empty(), "invalid dependency path");
        const auto path = fs::canonical(root / name);
        const auto relative = path.lexically_relative(fs::canonical(root));
        Require(!relative.empty() && *relative.begin() != ".." && fs::is_regular_file(path),
            "dependency outside package: " + name.string());
        return path;
    }

    std::vector<uint8> Read(const fs::path& path, const Hash::SHA256Digest* expected = nullptr)
    {
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const std::streamoff length = input.tellg();
        Require(length > 0, "cannot open " + path.string());
        std::vector<uint8> bytes(static_cast<size_t>(length));
        input.seekg(0);
        input.read(reinterpret_cast<char*>(bytes.data()), length);
        Require(input.good(), "incomplete read of " + path.string());
        if (expected)
            Require(Hash::ComputeSHA256(bytes.data(), bytes.size()) == *expected,
                "content hash mismatch: " + path.string());
        return bytes;
    }

    float Linear(uint8 value)
    {
        const float s = value / 255.0f;
        return s <= 0.04045f ? s / 12.92f : std::pow((s + 0.055f) / 1.055f, 2.4f);
    }

    Vec4 Color(const uint8* pixel)
    {
        return {Linear(pixel[0]), Linear(pixel[1]), Linear(pixel[2]), pixel[3] / 255.0f};
    }

    // AssetPipeline::AppendBC7Mode6Block writes one subset, two RGBA
    // endpoints with shared p-bits, and a three-bit anchor at pixel zero.
    void DecodeBlock(const uint8* block, Texture& texture, uint32 x, uint32 y)
    {
        uint32 bit = 0;
        const auto take = [&](uint32 count)
        {
            uint32 value = 0;
            for (uint32 i = 0; i < count; ++i, ++bit)
                value |= ((block[bit / 8] >> (bit % 8)) & 1u) << i;
            return value;
        };
        if (take(7) != 64) throw std::runtime_error("Room: unsupported BC7 mode");
        uint32 endpoints[2][4]{};
        for (uint32 c = 0; c < 4; ++c)
            for (auto& endpoint : endpoints) endpoint[c] = take(7) << 1;
        for (auto& endpoint : endpoints)
        {
            const uint32 p = take(1);
            for (auto& channel : endpoint) channel |= p;
        }
        constexpr uint32 weights[] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};
        for (uint32 i = 0; i < 16; ++i)
        {
            const uint32 w = weights[take(i == 0 ? 3 : 4)];
            uint8 pixel[4]{};
            for (uint32 c = 0; c < 4; ++c)
                pixel[c] = static_cast<uint8>(((64 - w) * endpoints[0][c] + w * endpoints[1][c] + 32) >> 6);
            const uint32 column = x + i % 4;
            const uint32 row = y + i / 4;
            if (column < texture.width && row < texture.height)
                texture.linear[size_t(row) * texture.width + column] = Color(pixel);
        }
    }

    Texture Decode(const Resource::CookedTextureArtifact& source)
    {
        const auto& m = source.metadata;
        Require(m.isSRGB && m.usage == Resource::TextureUsage::Color && m.width && m.height &&
            m.depth == 1 && m.arrayLayers == 1 && !m.isArray && !m.isCubemap && m.mipLevels,
            "expected a 2D sRGB color texture");
        Texture result;
        result.width = m.width;
        result.height = m.height;
        const size_t count = size_t(m.width) * m.height;
        const uint8* data = source.pixels.data();
        if (m.format == Resource::TextureFormat::RGBA8)
        {
            Require(count <= source.pixels.size() / 4, "truncated RGBA8 mip");
            result.linear.resize(count);
            for (size_t i = 0; i < count; ++i) result.linear[i] = Color(data + i * 4);
        }
        else if (m.format == Resource::TextureFormat::BC7)
        {
            const size_t blocks = ((size_t(m.width) + 3) / 4) * ((size_t(m.height) + 3) / 4);
            Require(blocks <= source.pixels.size() / 16, "truncated BC7 mip");
            result.linear.resize(count);
            for (uint32 y = 0; y < m.height; y += 4)
                for (uint32 x = 0; x < m.width; x += 4, data += 16)
                    DecodeBlock(data, result, x, y);
        }
        else throw std::runtime_error("Room: unsupported color texture format");
        return result;
    }

    void AddMaterial(Scene& scene, const fs::path& directory, const Resource::CookedMaterialArtifactReference& ref)
    {
        const auto path = Dependency(directory, ref.packageRelativePath);
        Resource::CookedMaterialArtifact artifact;
        std::string error;
        if (!Resource::DeserializeCookedMaterialArtifact(Read(path, &ref.expectedContentHash), artifact, error))
            throw std::runtime_error(path.string() + ": " + error);
        Material material;
        material.params = artifact.material.parameters;
        for (const auto& binding : artifact.textureBindings)
        {
            const auto& d = binding.definition;
            Require(material.baseTexture == -1 && d.slot == MaterialTextureSlot::BaseColor &&
                binding.isSRGB && binding.usage == Resource::TextureUsage::Color && d.uvSet == 0 &&
                d.scale == Vec2(1.0f) && d.offset == Vec2(0.0f) && d.rotation == 0.0f &&
                d.wrapS == MaterialSamplerWrap::Repeat && d.wrapT == MaterialSamplerWrap::Repeat &&
                d.magFilter == MaterialSamplerFilter::Linear && d.minFilter == MaterialSamplerFilter::LinearMipmapLinear,
                "unsupported texture binding in " + path.string());
            const auto texture = Dependency(path.parent_path(), binding.artifactPath);
            Resource::CookedTextureArtifact source;
            if (!Resource::DeserializeCookedTextureArtifact(Read(texture, &binding.expectedContentHash), source, error))
                throw std::runtime_error(texture.string() + ": " + error);
            material.baseTexture = static_cast<int32>(scene.textures.size());
            scene.textures.push_back(Decode(source));
        }
        scene.materials.push_back(material);
    }

    const VertexAttribute& Attribute(const Mesh& mesh, const char* name, size_t components)
    {
        const auto* a = mesh.GetAttribute(name);
        Require(a && a->GetType() == AttributeType::Float && a->GetComponents() == components &&
            a->GetVertexCount() == mesh.GetVertexCount(), std::string("invalid attribute: ") + name);
        return *a;
    }

    void AddMesh(Scene& scene, const Mesh& mesh, uint32 index, uint32 material, const Mat4& world)
    {
        Require(mesh.GetPrimitiveType() == PrimitiveType::Triangles && mesh.GetSubMeshes().size() == 1,
            "expected one triangle section per room mesh");
        const auto& section = mesh.GetSubMeshes().front();
        const auto indices = mesh.GetIndices32();
        Require(section.materialId == material && material < scene.materials.size() &&
            section.indexOffset == 0 && section.indexCount == indices.size() &&
            section.baseVertex == 0 && !indices.empty() && indices.size() % 3 == 0, "invalid room mesh section");
        const auto& positions = Attribute(mesh, VertexBufferNames::Position, 3);
        const auto& normals = Attribute(mesh, VertexBufferNames::Normal, 3);
        const auto& uvs = Attribute(mesh, VertexBufferNames::UV, 2);
        const Mat3 normalMatrix = glm::transpose(glm::inverse(Mat3(world)));
        std::vector<Vertex> vertices(mesh.GetVertexCount());
        for (size_t i = 0; i < vertices.size(); ++i)
        {
            Vertex& v = vertices[i];
            v.position = Vec3(world * Vec4(positions.GetVector<Vec3>(i), 1.0f));
            v.normal = glm::normalize(normalMatrix * normals.GetVector<Vec3>(i));
            v.uv = uvs.GetVector<Vec2>(i);
            if (!std::isfinite(glm::dot(v.position, v.position)) || !std::isfinite(glm::dot(v.normal, v.normal)) ||
                !std::isfinite(glm::dot(v.uv, v.uv)))
                throw std::runtime_error("Room: invalid vertex in mesh " + std::to_string(index));
        }
        for (size_t i = 0; i < indices.size(); i += 3)
        {
            Triangle t;
            t.mesh = index;
            t.material = material;
            for (size_t k = 0; k < 3; ++k)
            {
                if (indices[i + k] >= vertices.size()) throw std::runtime_error("Room: index out of range");
                t.v[k] = vertices[indices[i + k]];
            }
            scene.triangles.push_back(t);
        }
    }
}

Scene LoadRoom(const std::filesystem::path& package)
{
    const auto path = Dependency(package, "cooked/grey-white-room-v1/living_room_extended.rva");
    const auto directory = path.parent_path();
    Resource::CookedModelArtifact model;
    std::string error;
    if (!Resource::DeserializeCookedModelArtifact(Read(path), model, error))
        throw std::runtime_error(path.string() + ": " + error);
    Require(model.rootNode && !model.animationArtifactPath && model.logicalAssetId == "living_room_extended.gltf",
        "expected the static authored room");
    std::vector<Resource::CookedMeshRecord> meshes;
    if (!Resource::CookedMeshArtifactReader::ReadBytes(Read(Dependency(directory, model.meshArtifactPath)), meshes, error))
        throw std::runtime_error("Room mesh: " + error);
    Require(meshes.size() == 65 && model.materialArtifacts.size() == 19, "unexpected room asset counts");
    Scene scene;
    for (const auto& ref : model.materialArtifacts) AddMaterial(scene, directory, ref);
    scene.triangles.reserve(143163);
    std::array<bool, 65> seen{};
    const auto visit = [&](const auto& self, const Node& node) -> void
    {
        const auto& ids = node.GetMeshIndices();
        const auto& materials = node.GetMaterialIndices();
        Require(ids.size() == materials.size() && (node.GetMeshIndex() < 0 || !ids.empty()),
            "expected explicit mesh/material pairs");
        for (size_t i = 0; i < ids.size(); ++i)
        {
            const uint32 id = static_cast<uint32>(ids[i]);
            Require(id < meshes.size() && !seen[id], "unknown or repeated room mesh");
            const auto& lods = meshes[id].lodMeshes;
            Require(!lods.empty() && lods.front(), "missing LOD0");
            AddMesh(scene, *lods.front(), id, static_cast<uint32>(materials[i]), node.GetWorldMatrix());
            seen[id] = true;
        }
        for (const auto& child : node.GetChildren()) self(self, *child);
    };
    visit(visit, *model.rootNode);
    Require(std::all_of(seen.begin(), seen.end(), [](bool used) { return used; }) &&
        scene.triangles.size() == 143163 && scene.textures.size() == 4, "unexpected room geometry or texture count");
    return scene;
}

void TestRoom()
{
    Resource::CookedTextureArtifact source;
    source.metadata.width = source.metadata.height = 1;
    source.pixels = {128, 255, 0, 128};
    const Vec4 sample = Decode(source).linear.front();
    Require(std::abs(sample.r - 0.2158605f) < 1e-6f && sample.g == 1 && sample.b == 0 &&
        sample.a == 128 / 255.0f, "sRGB decode failed");
    source.metadata.format = Resource::TextureFormat::BC7;
    source.metadata.width = source.metadata.height = 4;
    // Endpoints 0 and 255, selector sequence 0, 15, 8, then zero.
    source.pixels = {0x40, 0xc0, 0x1f, 0xf0, 0x07, 0xfc, 0x01, 0x7f, 0xf1, 0x08, 0, 0, 0, 0, 0, 0};
    const auto ramp = Decode(source);
    Require(ramp.linear.size() == 16 && ramp.linear[0] == Vec4(0.0f) && ramp.linear[1] == Vec4(1.0f) &&
        ramp.linear[2].a == 135 / 255.0f && ramp.linear[2].r == Linear(135) &&
        ramp.linear.back() == Vec4(0.0f), "BC7 mode 6 decode failed");
    const auto expectFailure = [&]()
    {
        try { static_cast<void>(Decode(source)); }
        catch (const std::runtime_error&) { return; }
        throw std::runtime_error("Room: invalid texture accepted");
    };
    source.pixels[0] = 0;
    expectFailure();
    source.pixels.pop_back();
    expectFailure();
    source.metadata.format = Resource::TextureFormat::BC5;
    expectFailure();
}
} // namespace RVX::Reference
