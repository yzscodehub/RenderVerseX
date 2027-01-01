#pragma once

#include "Core/Types.h"

#include <array>

namespace RVX::Resource
{
    // Shared directory metadata. firstTriangle addresses companion order,
    // while the payload identifies the original mesh-local ordinals.
    struct VirtualGeometryCluster
    {
        uint32 meshIndex = 0;
        uint32 sectionIndex = 0;
        uint32 materialId = 0;
        uint32 firstTriangle = 0;
        uint32 triangleCount = 0;
        std::array<float, 3> boundsMin{};
        std::array<float, 3> boundsMax{};
    };
}
