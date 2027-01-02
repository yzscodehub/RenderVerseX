#pragma once

#include "Core/Hash/SHA256.h"
#include "Core/Log.h"
#include "RayTracing/SceneGIAdaptiveHistory.h"
#include "RayTracing/SceneGIAdaptivePairs.h"
#include "RayTracing/SceneGICaptureRequest.h"
#include "RayTracing/SceneGIReplay.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <new>
#include <optional>
#include <string>
#include <vector>

namespace RVX::SceneGIAdaptive
{
    inline constexpr uint32 RVX_TAG = 0x41445031u;
    using Mode = RenderSceneGIAdaptiveMode;

    // The 320-byte counter prefix belongs to the submitted dispatch.
    // Only an explicit colour request has the additional per-tile witness.
    struct Observation final
    {
        Recording guide;
        Mode mode = Mode::Disabled;
        bool presentationResolved = false;
        bool presented = false;
        uint64 request = 0;
        uint64 tick = 0;
        SceneGIReplay::Capture::Irradiance image;
        std::optional<RenderSceneGIAdaptiveStats> stats;
        std::vector<uint8> decisions;

        [[nodiscard]] std::array<uint32, 4> Constants() const noexcept
        {
            return {RVX_TAG, static_cast<uint32>(mode), static_cast<uint32>(guide.sourceFrame),
                    static_cast<uint32>(guide.sourceFrame >> 32u)};
        }

        [[nodiscard]] bool Decode(const uint8* bytes, uint64 size, uint64 sequence)
        try
        {
            using namespace SceneGIReplay;
            if (!presented || !bytes || size < RVX_ADAPTIVE_HEADER_BYTES ||
                (size - RVX_ADAPTIVE_HEADER_BYTES) % RVX_ADAPTIVE_TILE_BYTES ||
                (size > RVX_ADAPTIVE_HEADER_BYTES) != bool(request)) return false;
            std::array<uint32, 32> header{};
            static_assert(192u + sizeof(header) == RVX_ADAPTIVE_HEADER_BYTES);
            std::memcpy(header.data(), bytes + 192u, sizeof(header));
            const auto expected = Constants();
            if (!std::equal(expected.begin(), expected.end(), header.begin()) ||
                std::any_of(header.begin()+19, header.end(), [](uint32 v) { return v != 0u; }))
                return false;
            RenderSceneGIAdaptiveStats decoded{mode, guide.sourceFrame,
                header[4], header[5], header[6], header[7], header[8], header[9], header[10],
                header[11], header[12], header[13], header[14], header[15], header[16], header[17], header[18]};
            if (!decoded.MatchesFrame(sequence)) return false;
            if (request) decisions.assign(bytes + RVX_ADAPTIVE_HEADER_BYTES, bytes + size);
            stats = decoded;
            return true;
        }
        catch (const std::bad_alloc&)
        {
            return false;
        }

        [[nodiscard]] bool Report(uint64 frame, uint32 seed, uint32 receivers) const
        try
        {
            if (!stats) return false;
            if (!request) return true;
            std::string raw;
            PairEvidence pairs;
            const auto inspect = [&](const uint8* pixels, uint64 size, uint32 width, uint32 height, uint32 pitch)
            {
                return ExtractPairs(pixels, size, width, height, pitch, decisions, stats->safeQuads, pairs);
            };
            if (decisions.empty() || !image.Inspect(receivers, raw, inspect)) return false;
            LogPairs(pairs, frame, request, mode);

            // Store the original plan and decision digests independently.
            // Use bounded text blocks on the existing sample log stream.
            constexpr size_t stride = SceneGIReplay::RVX_ADAPTIVE_TILE_BYTES;
            constexpr size_t block = stride * 64u;
            static constexpr char hex[] = "0123456789abcdef";
            Hash::SHA256Hasher plan;
            std::string encoded;
            encoded.reserve(2u * block);
            for (size_t first = 0; first < decisions.size(); first += block)
            {
                const auto n = (std::min)(block, decisions.size() - first);
                for (size_t i = 0; i < n; i += stride)
                    plan.Update(decisions.data() + first + i, 16u);
                encoded.clear();
                for (size_t i = 0; i < n; ++i)
                {
                    const auto byte = decisions[first + i];
                    encoded.push_back(hex[byte >> 4u]);
                    encoded.push_back(hex[byte & 15u]);
                }
                RVX_RENDER_INFO("RVX_GI_ADAPTIVE_TILES frame={} request={} first={} data={}",
                                frame, request, first / stride, encoded);
            }
            const auto map = Hash::FormatSHA256Digest(Hash::ComputeSHA256(decisions.data(), decisions.size()));
            RVX_RENDER_INFO("RVX_GI_ADAPTIVE_RESULT frame={} request={} tick={} seed={} mode={} previous={} "
                            "raw={} plan={} map={}", frame, request, tick, seed, GetRenderSceneGIAdaptiveModeName(mode),
                            guide.sourceFrame, raw, plan.FinalizeHex(), map);
            return true;
        }
        catch (const std::bad_alloc&)
        {
            return false;
        }
    };
}
