#include "SceneFile.h"

#include "Core/Hash/SHA256.h"
#include "Geometry/Asset/Mesh.h"
#include "RenderContracts/RenderFrameValidation.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <initializer_list>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <string_view>

namespace RVX::Viewer
{
namespace
{
    using Json = nlohmann::json;

    [[noreturn]] void Fail(const std::string& where, const std::string& what)
    {
        throw std::runtime_error(where + ": " + what);
    }

    /** A misspelled name would otherwise be ignored and the picture would just look wrong. */
    void CheckNames(const Json& node, const std::string& where, std::initializer_list<std::string_view> allowed)
    {
        if (!node.is_object())
            Fail(where, "expected an object");
        for (const auto& [name, value] : node.items())
        {
            if (std::find(allowed.begin(), allowed.end(), name) == allowed.end())
                Fail(where, "unknown name '" + name + "'");
        }
    }

    [[nodiscard]] float32 ReadNumber(const Json& node, const std::string& where)
    {
        if (!node.is_number())
            Fail(where, "expected a number");
        return node.get<float32>();
    }

    [[nodiscard]] float32 ReadNumber(const Json& node, const char* name, float32 fallback, const std::string& where)
    {
        return node.contains(name) ? ReadNumber(node[name], where + "." + name) : fallback;
    }

    [[nodiscard]] bool ReadBool(const Json& node, const char* name, bool fallback, const std::string& where)
    {
        if (!node.contains(name))
            return fallback;
        if (!node[name].is_boolean())
            Fail(where + "." + name, "expected true or false");
        return node[name].get<bool>();
    }

    [[nodiscard]] std::string ReadText(const Json& node, const std::string& where)
    {
        if (!node.is_string())
            Fail(where, "expected text");
        return node.get<std::string>();
    }

    [[nodiscard]] Vec2 ReadVec2(const Json& node, const std::string& where)
    {
        if (!node.is_array() || node.size() != 2)
            Fail(where, "expected two numbers");
        return {ReadNumber(node[0], where), ReadNumber(node[1], where)};
    }

    [[nodiscard]] Vec3 ReadVec3(const Json& node, const std::string& where)
    {
        if (!node.is_array() || node.size() != 3)
            Fail(where, "expected three numbers");
        return {ReadNumber(node[0], where), ReadNumber(node[1], where), ReadNumber(node[2], where)};
    }

    [[nodiscard]] Vec3 ReadVec3(const Json& node, const char* name, const Vec3& fallback, const std::string& where)
    {
        return node.contains(name) ? ReadVec3(node[name], where + "." + name) : fallback;
    }

    /** "#rrggbb" is sRGB, as in a color picker. Three numbers are linear. */
    [[nodiscard]] Vec3 ReadColor(const Json& node, const std::string& where)
    {
        if (!node.is_string())
            return ReadVec3(node, where);
        const std::string text = node.get<std::string>();
        if (text.size() != 7 || text[0] != '#' || text.find_first_not_of("0123456789abcdefABCDEF", 1) != text.npos)
            Fail(where, "expected a color like \"#c0a080\"");
        Vec3 color;
        for (int channel = 0; channel < 3; ++channel)
        {
            const float32 value =
                static_cast<float32>(std::stoi(text.substr(1 + channel * 2, 2), nullptr, 16)) / 255.0f;
            color[channel] = value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
        }
        return color;
    }

    [[nodiscard]] Vec3 ReadColor(const Json& node, const char* name, const Vec3& fallback, const std::string& where)
    {
        return node.contains(name) ? ReadColor(node[name], where + "." + name) : fallback;
    }

    [[nodiscard]] Json ToJson(const Vec3& value) { return Json::array({value.x, value.y, value.z}); }

    /** Repeatable value in [0, 1) for one property of one object. */
    [[nodiscard]] float32 Random(uint64 seed, uint64 index, uint64 channel)
    {
        uint64 value = seed * 0x9E3779B97F4A7C15ull + index * 0xBF58476D1CE4E5B9ull + channel * 0x94D049BB133111EBull;
        value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
        value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
        return static_cast<float32>((value ^ (value >> 31)) >> 40) / static_cast<float32>(1u << 24);
    }

    /** Collects shapes and materials and writes them as one glTF model. */
    class ModelWriter
    {
    public:
        explicit ModelWriter(const Json& namedMaterials) : m_namedMaterials(namedMaterials)
        {
            m_gltf["asset"] = {{"version", "2.0"}, {"generator", "RenderVerseViewer"}};
        }

        void AddObject(const Json& object, const std::string& where)
        {
            CheckNames(object, where,
                       {"shape", "material", "position", "rotation", "scale", "onGround", "repeat", "jitter"});
            const std::vector<Json> shapes = ReadChoices(object, "shape", where);
            const std::vector<Json> materials = ReadChoices(object, "material", where);
            const Vec3 position = ReadVec3(object, "position", Vec3(0.0f), where);
            const Vec3 rotation = ReadVec3(object, "rotation", Vec3(0.0f), where);
            const bool onGround = ReadBool(object, "onGround", false, where);
            Vec3 scale(1.0f);
            if (object.contains("scale"))
            {
                scale = object["scale"].is_number() ? Vec3(object["scale"].get<float32>())
                                                    : ReadVec3(object["scale"], where + ".scale");
            }

            const Json repeat = object.value("repeat", Json::object());
            const std::string repeatWhere = where + ".repeat";
            CheckNames(repeat, repeatWhere, {"count", "step", "vary", "sequence"});
            const Vec3 count = ReadVec3(repeat, "count", Vec3(1.0f), repeatWhere);
            const Vec3 step = ReadVec3(repeat, "step", Vec3(1.0f), repeatWhere);
            const Json vary = repeat.value("vary", Json::object());
            const Json sequence = repeat.value("sequence", Json::object());
            if (count.x < 1.0f || count.y < 1.0f || count.z < 1.0f || count.x * count.y * count.z > 1.0e6f)
                Fail(repeatWhere + ".count", "expected between 1 and 1000000 objects");

            const Json jitter = object.value("jitter", Json::object());
            const std::string jitterWhere = where + ".jitter";
            CheckNames(jitter, jitterWhere, {"position", "yaw", "scale", "height", "seed"});
            const Vec3 jitterPosition = ReadVec3(jitter, "position", Vec3(0.0f), jitterWhere);
            const float32 jitterYaw = ReadNumber(jitter, "yaw", 0.0f, jitterWhere);
            const float32 jitterScale = ReadNumber(jitter, "scale", 0.0f, jitterWhere);
            const float32 jitterHeight = ReadNumber(jitter, "height", 0.0f, jitterWhere);
            const auto seed = static_cast<uint64>(ReadNumber(jitter, "seed", 1.0f, jitterWhere));

            const auto columns = static_cast<uint64>(count.x);
            const auto rows = static_cast<uint64>(count.y);
            const uint64 total = columns * rows * static_cast<uint64>(count.z);
            for (uint64 index = 0; index < total; ++index)
            {
                const uint64 row = index / columns;
                const uint64 layer = row / rows;
                const Vec3 cell(static_cast<float32>(index % columns), static_cast<float32>(row % rows),
                                static_cast<float32>(layer));
                Json material = Pick(materials, seed, index, 0);
                if (!vary.empty() || !sequence.empty())
                {
                    material = Resolve(material, where);
                    const float32 along = count.x > 1.0f ? cell.x / (count.x - 1.0f) : 0.0f;
                    for (const auto& [name, range] : vary.items())
                    {
                        if (!range.is_array() || range.size() != 2)
                            Fail(repeatWhere + ".vary." + name, "expected the first and the last value");
                        material[name] =
                            glm::mix(ReadNumber(range[0], repeatWhere), ReadNumber(range[1], repeatWhere), along);
                    }
                    for (const auto& [name, values] : sequence.items())
                    {
                        if (!values.is_array() || values.empty())
                            Fail(repeatWhere + ".sequence." + name, "expected a list");
                        material[name] = values[index % values.size()];
                    }
                }

                Vec3 objectScale = scale * (1.0f + jitterScale * (Random(seed, index, 1) * 2.0f - 1.0f));
                objectScale.y *= 1.0f + jitterHeight * Random(seed, index, 2);
                Vec3 objectPosition = position + (cell - (count - 1.0f) * 0.5f) * step;
                for (int axis = 0; axis < 3; ++axis)
                    objectPosition[axis] += jitterPosition[axis] * (Random(seed, index, 3 + axis) * 2.0f - 1.0f);
                if (onGround)
                    objectPosition.y += objectScale.y * 0.5f;
                Vec3 objectRotation = rotation;
                objectRotation.y += jitterYaw * (Random(seed, index, 6) * 2.0f - 1.0f);

                const Quat turn = QuatFromEuler(
                    Vec3(radians(objectRotation.x), radians(objectRotation.y), radians(objectRotation.z)));
                const std::string shape = ReadText(Pick(shapes, seed, index, 7), where + ".shape");
                m_nodes.push_back(
                    {{"mesh", GetMesh(shape, GetMaterial(material, shape == "grass", where + ".material"), where)},
                     {"translation", ToJson(objectPosition)},
                     {"rotation", Json::array({turn.x, turn.y, turn.z, turn.w})},
                     {"scale", ToJson(objectScale)}});
            }
        }

        [[nodiscard]] uint32 GetObjectCount() const { return static_cast<uint32>(m_nodes.size()); }

        /** The name contains a hash, so an unchanged scene reuses its file and two viewers never fight over one. */
        [[nodiscard]] std::filesystem::path Write(const std::filesystem::path& folder, const std::string& name)
        {
            Json roots = Json::array();
            for (size_t node = 0; node < m_nodes.size(); ++node)
                roots.push_back(node);
            m_gltf["nodes"] = std::move(m_nodes);
            m_gltf["scenes"] = Json::array({{{"nodes", std::move(roots)}}});
            m_gltf["scene"] = 0;
            m_gltf["extensionsUsed"] = m_extensions;
            if (m_extensions.empty())
                m_gltf.erase("extensionsUsed");

            const std::string binary(reinterpret_cast<const char*>(m_buffer.data()), m_buffer.size());
            Hash::SHA256Hasher hasher;
            hasher.Update(m_gltf.dump());
            hasher.Update(binary);
            const std::string stem = name + "-" + hasher.FinalizeHex().substr(0, 16);
            m_gltf["buffers"] = Json::array({{{"uri", stem + ".bin"}, {"byteLength", m_buffer.size()}}});

            const std::filesystem::path model = folder / (stem + ".gltf");
            if (std::filesystem::exists(model))
                return model;
            std::filesystem::create_directories(folder);
            // The model comes last, because its presence means that the pair can be used.
            WriteFile(folder / (stem + ".bin"), binary);
            WriteFile(model, m_gltf.dump());
            return model;
        }

    private:
        /** Other viewers may write the same file now. The content is the same, so any complete one will do. */
        static void WriteFile(const std::filesystem::path& path, const std::string& content)
        {
            std::filesystem::path partial = path;
            partial += "." + std::to_string(std::random_device{}()) + ".partial";
            {
                std::ofstream stream(partial, std::ios::binary);
                stream.write(content.data(), static_cast<std::streamsize>(content.size()));
                stream.close();
                if (!stream.good())
                    Fail(path.string(), "could not be written");
            }
            std::error_code problem;
            std::filesystem::rename(partial, path, problem);
            if (!problem)
                return;
            std::error_code ignored;
            std::filesystem::remove(partial, ignored);
            if (!std::filesystem::exists(path))
                Fail(path.string(), problem.message());
        }

        [[nodiscard]] static std::vector<Json> ReadChoices(const Json& object, const char* name,
                                                           const std::string& where)
        {
            if (!object.contains(name))
                Fail(where, std::string("needs '") + name + "'");
            const Json& value = object[name];
            if (!value.is_array())
                return {value};
            if (value.empty())
                Fail(where + "." + name, "expected at least one entry");
            return value.get<std::vector<Json>>();
        }

        [[nodiscard]] static const Json& Pick(const std::vector<Json>& choices, uint64 seed, uint64 index,
                                              uint64 channel)
        {
            const auto last = choices.size() - 1;
            return choices[std::min(
                last, static_cast<size_t>(Random(seed, index, channel) * static_cast<float32>(choices.size())))];
        }

        [[nodiscard]] Json Resolve(const Json& material, const std::string& where) const
        {
            if (!material.is_string())
                return material;
            const std::string name = material.get<std::string>();
            if (!m_namedMaterials.contains(name))
                Fail(where, "no material is called '" + name + "'");
            return m_namedMaterials[name];
        }

        /** Plants are drawn with a cutout material that shows both sides of a leaf. */
        [[nodiscard]] size_t GetMaterial(const Json& source, bool plant, const std::string& where)
        {
            const Json material = Resolve(source, where);
            const std::string key = (plant ? "plant " : "") + material.dump();
            const auto known = m_materialIndices.find(key);
            if (known != m_materialIndices.end())
                return known->second;

            CheckNames(material, where,
                       {"color", "alpha", "metallic", "roughness", "emissive", "emissiveStrength", "clearcoat",
                        "clearcoatRoughness", "specular", "ior", "transmission", "thickness", "attenuationColor",
                        "attenuationDistance", "doubleSided"});
            const Vec3 color = ReadColor(material, "color", Vec3(0.8f), where);
            const float32 alpha = ReadNumber(material, "alpha", 1.0f, where);
            Json result = {{"pbrMetallicRoughness",
                            {{"baseColorFactor", Json::array({color.x, color.y, color.z, alpha})},
                             {"metallicFactor", ReadNumber(material, "metallic", 0.0f, where)},
                             {"roughnessFactor", ReadNumber(material, "roughness", 0.5f, where)}}},
                           {"emissiveFactor", ToJson(ReadColor(material, "emissive", Vec3(0.0f), where))},
                           {"alphaMode",
                            plant              ? "MASK"
                                : alpha < 1.0f ? "BLEND"
                                               : "OPAQUE"},
                           {"doubleSided", plant || ReadBool(material, "doubleSided", false, where)}};
            const auto extend = [&](const char* extension, const char* field, const char* name)
            {
                if (!material.contains(name))
                    return;
                result["extensions"][extension][field] = ReadNumber(material[name], where + "." + name);
                m_extensions.insert(extension);
            };
            extend("KHR_materials_emissive_strength", "emissiveStrength", "emissiveStrength");
            extend("KHR_materials_clearcoat", "clearcoatFactor", "clearcoat");
            extend("KHR_materials_clearcoat", "clearcoatRoughnessFactor", "clearcoatRoughness");
            extend("KHR_materials_specular", "specularFactor", "specular");
            extend("KHR_materials_ior", "ior", "ior");
            extend("KHR_materials_transmission", "transmissionFactor", "transmission");
            extend("KHR_materials_volume", "thicknessFactor", "thickness");
            extend("KHR_materials_volume", "attenuationDistance", "attenuationDistance");
            if (material.contains("attenuationColor"))
            {
                result["extensions"]["KHR_materials_volume"]["attenuationColor"] =
                    ToJson(ReadColor(material["attenuationColor"], where + ".attenuationColor"));
                m_extensions.insert("KHR_materials_volume");
            }

            const size_t index = m_materialIndices.size();
            m_gltf["materials"].push_back(std::move(result));
            m_materialIndices.emplace(key, index);
            return index;
        }

        [[nodiscard]] size_t GetMesh(const std::string& shape, size_t material, const std::string& where)
        {
            const auto key = std::make_pair(shape, material);
            const auto known = m_meshIndices.find(key);
            if (known != m_meshIndices.end())
                return known->second;
            const Shape& geometry = GetShape(shape, where);
            const size_t index = m_meshIndices.size();
            Json attributes = {
                {"POSITION", geometry.position}, {"NORMAL", geometry.normal}, {"TEXCOORD_0", geometry.uv}};
            if (geometry.marks)
                attributes["TEXCOORD_1"] = *geometry.marks;
            m_gltf["meshes"].push_back(
                {{"primitives",
                  Json::array({{{"attributes", attributes}, {"indices", geometry.index}, {"material", material}}})}});
            m_meshIndices.emplace(key, index);
            return index;
        }

        struct Shape
        {
            size_t position = 0;
            size_t normal = 0;
            size_t uv = 0;
            size_t index = 0;
            /** Second UV set, see Wind.hlsli. */
            std::optional<size_t> marks;
        };

        /** Curved blades that grow from one spot. Each bends in the wind from its root to its tip. */
        [[nodiscard]] static Mesh::Ptr CreateGrass()
        {
            constexpr uint32 Blades = 18;
            constexpr uint32 Steps = 6;
            std::vector<Vec3> positions;
            std::vector<Vec3> normals;
            std::vector<Vec2> uvs;
            std::vector<Vec2> marks;
            std::vector<uint32> indices;
            for (uint32 blade = 0; blade < Blades; ++blade)
            {
                const auto random = [blade](uint64 channel) { return Random(7, blade, channel); };
                const float32 angle = (static_cast<float32>(blade) + random(0)) / Blades * 2.0f * glm::pi<float32>();
                const Vec3 out(std::cos(angle), 0.0f, std::sin(angle));
                const Vec3 side(-out.z, 0.0f, out.x);
                const float32 height = 0.55f + 0.45f * random(1);
                const float32 lean = 0.12f + 0.28f * random(2);
                const Vec3 root = out * (0.06f * random(3)) - Vec3(0.0f, 0.5f, 0.0f);
                const auto first = static_cast<uint32>(positions.size());
                for (uint32 step = 0; step <= Steps; ++step)
                {
                    const float32 t = static_cast<float32>(step) / Steps;
                    const Vec3 middle = root + out * (lean * t * t) + Vec3(0.0f, height * t * (1.0f - 0.15f * t), 0.0f);
                    const Vec3 along = out * (2.0f * lean * t) + Vec3(0.0f, height * (1.0f - 0.3f * t), 0.0f);
                    const Vec3 normal = normalize(cross(side, along));
                    const float32 halfWidth = 0.016f * (1.0f - t * t) + 0.0015f;
                    for (const float32 edge : {-1.0f, 1.0f})
                    {
                        positions.push_back(middle + side * (edge * halfWidth));
                        normals.push_back(normal);
                        uvs.push_back(Vec2(edge * 0.5f + 0.5f, 1.0f - t));
                        marks.push_back(Vec2(-32768.0f, t));
                    }
                    if (step < Steps)
                    {
                        const uint32 corner = first + step * 2;
                        for (const uint32 offset : {0u, 1u, 2u, 2u, 1u, 3u})
                            indices.push_back(corner + offset);
                    }
                }
            }
            auto mesh = std::make_shared<Mesh>();
            mesh->SetPositions(positions);
            mesh->SetNormals(normals);
            mesh->SetUVs(uvs);
            mesh->SetUVs(marks, VertexBufferNames::UV1);
            mesh->SetIndices(indices);
            return mesh;
        }

        /** Every shape fits a unit cube around the origin. */
        [[nodiscard]] const Shape& GetShape(const std::string& name, const std::string& where)
        {
            const auto known = m_shapes.find(name);
            if (known != m_shapes.end())
                return known->second;
            Mesh::Ptr mesh;
            if (name == "sphere")
                mesh = MeshFactory::CreateSphere(64, 32);
            else if (name == "box")
                mesh = MeshFactory::CreateCube();
            else if (name == "cylinder")
                mesh = MeshFactory::CreateCylinder(48, 1.0f);
            else if (name == "plane")
                mesh = MeshFactory::CreatePlane(1.0f, 1.0f);
            else if (name == "grass")
                mesh = CreateGrass();
            else
                Fail(where + ".shape", "expected sphere, box, cylinder, plane or grass, not '" + name + "'");

            const size_t vertexCount = mesh->GetVertexCount();
            const auto* positions =
                static_cast<const float32*>(mesh->GetAttribute(VertexBufferNames::Position)->GetData());
            const auto* normals = static_cast<const float32*>(mesh->GetAttribute(VertexBufferNames::Normal)->GetData());
            const auto* uvs = static_cast<const float32*>(mesh->GetAttribute(VertexBufferNames::UV)->GetData());
            if (mesh->GetIndexType() != IndexType::UInt32)
                Fail(where, "shape '" + name + "' does not use 32-bit indices");
            const auto* source = reinterpret_cast<const uint32*>(mesh->GetIndexData().data());
            std::vector<uint32> indices(source, source + mesh->GetIndexCount());

            // The factory does not use one winding for all shapes. glTF wants counter-clockwise front faces.
            const auto at = [](const float32* data, uint32 vertex)
            { return Vec3(data[vertex * 3], data[vertex * 3 + 1], data[vertex * 3 + 2]); };
            for (size_t corner = 0; corner + 2 < indices.size(); corner += 3)
            {
                const Vec3 origin = at(positions, indices[corner]);
                const Vec3 face =
                    cross(at(positions, indices[corner + 1]) - origin, at(positions, indices[corner + 2]) - origin);
                const Vec3 outward =
                    at(normals, indices[corner]) + at(normals, indices[corner + 1]) + at(normals, indices[corner + 2]);
                if (dot(face, outward) < 0.0f)
                    std::swap(indices[corner + 1], indices[corner + 2]);
            }

            Vec3 lower(positions[0], positions[1], positions[2]);
            Vec3 upper = lower;
            for (uint32 vertex = 0; vertex < vertexCount; ++vertex)
            {
                lower = glm::min(lower, at(positions, vertex));
                upper = glm::max(upper, at(positions, vertex));
            }
            Shape shape;
            shape.position = AddAccessor(positions, vertexCount * 12, vertexCount, "VEC3", 5126);
            m_gltf["accessors"][shape.position]["min"] = ToJson(lower);
            m_gltf["accessors"][shape.position]["max"] = ToJson(upper);
            shape.normal = AddAccessor(normals, vertexCount * 12, vertexCount, "VEC3", 5126);
            shape.uv = AddAccessor(uvs, vertexCount * 8, vertexCount, "VEC2", 5126);
            shape.index = AddAccessor(indices.data(), indices.size() * 4, indices.size(), "SCALAR", 5125);
            if (const auto* marks = mesh->GetAttribute(VertexBufferNames::UV1))
                shape.marks = AddAccessor(marks->GetData(), vertexCount * 8, vertexCount, "VEC2", 5126);
            return m_shapes.emplace(name, shape).first->second;
        }

        [[nodiscard]] size_t AddAccessor(const void* data, size_t bytes, size_t count, const char* type,
                                         int componentType)
        {
            const size_t index = m_gltf.contains("accessors") ? m_gltf["accessors"].size() : 0;
            m_gltf["bufferViews"].push_back({{"buffer", 0}, {"byteOffset", m_buffer.size()}, {"byteLength", bytes}});
            m_gltf["accessors"].push_back(
                {{"bufferView", index}, {"componentType", componentType}, {"count", count}, {"type", type}});
            const auto* first = static_cast<const uint8*>(data);
            m_buffer.insert(m_buffer.end(), first, first + bytes);
            return index;
        }

        const Json& m_namedMaterials;
        Json m_gltf;
        Json m_nodes = Json::array();
        std::vector<uint8> m_buffer;
        std::set<std::string> m_extensions;
        std::map<std::string, size_t> m_materialIndices;
        std::map<std::pair<std::string, size_t>, size_t> m_meshIndices;
        std::map<std::string, Shape> m_shapes;
    };

    [[nodiscard]] SceneLight ReadLight(const Json& node, const std::string& where)
    {
        CheckNames(node, where,
                   {"type", "position", "target", "direction", "color", "lux", "lumens", "candela", "range",
                    "innerAngle", "outerAngle", "shadows"});
        SceneLight result;
        const std::string type = ReadText(node.value("type", Json()), where + ".type");
        if (type == "sun")
            result.light.type = SceneECS::LightType::Directional;
        else if (type == "point")
            result.light.type = SceneECS::LightType::Point;
        else if (type == "spot")
            result.light.type = SceneECS::LightType::Spot;
        else
            Fail(where + ".type", "expected sun, point or spot, not '" + type + "'");

        if (node.contains("lux") + node.contains("lumens") + node.contains("candela") != 1)
            Fail(where, "needs exactly one of lux, lumens and candela");
        if (node.contains("lux") != (type == "sun"))
            Fail(where, "lux belongs to the sun, lumens and candela to the other lights");
        const char* unit = node.contains("lux") ? "lux" : node.contains("lumens") ? "lumens" : "candela";
        result.light.intensity = ReadNumber(node[unit], where + "." + unit);
        result.light.intensityUnit = node.contains("lux") ? SceneECS::LightIntensityUnit::Lux
            : node.contains("lumens")                     ? SceneECS::LightIntensityUnit::Lumen
                                                          : SceneECS::LightIntensityUnit::Candela;
        result.light.color = ReadColor(node, "color", Vec3(1.0f), where);
        result.light.range = ReadNumber(node, "range", 10.0f, where);
        result.light.innerConeRadians = radians(ReadNumber(node, "innerAngle", 20.0f, where));
        result.light.outerConeRadians = radians(ReadNumber(node, "outerAngle", 30.0f, where));
        result.light.castsShadows = ReadBool(node, "shadows", true, where);
        result.position = ReadVec3(node, "position", Vec3(0.0f), where);
        result.direction = node.contains("target") ? ReadVec3(node["target"], where + ".target") - result.position
                                                   : ReadVec3(node, "direction", Vec3(0.0f, -1.0f, 0.0f), where);
        if (length(result.direction) < 1.0e-4f)
            Fail(where, "the light has no direction");
        result.direction = normalize(result.direction);
        return result;
    }

    [[nodiscard]] SceneWater ReadWater(const Json& node, const std::string& where)
    {
        CheckNames(node, where,
                   {"position", "size", "depth", "shallowColor", "deepColor", "foamColor", "absorption", "roughness",
                    "ripples", "reflection", "refraction", "foam", "foamHeight", "waves"});
        SceneWater result;
        Water::WaterSurface& water = result.surface;
        result.position = ReadVec3(node, "position", result.position, where);
        if (node.contains("size"))
            water.size = ReadVec2(node["size"], where + ".size");
        water.depth = ReadNumber(node, "depth", water.depth, where);
        water.shallowColor = ReadColor(node, "shallowColor", water.shallowColor, where);
        water.deepColor = ReadColor(node, "deepColor", water.deepColor, where);
        water.foamColor = ReadColor(node, "foamColor", water.foamColor, where);
        water.absorption = ReadVec3(node, "absorption", water.absorption, where);
        water.roughness = ReadNumber(node, "roughness", water.roughness, where);
        water.rippleStrength = ReadNumber(node, "ripples", water.rippleStrength, where);
        water.reflection = ReadNumber(node, "reflection", water.reflection, where);
        water.refraction = ReadNumber(node, "refraction", water.refraction, where);
        water.foam = ReadNumber(node, "foam", water.foam, where);
        water.foamHeight = ReadNumber(node, "foamHeight", water.foamHeight, where);
        const Json waves = node.value("waves", Json::array());
        if (waves.size() > Water::MaxWaves)
            Fail(where + ".waves", "more than " + std::to_string(Water::MaxWaves) + " waves");
        for (const Json& wave : waves)
        {
            const std::string waveWhere = where + ".waves[" + std::to_string(water.waveCount) + "]";
            CheckNames(wave, waveWhere, {"direction", "amplitude", "length", "steepness", "speed", "phase"});
            Water::Wave& target = water.waves[water.waveCount++];
            if (wave.contains("direction"))
                target.direction = ReadVec2(wave["direction"], waveWhere + ".direction");
            target.amplitude = ReadNumber(wave, "amplitude", target.amplitude, waveWhere);
            target.length = ReadNumber(wave, "length", target.length, waveWhere);
            target.steepness = ReadNumber(wave, "steepness", target.steepness, waveWhere);
            target.speed = ReadNumber(wave, "speed", target.speed, waveWhere);
            target.phase = radians(ReadNumber(wave, "phase", 0.0f, waveWhere));
        }
        if (const std::string problem = Water::FindProblem(water); !problem.empty())
            Fail(where, problem);
        return result;
    }

    [[nodiscard]] SceneRiver ReadRiver(const Json& node, const std::string& where)
    {
        CheckNames(node, where, {"position", "yaw", "points", "speed", "color"});
        SceneRiver result;
        result.position = ReadVec3(node, "position", result.position, where);
        result.yaw = ReadNumber(node, "yaw", result.yaw, where);
        result.river.speed = ReadNumber(node, "speed", result.river.speed, where);
        result.river.color = ReadColor(node, "color", result.river.color, where);
        const Json points = node.value("points", Json::array());
        if (points.size() > Water::MaxRiverPoints)
            Fail(where + ".points", "more than " + std::to_string(Water::MaxRiverPoints) + " points");
        for (const Json& point : points)
        {
            const std::string pointWhere = where + ".points[" + std::to_string(result.river.pointCount) + "]";
            if (!point.is_array() || point.size() != 4)
                Fail(pointWhere, "expected x, y, z and half of the width");
            const auto value = [&](size_t index) { return ReadNumber(point[index], pointWhere); };
            result.river.points[result.river.pointCount++] = {.position = Vec3(value(0), value(1), value(2)),
                                                              .halfWidth = value(3)};
        }
        if (const std::string problem = Water::FindProblem(result.river); !problem.empty())
            Fail(where, problem);
        return result;
    }

    [[nodiscard]] SceneParticles ReadParticles(const Json& node, const std::string& where)
    {
        CheckNames(node, where, {"position",   "rotation",       "maxParticles",   "rate",         "lifetime",
                                 "spawnSize",  "velocity",       "velocitySpread", "acceleration", "drag",
                                 "turbulence", "turbulenceSize", "stretch",        "spin",         "sizeSpread",
                                 "stages",     "detail",         "softness",       "warmup",       "seed"});
        SceneParticles result;
        Particle::ParticleEmitter& emitter = result.emitter;
        result.position = ReadVec3(node, "position", result.position, where);
        const Vec3 degrees = ReadVec3(node, "rotation", Vec3(0.0f), where);
        result.rotation = QuatFromEuler(Vec3(radians(degrees.x), radians(degrees.y), radians(degrees.z)));
        emitter.maxParticles = static_cast<uint32>(ReadNumber(node, "maxParticles", 256.0f, where));
        emitter.rate = ReadNumber(node, "rate", emitter.rate, where);
        if (node.contains("lifetime"))
            emitter.lifetime = ReadVec2(node["lifetime"], where + ".lifetime");
        emitter.spawnSize = ReadVec3(node, "spawnSize", emitter.spawnSize, where);
        emitter.velocity = ReadVec3(node, "velocity", emitter.velocity, where);
        emitter.velocitySpread = ReadVec3(node, "velocitySpread", emitter.velocitySpread, where);
        emitter.acceleration = ReadVec3(node, "acceleration", emitter.acceleration, where);
        emitter.drag = ReadNumber(node, "drag", emitter.drag, where);
        emitter.turbulence = ReadNumber(node, "turbulence", emitter.turbulence, where);
        emitter.turbulenceSize = ReadNumber(node, "turbulenceSize", emitter.turbulenceSize, where);
        emitter.stretch = ReadNumber(node, "stretch", emitter.stretch, where);
        emitter.spin = radians(ReadNumber(node, "spin", 30.0f, where));
        emitter.sizeSpread = ReadNumber(node, "sizeSpread", emitter.sizeSpread, where);
        emitter.detail = ReadNumber(node, "detail", emitter.detail, where);
        emitter.softness = ReadNumber(node, "softness", emitter.softness, where);
        emitter.warmup = ReadNumber(node, "warmup", emitter.warmup, where);
        emitter.seed = static_cast<uint32>(ReadNumber(node, "seed", 1.0f, where));
        const Json stages = node.value("stages", Json::array());
        if (stages.empty() || stages.size() > Particle::MaxStages)
            Fail(where + ".stages", "expected 1 to " + std::to_string(Particle::MaxStages) + " stages");
        emitter.stageCount = 0;
        for (const Json& stage : stages)
        {
            const std::string stageWhere = where + ".stages[" + std::to_string(emitter.stageCount) + "]";
            CheckNames(stage, stageWhere, {"time", "size", "opacity", "color", "emission"});
            Particle::ParticleStage& target = emitter.stages[emitter.stageCount++];
            target.time = ReadNumber(stage, "time", target.time, stageWhere);
            target.size = ReadNumber(stage, "size", target.size, stageWhere);
            target.opacity = ReadNumber(stage, "opacity", target.opacity, stageWhere);
            target.color = ReadColor(stage, "color", target.color, stageWhere);
            target.emission = ReadVec3(stage, "emission", target.emission, stageWhere);
        }
        if (const std::string problem = Particle::FindProblem(emitter); !problem.empty())
            Fail(where, problem);
        return result;
    }

    /** A model is a file name, or an object that also says where it stands and what it does. */
    [[nodiscard]] SceneModel ReadModel(const Json& node, const std::filesystem::path& folder, const std::string& where)
    {
        SceneModel result;
        if (node.is_object())
        {
            CheckNames(node, where, {"file", "position", "rotation", "scale", "animation", "moveTo"});
            result.position = ReadVec3(node, "position", result.position, where);
            const Vec3 degrees = ReadVec3(node, "rotation", Vec3(0.0f), where);
            result.rotation = QuatFromEuler(Vec3(radians(degrees.x), radians(degrees.y), radians(degrees.z)));
            result.scale = Vec3(ReadNumber(node, "scale", 1.0f, where));
            if (node.contains("animation"))
                result.animation = ReadText(node["animation"], where + ".animation");
            if (node.contains("moveTo"))
            {
                const Json& move = node["moveTo"];
                CheckNames(move, where + ".moveTo", {"position", "frames"});
                result.endPosition = ReadVec3(move, "position", result.position, where + ".moveTo");
                const float32 frames = ReadNumber(move, "frames", 0.0f, where + ".moveTo");
                if (frames < 1.0f)
                    Fail(where + ".moveTo.frames", "expected at least one frame");
                result.moveFrames = static_cast<uint32>(frames);
            }
        }
        const Json& name = node.is_object() ? node.value("file", Json()) : node;
        result.file = (folder / ReadText(name, where)).lexically_normal();
        if (!std::filesystem::is_regular_file(result.file))
            Fail(where, "file not found: " + result.file.string());
        return result;
    }

    void ReadEnvironment(const Json& node, const std::filesystem::path& folder, SceneFile& scene)
    {
        const std::string where = "environment";
        CheckNames(node, where, {"hdr", "maxBrightness", "zenith", "horizon", "ground", "color"});
        if (node.contains("hdr"))
        {
            scene.environmentMaxBrightness = ReadNumber(node, "maxBrightness", 0.0f, where);
            if (node.size() != 1 + node.count("maxBrightness"))
                Fail(where, "hdr can only be combined with maxBrightness");
            scene.environment = (folder / ReadText(node["hdr"], where + ".hdr")).lexically_normal();
            if (!std::filesystem::is_regular_file(scene.environment))
                Fail(where + ".hdr", "file not found: " + scene.environment.string());
            return;
        }
        if (node.contains("maxBrightness"))
            Fail(where, "maxBrightness needs hdr");
        SceneECS::Skybox sky;
        if (node.contains("color"))
        {
            sky.mode = SceneECS::SkyboxMode::SolidColor;
            sky.solidColor = ReadColor(node["color"], where + ".color");
        }
        else
        {
            sky.mode = SceneECS::SkyboxMode::Procedural;
            sky.zenithColor = ReadColor(node, "zenith", sky.zenithColor, where);
            sky.horizonColor = ReadColor(node, "horizon", sky.horizonColor, where);
            sky.groundColor = ReadColor(node, "ground", sky.groundColor, where);
        }
        scene.sky = sky;
    }

    void ReadSettings(const Json& node, SceneFile& scene)
    {
        const std::string where = "settings";
        CheckNames(node, where,
                   {"ev100", "antialiasing", "bloom", "ambientOcclusion", "reflections", "shadowDistance", "contrast",
                    "saturation", "wind"});
        scene.postProcess.exposureSettings.manualEV100 = ReadNumber(node, "ev100", 0.0f, where);
        scene.postProcess.enableBloom = node.contains("bloom");
        scene.postProcess.bloomIntensity = ReadNumber(node, "bloom", 0.0f, where);
        scene.postProcess.ambientOcclusion.enabled = ReadBool(node, "ambientOcclusion", true, where);
        scene.postProcess.enableSSR = ReadBool(node, "reflections", false, where);
        scene.postProcess.colorGradingContrast = ReadNumber(node, "contrast", 1.0f, where);
        scene.postProcess.colorGradingSaturation = ReadNumber(node, "saturation", 1.0f, where);
        scene.shadows.maxDistance = ReadNumber(node, "shadowDistance", 60.0f, where);
        if (node.contains("wind"))
        {
            const Json& wind = node["wind"];
            const std::string windWhere = where + ".wind";
            CheckNames(wind, windWhere, {"direction", "strength"});
            if (wind.contains("direction"))
                scene.wind.direction = ReadVec2(wind["direction"], windWhere + ".direction");
            scene.wind.strength = ReadNumber(wind, "strength", 0.5f, windWhere);
            if (!IsValidRenderWindSettings(scene.wind))
                Fail(windWhere, "needs a direction and a strength from 0 to 1");
        }
        const std::string antialiasing =
            node.contains("antialiasing") ? ReadText(node["antialiasing"], where + ".antialiasing") : "taa";
        if (antialiasing == "taa")
            scene.postProcess.antiAliasingMode = RenderAntiAliasingMode::TAA;
        else if (antialiasing == "fxaa")
            scene.postProcess.antiAliasingMode = RenderAntiAliasingMode::FXAA;
        else if (antialiasing == "none")
            scene.postProcess.antiAliasingMode = RenderAntiAliasingMode::None;
        else
            Fail(where + ".antialiasing", "expected taa, fxaa or none, not '" + antialiasing + "'");
        scene.postProcess.enableVelocityOutput = antialiasing == "taa";
    }

    void ReadScene(const Json& root, const std::filesystem::path& file, const std::filesystem::path& cacheFolder,
                   SceneFile& scene)
    {
        CheckNames(root, "scene",
                   {"title", "shows", "camera", "environment", "settings", "materials", "objects", "models", "lights",
                    "water", "rivers", "particles", "captureFrame"});
        scene.title = ReadText(root.value("title", Json(file.stem().string())), "title");

        if (root.contains("camera"))
        {
            const Json& camera = root["camera"];
            CheckNames(camera, "camera", {"position", "target", "fov", "near", "far", "moveTo"});
            scene.camera.position = ReadVec3(camera, "position", scene.camera.position, "camera");
            scene.camera.target = ReadVec3(camera, "target", scene.camera.target, "camera");
            scene.camera.fovDegrees = ReadNumber(camera, "fov", scene.camera.fovDegrees, "camera");
            scene.camera.nearPlane = ReadNumber(camera, "near", scene.camera.nearPlane, "camera");
            scene.camera.farPlane = ReadNumber(camera, "far", scene.camera.farPlane, "camera");
            if (camera.contains("moveTo"))
            {
                const Json& move = camera["moveTo"];
                const std::string where = "camera.moveTo";
                CheckNames(move, where, {"position", "target", "frames"});
                scene.camera.endPosition = ReadVec3(move, "position", scene.camera.position, where);
                scene.camera.endTarget = ReadVec3(move, "target", scene.camera.target, where);
                const float32 frames = ReadNumber(move, "frames", 0.0f, where);
                if (frames < 1.0f)
                    Fail(where + ".frames", "expected at least one frame");
                scene.camera.moveFrames = static_cast<uint32>(frames);
            }
        }
        ReadEnvironment(root.value("environment", Json::object()), file.parent_path(), scene);
        ReadSettings(root.value("settings", Json::object()), scene);
        scene.captureFrame = static_cast<uint32>(ReadNumber(root, "captureFrame", 60.0f, "scene"));

        const Json lights = root.value("lights", Json::array());
        for (size_t index = 0; index < lights.size(); ++index)
            scene.lights.push_back(ReadLight(lights[index], "lights[" + std::to_string(index) + "]"));

        const Json rivers = root.value("rivers", Json::array());
        for (size_t index = 0; index < rivers.size(); ++index)
        {
            scene.rivers.push_back(ReadRiver(rivers[index], "rivers[" + std::to_string(index) + "]"));
        }
        const Json water = root.value("water", Json::array());
        for (size_t index = 0; index < water.size(); ++index)
            scene.water.push_back(ReadWater(water[index], "water[" + std::to_string(index) + "]"));

        const Json particles = root.value("particles", Json::array());
        for (size_t index = 0; index < particles.size(); ++index)
            scene.particles.push_back(ReadParticles(particles[index], "particles[" + std::to_string(index) + "]"));

        const Json materials = root.value("materials", Json::object());
        const Json objects = root.value("objects", Json::array());
        if (!objects.empty())
        {
            ModelWriter writer(materials);
            for (size_t index = 0; index < objects.size(); ++index)
                writer.AddObject(objects[index], "objects[" + std::to_string(index) + "]");
            scene.objectCount = writer.GetObjectCount();
            scene.models.push_back({.file = writer.Write(cacheFolder, file.stem().string())});
        }
        const Json models = root.value("models", Json::array());
        for (size_t index = 0; index < models.size(); ++index)
            scene.models.push_back(
                ReadModel(models[index], file.parent_path(), "models[" + std::to_string(index) + "]"));
        if (scene.models.empty())
            Fail("scene", "needs objects or models");
    }
} // namespace

bool LoadSceneFile(const std::filesystem::path& file, const std::filesystem::path& cacheFolder, SceneFile& scene,
                   std::string& error)
{
    try
    {
        std::ifstream stream(file, std::ios::binary);
        if (!stream)
            Fail(file.string(), "could not be opened");
        SceneFile result;
        ReadScene(Json::parse(stream), std::filesystem::absolute(file), std::filesystem::absolute(cacheFolder), result);
        scene = std::move(result);
        return true;
    }
    catch (const std::exception& exception)
    {
        error = file.filename().string() + ": " + exception.what();
        return false;
    }
}
} // namespace RVX::Viewer
