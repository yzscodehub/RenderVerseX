#pragma once

#include "Common/VirtualGeometryNative.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <vector>

namespace RVX::Test::Visibility
{
    // Only the winning clipped primitive may replace a resolved pixel.
    // The hardware derivatives need the full helper quad before discard.
    inline constexpr const char* RVX_CLIP_REPAIR = R"(
        Attachments PSClipRepair(Reference input)
        {
            const float4 gradients = float4(ddx_fine(input.uv), ddy_fine(input.uv));
            const uint word = VisibilityIDs.Load(int3(uint2(input.position.xy), 0));
            if (word != ((730u << 22u) | input.id))
                discard;
            return Surface(input.id, input.material, input.normal, input.uv,
                           input.currentClip, input.clipDelta, gradients);
        }
    )";

    struct ClipRepair
    {
        RHIBufferRef indices;
        uint32 indexCount = 0;
        uint32 recordedDraws = 0;
    };

    // Workload validation guarantees complete source triangles and valid
    // original indices. Classify each transformed vertex once in clip space.
    inline std::vector<uint32> ClipCorners(const VirtualGeometryNative::Workload& work)
    {
        struct Flags
        {
            uint32 outside = 0;
            bool nearOrFar = false;
        };
        std::vector<Flags> flags(work.positions.size());
        for (size_t i = 0; i < flags.size(); ++i)
        {
            const auto& p = work.positions[i];
            std::array<double, 4> clip{};
            double scale = 0;
            for (size_t row = 0; row < 4; ++row)
            {
                const float* m = work.clipRows.data() + row*4;
                const double a = double(m[0])*p[0], b = double(m[1])*p[1], c = double(m[2])*p[2];
                clip[row] = a + b + c + m[3];
                scale = (std::max)(scale, std::abs(a) + std::abs(b) + std::abs(c) + std::abs(double(m[3])));
            }
            // Allow float32 rounding in both projected coordinates of a
            // plane test, including cancellation in the original dot products.
            const double margin = 16.0 * std::numeric_limits<float>::epsilon() * scale;
            const auto [x,y,z,w] = clip;
            const std::array<double, 6> distance{z, w-z, w+x, w-x, w+y, w-y};
            flags[i].nearOrFar = z <= margin || w-z <= margin;
            for (uint32 plane = 0; plane < distance.size(); ++plane)
                if (distance[plane] < -margin)
                    flags[i].outside |= 1u << plane;
        }

        std::vector<uint32> corners;
        for (uint32 first = 0; first < work.original.size(); first += 3)
        {
            const auto& a = flags[work.original[first]];
            const auto& b = flags[work.original[first+1]];
            const auto& c = flags[work.original[first+2]];
            if (!(a.nearOrFar || b.nearOrFar || c.nearOrFar) || (a.outside & b.outside & c.outside))
                continue;
            // VSReference indexes the original IB by SV_VertexID. Its input
            // must be the three original corner offsets, not mesh vertex IDs.
            corners.insert(corners.end(), {first, first+1, first+2});
        }
        return corners;
    }
}
