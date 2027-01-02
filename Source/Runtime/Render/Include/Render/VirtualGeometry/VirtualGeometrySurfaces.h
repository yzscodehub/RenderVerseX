#pragma once

#include "Core/Hash/SHA256.h"
#include "Core/Types.h"

#include <array>

namespace RVX
{
    struct VirtualGeometrySurfaces
    {
        uint64 frameSequence = 0;
        uint64 requestId = 0;
        uint32 width = 0;
        uint32 height = 0;
        // Raw storage bytes in row order, without pitch or inter-plane padding.
        // GBuffer0 (sRGB), GBuffer1, GBuffer2, GBuffer3, device D32, velocity.
        std::array<Hash::SHA256Digest, 6> digests{};
    };
}
