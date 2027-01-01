#pragma once

#include "Core/MathTypes.h"
#include "Core/Types.h"
#include "RenderContracts/RenderMaterial.h"

#include <array>
#include <filesystem>
#include <string>
#include <vector>

namespace RVX::Reference
{
    struct Vertex
    {
        Vec3 position{};
        Vec3 normal{};
        Vec2 uv{};
    };

    struct Triangle
    {
        std::array<Vertex, 3> v{};
        uint32 material = 0;
        uint32 mesh = 0;
    };

    struct Ray
    {
        Vec3 origin{};
        Vec3 direction{};
        float tMin = 0.00001f;
        float tMax = 1.0e6f;
    };

    struct Hit
    {
        uint32 triangle = ~0u;
        float t = 1.0e6f;
        float u = 0;
        float v = 0;
    };

    struct Texture
    {
        uint32 width = 0;
        uint32 height = 0;
        std::vector<Vec4> linear;
    };

    struct Material
    {
        MaterialSourceData params{};
        int32 baseTexture = -1;
    };

    struct Scene
    {
        std::vector<Triangle> triangles;
        std::vector<Material> materials;
        std::vector<Texture> textures;
    };

    // Load the issued room snapshot only. Throw on unsupported inputs.
    Scene LoadRoom(const std::filesystem::path& package);
    void TestRoom();
}
