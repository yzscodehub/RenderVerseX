#pragma once

#include "Core/Types.h"
#include "RHI/RHIDefinitions.h"

#include <array>
#include <vector>

namespace RVX
{
    // Physical storage order, in the rows returned by the RHI. No color
    // conversion, channel permutation, vertical flip or row padding.
    struct RenderDisplayCapture
    {
        uint64 frameSequence = 0;
        uint64 requestId = 0;
        uint64 exposureIdentity = 0;
        uint32 width = 0;
        uint32 height = 0;
        RHIFormat outputFormat = RHIFormat::Unknown;
        std::array<uint32, 12> exposureWords{};
        std::vector<uint8> hdrRGBA16F;
        std::vector<uint8> toneBytes;
    };
}
