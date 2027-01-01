#pragma once

#include "Core/Hash/SHA256.h"
#include "Core/Log.h"
#include "RayTracing/SceneGIReplayInspection.h"
#include "RenderContracts/RenderFrameTypes.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace RVX::SceneGIAdaptive
{
    struct PairEvidence
    {
        std::vector<uint8> payload;
        std::string unchanged;
    };

    namespace PairDetail
    {
        inline constexpr size_t RVX_RECORD_BYTES = 36;
        inline constexpr size_t RVX_TILE_BYTES = 32;

        [[nodiscard]] inline uint32 Word(const uint8* p)
        {
            return SceneGIReplay::Detail::ReadHalf(p) | (SceneGIReplay::Detail::ReadHalf(p + 2) << 16u);
        }

        // The shader records the donor diagonal in bit 16+q. The independent
        // map reader also checks its rotation against the actual frame seed.
        [[nodiscard]] inline bool ExtractTile(const uint8* tile, uint32 tileId, uint32 columns, uint32 rows,
                                              uint8* band, size_t rowBytes, std::vector<uint8>& payload)
        {
            const uint64 fallback = Word(tile) | (uint64{Word(tile + 4)} << 32u);
            const uint64 valid = (0x0101010101010101ull * ((1u << columns) - 1u)) >> (8u * (8u - rows));
            if (fallback & ~valid) return false;
            const uint32 decisions = Word(tile + 24);
            const uint32 masks = Word(tile + 28);
            for (uint32 q = 0; q < 16; ++q)
            {
                const uint32 x = 2 * (q % 4), y = 2 * (q / 4);
                const bool full = columns == 8 && rows == 8 && ((fallback >> (8 * y + x)) & 0x303u) == 0x303u;
                const uint32 reason = (tile[16 + q / 2] >> (4 * (q % 2))) & 15u;
                const uint32 decision = (decisions >> (2 * q)) & 3u;
                const bool masked = (masks & (1u << q)) != 0;
                const uint32 diagonal = (masks >> (16 + q)) & 1u;
                if (reason > 6 || (reason != 0) != full || (reason >= 5) != (decision != 0) ||
                    (masked && (!full || reason == 2)) || (decision && masked != (reason == 6)) ||
                    (!decision && diagonal))
                    return false;
                if (decision != 3) continue;

                const uint32 id = tileId * 16 + q;
                for (uint32 shift = 0; shift < 32; shift += 8)
                    payload.push_back(static_cast<uint8>(id >> shift));
                // Preserve the original binary16 encodings, including signed
                // zero and subnormals. Only the private hash copy is redacted.
                for (uint32 i = 0; i < 4; ++i)
                {
                    const uint32 dx = i & 1u, dy = i >> 1u;
                    auto* pixel = band + (y + dy) * rowBytes + (x + dx) * 8;
                    const auto alpha = SceneGIReplay::Detail::ReadHalf(pixel + 6);
                    if (alpha != 0x3c00u || !SceneGIReplay::Detail::ValidIncident(pixel, alpha)) return false;
                    payload.insert(payload.end(), pixel, pixel + 8);
                    if ((dx ^ dy) != diagonal) std::memset(pixel, 0, 8);
                }
            }
            return true;
        }
    }

    // Called only after InspectPlane has accepted the complete colour request.
    // Traverse tiles in packet order, then hash each strip in raster order.
    [[nodiscard]] inline bool ExtractPairs(const uint8* pixels, uint64 byteCount, uint32 width, uint32 height,
                                           uint32 pitch, std::span<const uint8> decisions,
                                           uint32 expectedSafeQuads, PairEvidence& result)
    try
    {
        result = {};
        if (!SceneGIReplay::Detail::FitsPlane(pixels, byteCount, width, height, pitch)) return false;
        const uint64 tilesX = (uint64{width} + 7) / 8, tilesY = (uint64{height} + 7) / 8;
        const uint64 tileCount = tilesX * tilesY;
        if (tileCount * 16 > (uint64{1} << 32) || decisions.size() != tileCount * PairDetail::RVX_TILE_BYTES ||
            expectedSafeQuads > uint64{width / 8} * (height / 8) * 16)
            return false;
        PairEvidence pending;
        const uint64 packetBytes = uint64{expectedSafeQuads} * PairDetail::RVX_RECORD_BYTES;
        if (packetBytes > pending.payload.max_size()) return false;
        pending.payload.reserve(static_cast<size_t>(packetBytes));
        const size_t rowBytes = size_t{width} * 8;
        std::vector<uint8> band(rowBytes * (std::min)(height, 8u));
        Hash::SHA256Hasher hash;
        for (uint32 ty = 0; ty < tilesY; ++ty)
        {
            const uint32 rows = (std::min)(height - ty * 8, 8u);
            for (uint32 y = 0; y < rows; ++y)
                std::memcpy(band.data() + y * rowBytes, pixels + size_t{ty * 8 + y} * pitch, rowBytes);
            for (uint32 tx = 0; tx < tilesX; ++tx)
            {
                const auto tile = static_cast<uint32>(ty * tilesX + tx);
                const uint32 columns = (std::min)(width - tx * 8, 8u);
                if (!PairDetail::ExtractTile(decisions.data() + tile * PairDetail::RVX_TILE_BYTES, tile,
                        columns, rows, band.data() + size_t{tx} * 64, rowBytes, pending.payload) ||
                    pending.payload.size() > packetBytes)
                    return false;
            }
            hash.Update(band.data(), rowBytes * rows);
        }
        if (pending.payload.size() != packetBytes) return false;
        pending.unchanged = hash.FinalizeHex();
        result = std::move(pending);
        return true;
    }
    catch (const std::bad_alloc&)
    {
        return false;
    }
    catch (const std::length_error&)
    {
        return false;
    }

    namespace PairDetail
    {
        template<class Emit>
        inline void EmitLines(const PairEvidence& pairs, uint64 frame, uint64 request,
                              RenderSceneGIAdaptiveMode mode, Emit&& emit)
        {
            using Mode = RenderSceneGIAdaptiveMode;
            if (!frame || !request || (mode != Mode::Observe && mode != Mode::Reuse) ||
                pairs.payload.size() % RVX_RECORD_BYTES || pairs.unchanged.size() != 64)
                return;
            const auto identity = " frame=" + std::to_string(frame) + " request=" + std::to_string(request);
            constexpr size_t blockBytes = 32 * RVX_RECORD_BYTES;
            constexpr char hex[] = "0123456789abcdef";
            for (size_t first = 0; first < pairs.payload.size(); first += blockBytes)
            {
                const size_t bytes = (std::min)(blockBytes, pairs.payload.size() - first);
                auto line = "RVX_GI_QUAD_INPUTS" + identity + " first=" + std::to_string(first / RVX_RECORD_BYTES) + " data=";
                line.reserve(line.size() + bytes * 2);
                for (size_t i = 0; i < bytes; ++i)
                {
                    const uint8 byte = pairs.payload[first + i];
                    line.push_back(hex[byte >> 4]);
                    line.push_back(hex[byte & 15]);
                }
                emit(line);
            }
            const auto digest = Hash::ComputeSHA256(pairs.payload.data(), pairs.payload.size());
            emit("RVX_GI_QUAD_SUMMARY" + identity + " mode=" + GetRenderSceneGIAdaptiveModeName(mode) +
                 " count=" + std::to_string(pairs.payload.size() / RVX_RECORD_BYTES) +
                 " unchanged=" + pairs.unchanged + " pairs=" + Hash::FormatSHA256Digest(digest));
        }
    }

    inline void LogPairs(const PairEvidence& pairs, uint64 frame, uint64 request, RenderSceneGIAdaptiveMode mode)
    {
        PairDetail::EmitLines(pairs, frame, request, mode, [](const std::string& line)
        {
            RVX_RENDER_INFO("{}", line);
        });
    }
} // namespace RVX::SceneGIAdaptive
