#pragma once

#include "../RockProxy.h"

#include <array>
#include <span>
#include <vector>

namespace RVX::Test::Proxy16
{
    using Position = std::array<float, 3>;

    // Each block is independently indexed from zero. The immutable VB/IBs
    // are shared by the indexed depth pass and hardware occlusion test.
    struct Block
    {
        uint32 mesh = 0;
        uint32 part = 0;
        std::vector<Position> positions;
        std::vector<uint32> indices;
        std::vector<uint32> sourceTriangles;
        RHIBufferRef vertices;
        RHIBufferRef elements;
    };

    struct Geometry
    {
        bool narrow = false;
        std::vector<Block> blocks;
        std::vector<RockProxy::Instance> instances;
        std::array<float, 16> current{};
        std::array<float, 16> previous{};
    };
}
