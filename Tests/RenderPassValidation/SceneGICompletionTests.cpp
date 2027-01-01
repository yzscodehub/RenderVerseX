#include "Features/DiffuseGIFeatureAdapter.h"
#include "RayTracing/DiffuseGICompletion.h"
#include "RayTracing/SceneGIAdaptivePairs.h"
#include "RayTracing/SceneGICounters.h"
#include "RayTracing/SceneGILights.h"
#include "RayTracing/SceneGIReplayInspection.h"
#include "RayTracing/SceneGITraceBands.h"
#include "RenderContracts/RenderFrameValidation.h"
#include "Renderer/SceneDrawPreparation.h"

#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace RVX
{
    namespace
    {
        constexpr uint64 Frame = (uint64{5} << 32u) + 71u;

        TEST(SceneGIReplayValidation, AdaptivePairsPreserveHalfBitsAndHashOnlyUnchangedPixels)
        {
            using namespace SceneGIAdaptive;
            constexpr uint32 width = 17, height = 49, row = width * 8, pitch = row + 3;
            std::array<uint8, (height - 1) * pitch + row> image{};
            image.fill(0xd7); // Odd pitch, nonzero padding and no trailing padding.
            for (uint32 y = 0; y < height; ++y)
            for (uint32 x = 0; x < width; ++x)
            {
                const std::array<uint8, 8> pixel{uint8(x), 0x30, uint8(y), 0x34, 0, 0, 0, 0x3c};
                std::memcpy(image.data() + y * pitch + x * 8, pixel.data(), 8);
            }
            // TL of the first packet includes max finite, a subnormal and -0.
            constexpr std::array<uint8, 8> extreme{0xff, 0x7b, 1, 0, 0, 0x80, 0, 0x3c};
            std::memcpy(image.data() + 6 * pitch + 6 * 8, extreme.data(), 8);
            const auto original = image;
            std::array<uint8, 21 * 32> map{};
            for (uint32 tile : {0u, 16u})
            {
                auto* t = map.data() + 32 * tile;
                t[6] = t[7] = 0xc0; // q15: bits 54,55,62,63
                t[23] = 0x50;
                t[27] = 0xc0;
            }
            auto* t = map.data() + 32;
            t[0] = t[1] = 3; // q0 masked, TR/BL donors
            t[16] = 6;
            t[24] = 3;
            t[28] = t[30] = 1;
            PairEvidence pairs;
            const auto extract = [&] { return ExtractPairs(image.data(), image.size(), width, height, pitch, map, 3, pairs); };
            ASSERT_TRUE(extract());
            ASSERT_EQ(image, original);

            // Tile order differs from raster order. The last id, 271, also
            // distinguishes a little-endian uint32 from a one-byte id.
            std::vector<uint8> packet;
            const auto append = [&](uint32 x, uint32 y)
            {
                const auto* start = image.data() + y * pitch + x * 8;
                packet.insert(packet.end(), start, start + 16);
                packet.insert(packet.end(), start + pitch, start + pitch + 16);
            };
            packet.insert(packet.end(), {15, 0, 0, 0});
            append(6, 6);
            packet.insert(packet.end(), {16, 0, 0, 0});
            append(8, 0);
            packet.insert(packet.end(), {15, 1, 0, 0});
            append(14, 46);
            EXPECT_EQ(pairs.payload, packet);
            std::array<uint8, row * height> compact{};
            for (uint32 y = 0; y < height; ++y)
                std::memcpy(compact.data() + row * y, image.data() + pitch * y, row);
            for (uint32 i : {6 * width + 7, 7 * width + 6, 8u, width + 9, 46 * width + 15, 47 * width + 14})
                std::memset(compact.data() + i * 8, 0, 8);
            const auto expected = Hash::FormatSHA256Digest(Hash::ComputeSHA256(compact.data(), compact.size()));
            EXPECT_EQ(pairs.unchanged, expected);

            image[row] ^= 0xffu;
            ASSERT_TRUE(extract());
            EXPECT_EQ(pairs.payload, packet);
            EXPECT_EQ(pairs.unchanged, expected);
            image[8 * 8] ^= 1u; // TL of q0 is omitted, but still present in the packet.
            ASSERT_TRUE(extract());
            EXPECT_NE(pairs.payload, packet);
            EXPECT_EQ(pairs.unchanged, expected);
            image[9 * 8] ^= 1u; // TR is an observed donor.
            ASSERT_TRUE(extract());
            EXPECT_NE(pairs.unchanged, expected);
            image = original;
            image[image.size() - 8] ^= 1u; // Even a non-group pixel in a partial tile is hashed.
            ASSERT_TRUE(extract());
            EXPECT_EQ(pairs.payload, packet);
            EXPECT_NE(pairs.unchanged, expected);
        }

        TEST(SceneGIReplayValidation, AdaptivePairsRejectMalformedMapFootprintOrIncidentWithoutPartialEvidence)
        {
            using namespace SceneGIAdaptive;
            std::array<uint8, 8 * 8 * 8> image{};
            for (uint32 i = 0; i < 64; ++i) image[8 * i + 7] = 0x3c;
            std::array<uint8, 32> map{};
            map[0] = map[1] = 3;
            map[6] = map[7] = 0xc0;
            map[16] = 5;
            map[23] = 0x60;
            map[24] = 3;
            map[27] = 0xc0;
            map[29] = map[31] = 0x80;
            PairEvidence pairs;
            ASSERT_TRUE(ExtractPairs(image.data(), image.size(), 8, 8, 64, map, 2, pairs));
            const auto reject = [&](const uint8* data, uint64 bytes, uint32 w, uint32 h, uint32 pitch,
                                    std::span<const uint8> decisions, uint32 expected)
            {
                pairs = {{1, 2, 3}, "stale"};
                EXPECT_FALSE(ExtractPairs(data, bytes, w, h, pitch, decisions, expected, pairs));
                EXPECT_TRUE(pairs.payload.empty());
                EXPECT_TRUE(pairs.unchanged.empty());
            };
            reject(nullptr, 512, 8, 8, 64, map, 2);
            reject(image.data(), 511, 8, 8, 64, map, 2);
            reject(image.data(), 512, 8, 8, 63, map, 2);
            reject(image.data(), 512, 0, 8, 64, map, 2);
            reject(image.data(), 512, 8, 0, 64, map, 2);
            reject(image.data(), 512, 7, 8, 64, map, 2);
            reject(image.data(), 512, 8, 7, 64, map, 2);
            reject(image.data(), 512, 65536, 65536, 65536 * 8, map, 2);
            reject(image.data(), 512, 8, 8, 64, std::span<const uint8>(map).first(31), 2);
            reject(image.data(), 512, 8, 8, 64, std::array<uint8, 64>{}, 2);
            std::array<uint8, 9 * 8 * 8> edge{};
            std::array<uint8, 64> clipped{};
            clipped[32] = 2; // Claimed x=9 lies outside the final one-column tile.
            reject(edge.data(), edge.size(), 9, 8, 72, clipped, 0);
            for (uint32 count : {0u, 1u, 3u, 0xffffffffu}) reject(image.data(), 512, 8, 8, 64, map, count);
            for (const auto [byte, bits] : std::array<std::array<uint8, 2>, 9>{{
                    {7, 0x40}, {23, 0}, {23, 0x70}, {23, 0x10}, {27, 0}, {27, 0x80},
                    {29, 0}, {28, 1}, {30, 2}}})
            {
                SCOPED_TRACE(uint32(byte));
                auto bad = map;
                bad[byte] = bits;
                reject(image.data(), 512, 8, 8, 64, bad, 2);
            }
            // q0 was already collected when q15 fails. Check donors and
            // targets alike. Neither the partial packet nor a hash may escape.
            for (uint32 pixel : {54u, 55u, 62u, 63u})
            for (uint32 field : {0x00008001u, 0x00017c00u, 0x00027e01u, 0x00030000u, 0x00033800u, 0x0003bc00u})
            {
                auto bad = image;
                const auto offset = pixel * 8 + 2 * (field >> 16);
                bad[offset] = uint8(field);
                bad[offset + 1] = uint8(field >> 8);
                reject(bad.data(), bad.size(), 8, 8, 64, map, 2);
            }
        }

        TEST(SceneGIReplayValidation, AdaptivePairBlocksUseRecordOffsetsAndColdFramesOnlyEmitSummary)
        {
            using namespace SceneGIAdaptive;
            using Mode = RenderSceneGIAdaptiveMode;
            constexpr uint32 width = 24, height = 8;
            std::array<uint8, width * height * 8> image{};
            for (uint32 i = 0; i < width * height; ++i) image[i * 8 + 7] = 0x3c;
            std::array<uint8, 96> map{};
            for (uint32 tile : {0u, 1u})
            {
                auto* t = map.data() + tile * 32;
                std::memset(t, 0xff, 8);
                std::memset(t + 16, 0x55, 8);
                std::memset(t + 24, 0xff, 4);
            }
            map[64 + 6] = map[64 + 7] = 0xc0;
            map[64 + 23] = 0x50;
            map[64 + 27] = 0xc0;
            PairEvidence pairs;
            ASSERT_TRUE(ExtractPairs(image.data(), image.size(), width, height, width * 8, map, 33, pairs));
            std::vector<std::string> lines;
            const auto emit = [&](const std::string& line) { lines.push_back(line); };
            PairDetail::EmitLines(pairs, Frame, 3, Mode::Reuse, emit);
            ASSERT_EQ(lines.size(), 3u);
            const std::string identity = " frame=" + std::to_string(Frame) + " request=3";
            const auto first = "RVX_GI_QUAD_INPUTS" + identity + " first=0 data=";
            EXPECT_TRUE(lines[0].starts_with(first + "00000000"));
            EXPECT_EQ(lines[0].size(), first.size() + 32 * 36 * 2);
            const std::string black = "000000000000003c";
            EXPECT_EQ(lines[1], "RVX_GI_QUAD_INPUTS" + identity + " first=32 data=2f000000" +
                                black + black + black + black);
            EXPECT_EQ(lines[2], "RVX_GI_QUAD_SUMMARY" + identity + " mode=reuse count=33 unchanged=" +
                                pairs.unchanged + " pairs=" +
                                Hash::FormatSHA256Digest(Hash::ComputeSHA256(pairs.payload.data(), pairs.payload.size())));
            // Cold history can reject fully covered groups without producing
            // any eligible pairs. Neither contact nor variance supplies a pair.
            map.fill(0);
            map[0] = map[1] = 3;
            map[16] = 4;
            for (uint32 decision : {0u, 1u, 2u})
            {
                map[16] = decision ? 5 : 4;
                map[24] = uint8(decision);
                ASSERT_TRUE(ExtractPairs(image.data(), image.size(), width, height, width * 8, map, 0, pairs));
                EXPECT_TRUE(pairs.payload.empty());
                const auto raw = Hash::FormatSHA256Digest(Hash::ComputeSHA256(image.data(), image.size()));
                EXPECT_EQ(pairs.unchanged, raw);
                lines.clear();
                PairDetail::EmitLines(pairs, Frame, 3, Mode::Observe, emit);
                ASSERT_EQ(lines.size(), 1u);
                EXPECT_EQ(lines[0], "RVX_GI_QUAD_SUMMARY" + identity + " mode=observe count=0 unchanged=" + raw +
                    " pairs=e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
            }
        }

        TEST(SceneGIReplayValidation, AttachmentHashSkipsPaddingForBothPixelWidths)
        {
            using namespace SceneGIReplay;
            constexpr std::array<uint8, 17> data{1, 2, 3, 4, 5, 6, 7, 8, 99, 9, 10, 11, 12, 13, 14, 15, 16};
            constexpr std::array<uint8, 16> compact{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
            const auto expected = Hash::FormatSHA256Digest(Hash::ComputeSHA256(compact.data(), compact.size()));
            std::string hash;
            for (uint32 bytes : {4u, 8u})
            {
                ASSERT_TRUE(HashAttachment(data.data(), data.size(), 8u / bytes, 2, 9, bytes, hash));
                EXPECT_EQ(hash, expected);
            }
            ASSERT_TRUE(HashPlane(data.data(), data.size(), 1, 2, 9, hash));
            EXPECT_EQ(hash, expected);
            for (uint32 bytes : {0u, 1u, 2u, 3u, 5u, 6u, 7u, 16u})
            {
                hash = "stale";
                EXPECT_FALSE(HashAttachment(data.data(), data.size(), 1, 1, 16, bytes, hash));
                EXPECT_TRUE(hash.empty());
            }
        }

        TEST(SceneGIReplayValidation, PartitionIgnoresRenumberingButDetectsSplitsMergesAndBackground)
        {
            using namespace SceneGIReplay;
            // Synthetic equal zero labels exercise the receiver mask alone.
            // The actual descriptor table reserves slot zero for the sentinel.
            constexpr std::array<uint8, 25> original{
                0, 0, 0, 0,   0, 0, 0, 1,   0, 0, 0, 0,   88,
                0, 0, 0, 0,   0, 0, 0, 1,   254, 255, 255, 255};
            constexpr std::array<uint8, 24> canonical{
                255, 255, 255, 255,   0, 0, 0, 0,   1, 0, 0, 0,
                1, 0, 0, 0,           0, 0, 0, 0,   2, 0, 0, 0};
            std::array<uint8, 50> response{};
            for (uint32 offset : {15u, 23u, 33u, 41u, 49u}) response[offset] = 0x3cu;
            const auto expected = Hash::FormatSHA256Digest(Hash::ComputeSHA256(canonical.data(), canonical.size()));
            const auto partition = [&response](const auto& data)
            {
                std::string hash;
                EXPECT_TRUE(HashMaterialPartition(data.data(), data.size(), 3, 2, 13,
                                                  response.data(), response.size(), 26, hash));
                return hash;
            };
            EXPECT_EQ(partition(original), expected);
            auto renamed = original;
            renamed[4] = renamed[17] = 7;
            renamed[8] = renamed[13] = 42;
            renamed[12] = 0;
            response[24] = 42;
            EXPECT_EQ(partition(renamed), expected);
            auto changed = original;
            changed[20] = 2;
            EXPECT_NE(partition(changed), expected);
            changed = original;
            changed[7] = changed[20] = 0;
            EXPECT_NE(partition(changed), expected);
            changed = original;
            changed[0] = 253;
            EXPECT_EQ(partition(changed), expected);
            response[7] = 0x3c;
            EXPECT_NE(partition(original), expected);

            std::string bad = "stale";
            EXPECT_FALSE(HashMaterialPartition(original.data(), original.size(), 3, 2, 13,
                                               response.data(), response.size() - 1u, 26, bad));
            EXPECT_TRUE(bad.empty());
            response[7] = 0x38;
            EXPECT_FALSE(HashMaterialPartition(original.data(), original.size(), 3, 2, 13,
                                               response.data(), response.size(), 26, bad));
            EXPECT_TRUE(bad.empty());
        }

        TEST(SceneGIReplayValidation, PartitionRetainsCanonicalIndicesAboveOneByte)
        {
            using namespace SceneGIReplay;
            std::array<uint8, 257 * 4> data{};
            std::array<uint8, 257 * 8> response{};
            for (uint32 i = 0; i <= 256u; ++i)
            {
                response[8 * i + 7] = 0x3c;
                data[4 * i] = static_cast<uint8>(i);
                data[4 * i + 1] = static_cast<uint8>(i >> 8u);
            }
            const auto expected = Hash::FormatSHA256Digest(Hash::ComputeSHA256(data.data(), data.size()));
            std::string hash;
            ASSERT_TRUE(HashMaterialPartition(data.data(), data.size(), 257, 1, 1028,
                                              response.data(), response.size(), 2056, hash));
            EXPECT_EQ(hash, expected);
            data[1025] = 0;
            ASSERT_TRUE(HashMaterialPartition(data.data(), data.size(), 257, 1, 1028,
                                              response.data(), response.size(), 2056, hash));
            EXPECT_NE(hash, expected);
        }

        TEST(SceneGIReplayValidation, InvalidAttachmentAndPartitionFootprintsClearOutput)
        {
            using namespace SceneGIReplay;
            constexpr std::array<uint8, 16> data{};
            const auto reject = [](const uint8* p, uint64 size, uint32 width, uint32 height, uint32 pitch)
            {
                std::string hash = "stale";
                EXPECT_FALSE(HashAttachment(p, size, width, height, pitch, 4, hash));
                EXPECT_TRUE(hash.empty());
                hash = "stale";
                std::array<uint8, 32> response{};
                EXPECT_FALSE(HashMaterialPartition(p, size, width, height, pitch,
                                                   response.data(), response.size(), 16, hash));
                EXPECT_TRUE(hash.empty());
            };
            reject(nullptr, 16, 2, 2, 8);
            reject(data.data(), 15, 2, 2, 8);
            reject(data.data(), 16, 2, 2, 7);
            reject(data.data(), 16, 0, 1, 8);
            reject(data.data(), 16, 1, 0, 8);
            reject(data.data(), 16, 0x40000001u, 1, 4);
            reject(data.data(), 16, 1, 2, 0xffffffffu);
            reject(data.data(), 16, 65536, 65536, 65536 * 4);
        }

        TEST(SceneGIReplayValidation, HashesOnlyActiveBytesAndComparesEveryBit)
        {
            using namespace SceneGIReplay;
            // Odd pitch exercises unaligned loads. The last row ends at the
            // final pixel. Both signs of zero, max finite and a subnormal occur.
            constexpr std::array<uint8, 35> data{
                0, 128, 0, 0, 0, 0, 0, 128,   255, 123, 1, 0, 0, 0, 0, 60,
                11, 22, 33,
                0, 0, 0, 0, 0, 0, 0, 56,      0, 0, 0, 0, 0, 128, 0, 60};
            Hash::SHA256Hasher expected;
            expected.Update(data.data(), 16);
            expected.Update(data.data() + 19, 16);
            auto reference = data;
            reference[16] ^= 0xffu;
            PlaneSummary result;
            ASSERT_TRUE(InspectPlane(data.data(), data.size(), reference.data(), reference.size(),
                                     2, 2, 19, result));
            EXPECT_EQ(result.sha256, expected.FinalizeHex());
            EXPECT_EQ(result.traced, 2u);
            EXPECT_EQ(result.shared, 1u);
            EXPECT_EQ(result.differentPixels, 0u);
            EXPECT_EQ(result.firstDifference, 0u);
            std::string hash;
            ASSERT_TRUE(HashPlane(reference.data(), reference.size(), 2, 2, 19, hash));
            EXPECT_EQ(result.sha256, hash);

            reference[20] = 128; // +0 -> -0 is still a bit difference.
            reference[27] = 1;
            reference[34] = 56; // Two changes in one pixel count once.
            ASSERT_TRUE(InspectPlane(data.data(), data.size(), reference.data(), reference.size(),
                                     2, 2, 19, result));
            EXPECT_EQ(result.differentPixels, 2u);
            EXPECT_EQ(result.firstDifference, 3u);
            EXPECT_EQ(result.traced, 2u);
            EXPECT_EQ(result.sha256, hash);
            ASSERT_TRUE(InspectPlane(reference.data(), reference.size(), reference.data(), reference.size(),
                                     2, 2, 19, result));
            EXPECT_EQ(result.traced, 1u);
            EXPECT_EQ(result.shared, 2u);
            EXPECT_EQ(result.differentPixels, 0u);
            EXPECT_EQ(result.firstDifference, 0u);
            EXPECT_NE(result.sha256, hash);
        }

        TEST(SceneGIReplayValidation, RejectsInvalidIncidentInEitherPlaneButHashesOpaqueBytes)
        {
            using namespace SceneGIReplay;
            constexpr std::array<uint8, 16> good{0, 0, 0, 0, 0, 0, 0, 60};
            const auto reject = [&](uint32 channel, uint32 bits, uint8 alphaHigh)
            {
                SCOPED_TRACE(bits);
                auto bad = good;
                bad[0] = 1; // Accumulate a real difference before the failure.
                bad[15] = alphaHigh;
                bad[8 + 2 * channel] = static_cast<uint8>(bits);
                bad[9 + 2 * channel] = static_cast<uint8>(bits >> 8u);
                std::string hash;
                ASSERT_TRUE(HashPlane(bad.data(), bad.size(), 2, 1, 16, hash));
                EXPECT_EQ(hash, Hash::FormatSHA256Digest(Hash::ComputeSHA256(bad.data(), bad.size())));
                for (const bool reverse : {false, true})
                {
                    PlaneSummary result{"stale", 1, 1, 1, 1};
                    EXPECT_FALSE(InspectPlane(reverse ? good.data() : bad.data(), good.size(),
                                              reverse ? bad.data() : good.data(), good.size(), 2, 1, 16, result));
                    EXPECT_TRUE(result.sha256.empty());
                    EXPECT_EQ(result.traced, 0u);
                    EXPECT_EQ(result.shared, 0u);
                    EXPECT_EQ(result.differentPixels, 0u);
                    EXPECT_EQ(result.firstDifference, 0u);
                }
            };
            reject(0, 1u, 0);       // Background with a nonzero channel.
            reject(1, 0x8001u, 60); // Negative subnormal.
            reject(2, 0x7c00u, 56); // Positive infinity.
            reject(0, 0xfc00u, 60); // Negative infinity.
            reject(1, 0x7e01u, 60); // NaN.
            for (uint32 alpha : {1u, 0x3801u, 0x4000u, 0xbc00u, 0x7c00u, 0x7e00u})
                reject(3, alpha, 0);
        }

        TEST(SceneGIReplayValidation, RejectsNullShortAndOverflowingFootprints)
        {
            using namespace SceneGIReplay;
            constexpr std::array<uint8, 24> data{};
            const auto reject = [&](const uint8* p, uint64 size, uint32 width, uint32 height, uint32 pitch)
            {
                std::string hash = "stale";
                EXPECT_FALSE(HashPlane(p, size, width, height, pitch, hash));
                EXPECT_TRUE(hash.empty());
                PlaneSummary result{"stale", 1, 1, 1, 1};
                EXPECT_FALSE(InspectPlane(p, size, data.data(), data.size(), width, height, pitch, result));
                EXPECT_TRUE(result.sha256.empty());
                EXPECT_FALSE(InspectPlane(data.data(), data.size(), p, size, width, height, pitch, result));
                EXPECT_EQ(result.firstDifference, 0u);
            };
            reject(nullptr, 24, 1, 2, 16);
            reject(data.data(), 23, 1, 2, 16);
            reject(data.data(), 24, 0, 2, 16);
            reject(data.data(), 24, 2, 0, 16);
            reject(data.data(), 24, 2, 1, 15);
            reject(data.data(), 24, 0x20000001u, 1, 8);
            reject(data.data(), 24, 1, 2, (std::numeric_limits<uint32>::max)());
            reject(data.data(), 24, 65536, 65536, 65536 * 8);
        }

        TEST(SceneGIReplayValidation, ReconstructsPlanScheduleAndIgnoresOnlyRowPadding)
        {
            using namespace SceneGIReplay;
            // Seed 73 exercises the second 64-tick block. For the four
            // row-major tiles phases are 2,0,2,0 and self slots 5,1,6,6.
            // Only tile 0 shares pixels, at local indices 6 and 10.
            constexpr std::array<uint8, 35> data{
                0, 84, 0, 68, 0, 64, 73, 100,   0, 0, 0, 0, 0, 0, 73, 100,
                255, 127, 255,
                0, 0, 0, 0, 0, 64, 73, 100,     0, 0, 0, 0, 0, 0, 73, 100};
            std::string expected, hash;
            ASSERT_TRUE(HashPlane(data.data(), data.size(), 2, 2, 19, expected));
            for (uint32 extent : {7u, 8u})
            {
                ASSERT_TRUE(InspectPlan(data.data(), data.size(), extent, extent, 19, 73, 2, hash));
                EXPECT_EQ(hash, expected);
            }
            for (uint32 count : {0u, 1u, 3u, 65u})
            {
                hash = "stale";
                EXPECT_FALSE(InspectPlan(data.data(), data.size(), 8, 8, 19, 73, count, hash));
                EXPECT_TRUE(hash.empty());
            }
            auto changed = data;
            changed[9] = 76; // bit 4 at (4,1) is interior even at width 7.
            ASSERT_TRUE(InspectPlan(changed.data(), changed.size(), 8, 8, 19, 73, 3, hash));
            EXPECT_NE(hash, expected);
            EXPECT_FALSE(InspectPlan(changed.data(), changed.size(), 7, 8, 19, 73, 3, hash));
            EXPECT_TRUE(hash.empty());
            changed = data;
            changed[20] = 64; // bit 1 at (1,4) on an incomplete bottom tile.
            ASSERT_TRUE(InspectPlan(changed.data(), changed.size(), 8, 8, 19, 73, 3, hash));
            EXPECT_FALSE(InspectPlan(changed.data(), changed.size(), 8, 7, 19, 73, 3, hash));
            changed = data;
            changed.back() = 0; // Even empty cells require a valid tag.
            EXPECT_FALSE(InspectPlan(changed.data(), changed.size(), 8, 8, 19, 73, 2, hash));
            EXPECT_FALSE(InspectPlan(data.data(), data.size() - 1, 8, 8, 19, 73, 2, hash));
            EXPECT_FALSE(InspectPlan(data.data(), data.size(), 8, 8, 15, 73, 2, hash));
            EXPECT_FALSE(InspectPlan(nullptr, data.size(), 8, 8, 19, 73, 2, hash));
            EXPECT_FALSE(InspectPlan(data.data(), data.size(), 0, 8, 19, 73, 2, hash));
            EXPECT_FALSE(InspectPlan(data.data(), data.size(), 0xffffffffu, 1, 19, 73, 2, hash));
            EXPECT_FALSE(InspectPlan(data.data(), data.size(), 65536, 65536, 19, 73, 2, hash));
        }

        TEST(SceneGIReplayValidation, PlanDeltaCountsExchangesAcrossRowsAndByteLanes)
        {
            using namespace SceneGIReplay;
            constexpr std::array<uint8, 34> original{
                0, 0, 0, 0, 0, 64, 73, 100, 0, 0, 0, 0, 0, 0, 73, 100, 24, 80,
                0, 60, 0, 68, 0, 64, 73, 100, 0, 0, 0, 0, 0, 0, 73, 100};
            std::array<uint8, 33> other{};
            std::memcpy(other.data(), original.data(), 16);
            std::memcpy(other.data() + 17, original.data() + 18, 16);
            PlanChanges changes;
            const auto compare = [&](size_t bytes)
            {
                return ComparePlanMasks(original.data(), original.size(), 18, other.data(), bytes,
                                        17, 2, 2, changes);
            };
            ASSERT_TRUE(compare(other.size()));
            EXPECT_EQ(changes.gained + changes.lost, 0u);
            EXPECT_EQ(changes.first, 0xffffffffu);
            other[18] = 64; // Low byte 1 -> 2, high byte 4 -> 8. Same total.
            other[20] = 72;
            ASSERT_TRUE(compare(other.size()));
            EXPECT_EQ(changes.gained, 2u);
            EXPECT_EQ(changes.lost, 2u);
            EXPECT_EQ(changes.first, 2u);
            other[9] = 66; // The value three adds two receivers.
            ASSERT_TRUE(compare(other.size()));
            EXPECT_EQ(changes.gained, 4u);
            EXPECT_EQ(changes.first, 1u);
            EXPECT_FALSE(compare(other.size() - 1u));
            EXPECT_EQ(changes.first, 0xffffffffu);
            other[9] = 124;
            EXPECT_FALSE(compare(other.size()));
            EXPECT_EQ(changes.gained + changes.lost, 0u);
        }

        TEST(SceneGIReplayValidation, RejectsIllegalHalfFieldsAndReservedReceiverBits)
        {
            using namespace SceneGIReplay;
            const auto inspect = [](uint32 low, uint32 high, uint32 phase, uint32 tag, uint32 seed)
            {
                const std::array<uint32, 4> fields{low, high, phase, tag};
                std::array<uint8, 8> tile{};
                for (size_t i = 0; i < fields.size(); ++i)
                {
                    tile[2 * i] = static_cast<uint8>(fields[i]);
                    tile[2 * i + 1] = static_cast<uint8>(fields[i] >> 8u);
                }
                std::string hash = "stale";
                const bool ok = InspectPlan(tile.data(), tile.size(), 4, 4, 8, seed, 1, hash);
                EXPECT_EQ(hash.size(), ok ? 64u : 0u);
                return ok;
            };
            // Seed zero has anchor 5. Indices 1,4,7,14 hit the four edges.
            EXPECT_TRUE(inspect(0x5400, 0, 0, 0x6400, 0));
            EXPECT_FALSE(inspect(0x5000, 0, 0, 0x6400, 0));
            EXPECT_FALSE(inspect(0x4000, 0, 0, 0x6400, 0));
            EXPECT_FALSE(inspect(0x4c00, 0, 0, 0x6400, 0));
            EXPECT_FALSE(inspect(0x5800, 0, 0, 0x6400, 0));
            EXPECT_FALSE(inspect(0, 0x5400, 0, 0x6400, 0));
            // Seed 8 has phase 1 and reserves self slot 1, including bit 9.
            EXPECT_TRUE(inspect(0x5000, 0, 0x3c00, 0x6408, 8));
            EXPECT_FALSE(inspect(0, 0x4000, 0x3c00, 0x6408, 8));
            EXPECT_FALSE(inspect(0x5000, 0, 0, 0x6408, 8));
            EXPECT_FALSE(inspect(0x5000, 0, 0x3c00, 0x6409, 8));
            EXPECT_TRUE(inspect(0x5000, 0, 0x4000, 0x67ff, 1023));
            // Seed 73 reserves bit 5 even though it is not the anchor (9).
            EXPECT_FALSE(inspect(0x5000, 0, 0x4000, 0x6449, 73));
            for (uint32 invalid : {1u, 0x3800u, 0x5401u, 0x5c00u, 0xbc00u, 0x7c00u, 0x7e00u})
            {
                SCOPED_TRACE(invalid);
                EXPECT_FALSE(inspect(invalid, 0, 0, 0x6400, 0));
                EXPECT_FALSE(inspect(0x5400, invalid, 0, 0x6400, 0));
            }
        }

        RenderDiffuseGIStats SceneResult(bool lit = false)
        {
            RenderDiffuseGIStats result;
            result.completed = result.historyCommitted = true;
            result.frameSequence = result.historyFrameSequence = Frame;
            result.rays = 360;
            result.hits = 190;
            result.reflectedRays = lit ? 24 : 0;
            auto& scene = result.sceneGI.emplace();
            scene.lightContentKey = 92;
            scene.directionalCount = 1;
            scene.pointCount = 4;
            scene.spotCount = 9;
            scene.receivers = 120;
            scene.lightEvaluations = 96;
            scene.shadowRays = 75;
            scene.shadowVisible = 70;
            scene.shadowTruncated = 0;
            scene.materials = 981;
            scene.textures = 591;
            scene.indexBuffers = scene.normalBuffers = scene.uvBuffers = 551;
            scene.tangentBuffers = 470;
            scene.tablesReused = true;
            scene.litReflections = lit;
            return result;
        }

        TEST(SceneGICompletionValidation, EnabledTransportRequiresDeferredTemporalAndExclusiveModes)
        {
            RenderFrameSettings settings;
            settings.pipelineRequest.recipe = RenderPipelineRecipe::DeferredQuality;
            settings.postProcess.enabled = true;
            settings.postProcess.antiAliasingMode = RenderAntiAliasingMode::TAA;
            settings.postProcess.enableVelocityOutput = true;
            auto& ray = settings.rayTracing;
            EXPECT_FALSE(ray.enableSceneGI);
            ray.enabled = ray.enableDiffuseGI = ray.enableSceneGI = true;
            ray.maxRaysPerPixel = 8;
            settings.postProcess.enableSSR = true;
            ASSERT_TRUE(IsValidRenderFrameSettings(settings));
            ray.enableLitReflections = true;
            EXPECT_FALSE(IsValidRenderFrameSettings(settings));
            settings.postProcess.enableSSR = false;
            ASSERT_TRUE(IsValidRenderFrameSettings(settings));
            ray.enableLitReflections = false;
            const auto rejects = [&](auto change)
            {
                auto invalid = settings;
                change(invalid);
                EXPECT_FALSE(IsValidRenderFrameSettings(invalid));
            };
            rejects([](auto& s) { s.rayTracing.enabled = false; });
            rejects([](auto& s) { s.rayTracing.enableDiffuseGI = false; });
            rejects([](auto& s) { s.rayTracing.enablePointLightDiffuseGI = true; });
            rejects([](auto& s) { s.rayTracing.enableSplitPointLightGIHistory = true; });
            rejects([](auto& s) { s.rayTracing.pointBounceProbe.emplace(); });
            rejects([](auto& s) { s.rayTracing.enableReflections = true; });
            rejects([](auto& s) { s.rayTracing.enableShadows = true; });
            rejects([](auto& s) { s.rayTracing.maxRaysPerPixel = 9; });
            rejects([](auto& s) { s.postProcess.enableVelocityOutput = false; });
            rejects([](auto& s) { s.pipelineRequest.recipe = RenderPipelineRecipe::ForwardStandard; });
        }

        TEST(SceneGICompletionValidation, LastReceiverRemovalDoesNotRequestAStaleTrace)
        {
            PreparedSceneDraws draws;
            EXPECT_FALSE(draws.HasSceneGIReceivers());
            draws.transparentDrawItems.emplace_back();
            EXPECT_FALSE(draws.HasSceneGIReceivers());
            draws.maskedDrawItems.emplace_back();
            EXPECT_TRUE(draws.HasSceneGIReceivers());
            draws.opaqueDrawItems.emplace_back();
            draws.maskedDrawItems.clear();
            EXPECT_TRUE(draws.HasSceneGIReceivers());
            draws.opaqueDrawItems.clear();
            EXPECT_FALSE(draws.HasSceneGIReceivers());
        }

        TEST(SceneGICompletionValidation, SceneRequestCannotBecomeEmptyLightingPassthrough)
        {
            DiffuseGIFeatureAdapter adapter;
            RenderFeatureContext context;
            context.pipeline.recipe = context.resolvedRecipe = RenderPipelineRecipe::DeferredQuality;
            context.backend = RHIBackendType::DX12;
            context.hardwareCapabilities = ToMask(RenderFeatureCapability::Graphics) |
                                           ToMask(RenderFeatureCapability::RayTracing);
            RenderPassRecordContext record;
            record.enableSceneGI = true;
            const auto prepare = [&]
            {
                adapter.SetRecordContext(record);
                adapter.Prepare(context);
                return adapter.ResolveReadiness();
            };
            EXPECT_FALSE(prepare().implementationSupported);
            record.requiresDiffuseSurfaceData = true;
            EXPECT_TRUE(prepare().implementationSupported);
            EXPECT_FALSE(prepare().pipelineReady);
            EXPECT_FALSE(prepare().inputsReady);
            record.enablePointLightDiffuseGI = true;
            EXPECT_FALSE(prepare().implementationSupported);
            record.enablePointLightDiffuseGI = false;
            context.backend = RHIBackendType::DX11;
            EXPECT_FALSE(prepare().hardwareSupported);
            context.backend = RHIBackendType::Vulkan;
            EXPECT_TRUE(prepare().hardwareSupported);
            context.hardwareCapabilities = ToMask(RenderFeatureCapability::Graphics);
            EXPECT_FALSE(prepare().hardwareSupported);
            record.enableSceneGI = record.requiresDiffuseSurfaceData = false;
            EXPECT_TRUE(prepare().hardwareSupported);
            EXPECT_TRUE(prepare().implementationSupported);
            EXPECT_TRUE(prepare().pipelineReady);
        }

        TEST(SceneGICompletionValidation, OnlyMatchingCommittedPresentationRetainsSceneReadback)
        {
            using namespace DiffuseGICompletion;
            for (bool lit : {false, true})
            {
                auto valid = SceneResult(lit);
                MatchPresentation(valid, false, Frame, false, true, lit);
                ASSERT_TRUE(valid.sceneGI);
                EXPECT_EQ(valid.sceneGI->litReflections, lit);
                EXPECT_EQ(valid.sceneGI->textures, 591u);
                EXPECT_TRUE(valid.sceneGI->tablesReused);
                for (int bad = 0; bad < 10; ++bad)
                {
                    auto value = valid;
                    if (bad == 0) value.historyCommitted = false;
                    if (bad == 1) value.completed = false;
                    if (bad == 2) value.historyFrameSequence = 71;
                    if (bad == 3) ++value.frameSequence;
                    if (bad == 4) value.invalidSamples = 1;
                    if (bad == 5) value.failureMask = 1;
                    MatchPresentation(value, bad == 6, Frame, bad == 7, bad != 8, bad == 9 ? !lit : lit);
                    EXPECT_FALSE(value.sceneGI) << bad;
                }
            }
        }

        TEST(SceneGICompletionValidation, EmptyOrImpossibleCountersCannotQualify)
        {
            using namespace DiffuseGICompletion;
            auto unlit = SceneResult(true);
            auto& scene = *unlit.sceneGI;
            scene.directionalCount = scene.pointCount = scene.spotCount = 0;
            scene.lightEvaluations = scene.shadowRays = scene.shadowVisible = scene.shadowTruncated = 0;
            unlit.rays = scene.receivers;
            unlit.reflectedRays = unlit.hits = 0;
            EXPECT_TRUE(HasSceneWork(unlit));
            scene.pointCount = 1; // No path hit a surface that evaluates lights.
            EXPECT_TRUE(HasSceneWork(unlit));
            const auto rejects = [](auto change)
            {
                auto value = SceneResult();
                change(value, *value.sceneGI);
                RenderDiffuseGIStats latest;
                Accept(latest, value);
                EXPECT_FALSE(latest.sceneGI);
            };
            rejects([](auto& v, auto&) { v.rays = 0; });
            rejects([](auto& v, auto& w) { w.litReflections = true; v.reflectedRays = v.rays - w.receivers + 1u; });
            rejects([](auto& v, auto& w) { w.lightEvaluations = v.hits + 1u; });
            rejects([](auto&, auto& w)
            {
                w.directionalCount = w.spotCount = w.pointCount = 0;
                w.shadowVisible = w.shadowRays = w.shadowTruncated = 0;
                w.lightEvaluations = 1;
            });
            rejects([](auto&, auto& w) { w.receivers = 0; });
            rejects([](auto&, auto& w) { w.lightContentKey = 0; });
            rejects([](auto&, auto& w) { w.materials = 0; });
            rejects([](auto&, auto& w) { w.textures = RVX_SCENE_GI_TABLE_CAPACITY + 1; });
            rejects([](auto&, auto& w) { w.normalBuffers = 0; });
            rejects([](auto&, auto& w) { w.shadowVisible = w.shadowRays + 1u; });
            rejects([](auto&, auto& w) { w.shadowTruncated = 1; });
            rejects([](auto& v, auto&) { v.hits = v.rays; });
            rejects([](auto&, auto& w) { w.lightEvaluations = w.shadowVisible - 1u; });
            rejects([](auto& v, auto& w) { v.hits = w.lightEvaluations + w.shadowRays - w.shadowVisible - 1u; });
            rejects([](auto& v, auto& w) { v.transmissionSegments = v.hits - w.lightEvaluations + 1u; });
            rejects([](auto& v, auto& w) { v.rays = w.shadowRays + w.receivers - 1u; });
            rejects([](auto& v, auto& w)
            {
                v.rays = 300;
                v.hits = v.rays - w.shadowVisible - w.receivers - 1u;
            });
            rejects([](auto& v, auto& w)
            {
                w.receivers = 0x4000000u;
                v.rays = w.receivers + w.shadowRays;
                v.hits = v.rays - w.shadowVisible;
            });
            rejects([](auto& v, auto& w) { v.rays = 0xffffffffu; v.hits = v.rays - w.shadowVisible; });
            rejects([](auto&, auto& w) { w.directionalCount = 2; });
            rejects([](auto& v, auto&) { v.pointBounce.emplace(); });
            rejects([](auto& v, auto&) { v.pointLightsEnabled = true; });
            rejects([](auto& v, auto&) { v.reflectedRays = 1; });
        }

        TEST(SceneGICompletionValidation, ProbeCandidatesConserveCoverageButOnlyRealDirectionsCount)
        {
            auto result = SceneResult();
            auto& work = *result.sceneGI;
            work.receivers = 120;
            work.lightEvaluations = work.shadowRays = work.shadowVisible = 8;
            work.shadowTruncated = 0;
            result.rays = 32;
            result.hits = 8;
            result.transmissionSegments = 0;
            // Sixteen traces cover 120 receivers. Eight of the hits also
            // evaluate a light, and the eight visibility segments all miss.
            work.sampling = RenderSceneGISamplingStats{1, 7, 1, 64, 16, 104, 93, 90, 12};
            ASSERT_TRUE(DiffuseGICompletion::HasSceneWork(result));
            EXPECT_FALSE(SceneGICounters::Consistent(work, 32, 8, 0, 2, 64));
            EXPECT_FALSE(SceneGICounters::Consistent(work, 32, 8, 0, 1, 63));
            EXPECT_FALSE(SceneGICounters::Consistent(work, 33, 8, 0, 1, 64));
            EXPECT_FALSE(SceneGICounters::Consistent(work, 23, 8, 0, 1, 64));
            const auto rejected = [&](auto mutate)
            {
                auto invalid = result;
                mutate(*invalid.sceneGI->sampling);
                EXPECT_FALSE(DiffuseGICompletion::HasSceneWork(invalid));
            };
            rejected([](auto& s) { ++s.version; });
            rejected([](auto& s) { s.flags = 0; });
            rejected([](auto& s) { s.flags = 1; });
            rejected([](auto& s) { s.flags = 2; });
            rejected([](auto& s) { s.flags = 6; });
            rejected([](auto& s) { s.flags = 9; });
            rejected([](auto& s) { ++s.tracedReceivers; });
            rejected([](auto& s) { s.tracedReceivers = 1; s.sharedReceivers = 119; });
            rejected([](auto& s) { s.tracedReceivers = 0xffffffffu; s.sharedReceivers = 121; });
            rejected([](auto& s) { s.fastMaskCandidates = 94; });
            rejected([](auto& s) { s.ignoredMaskCandidates = 94; });
            rejected([](auto& s) { ++s.samples; });
            rejected([](auto& s) { s.segmentLimit = 31; });
            result.sceneGI->sampling.reset();
            EXPECT_FALSE(DiffuseGICompletion::HasSceneWork(result));
        }

        TEST(SceneGICompletionValidation, ReusedFirstHitsDoNotInventPhysicalRaysOrVisibility)
        {
            using DiffuseGICompletion::HasSceneWork;
            auto result = SceneResult();
            auto& work = *result.sceneGI;
            // Of 16 traced receivers, four miss immediately and 12 reuse
            // opaque hits. Each reused hit launches a hardware visibility ray.
            work.lightEvaluations = work.shadowRays = work.shadowVisible = 12;
            result.rays = 16;
            result.hits = 0;
            work.sampling = RenderSceneGISamplingStats{1, 18, 1, 64, 16, 104};
            auto& screen = work.sampling->screen.emplace();
            screen = {.attempted = 16, .proposed = 12, .reused = 12, .hardwareFirst = 4, .eligibleSlots = 1};
            ASSERT_TRUE(HasSceneWork(result));
            const auto reject = [&](auto edit)
            {
                auto bad = result;
                edit(bad, *bad.sceneGI);
                EXPECT_FALSE(HasSceneWork(bad));
            };
            reject([](auto& v, auto&) { --v.rays; });
            reject([](auto& v, auto&) { ++v.transmissionSegments; });
            reject([](auto&, auto& w) { ++w.lightEvaluations; });
            reject([](auto&, auto& w) { --w.shadowVisible; });
            reject([](auto&, auto& w) { w.sampling->screen->eligibleSlots = w.materials + 1; });
            reject([](auto&, auto& w) { w.sampling->screen.reset(); });
            reject([](auto&, auto& w) { w.sampling->flags = 2; });
            reject([](auto& v, auto&) { v.rays = v.hits = 0xffffffffu; });

            // A physical continuation and its hit both count in addition to
            // the reused first segment. The visibility miss budget is unchanged.
            ++result.rays;
            ++result.hits;
            ASSERT_TRUE(HasSceneWork(result));
            reject([](auto& v, auto&) { v.rays = 16u * 64u + 1u; v.hits = v.rays - 16u; });
            reject([](auto& v, auto&) { v.rays = v.hits = 0xffffffffu; v.hits -= 16u; });
        }

        TEST(SceneGICompletionValidation, ExtraShadowSegmentsRequirePhysicalTransmission)
        {
            auto result = SceneResult();
            auto& work = *result.sceneGI;
            work.sampling = RenderSceneGISamplingStats{1, 18, 1, 64, 16, 104};
            work.sampling->screen = RenderSceneGIScreenStats{
                .attempted = 16, .proposed = 16, .reused = 16, .eligibleSlots = 1};
            work.lightEvaluations = 1;
            work.shadowRays = 2;
            work.shadowVisible = 1;
            result.rays = 2;
            result.hits = 1;
            result.transmissionSegments = 0;
            EXPECT_FALSE(DiffuseGICompletion::HasSceneWork(result));
            result.transmissionSegments = 1;
            EXPECT_TRUE(DiffuseGICompletion::HasSceneWork(result));
        }

        TEST(SceneGICompletionValidation, OnlyNonemptyFullScreenReuseCanCompleteWithoutHardwareRays)
        {
            using namespace DiffuseGICompletion;
            auto result = SceneResult();
            auto& work = *result.sceneGI;
            work.lightEvaluations = work.receivers;
            work.shadowVisible = work.shadowRays = 0;
            result.hits = result.rays = 0;
            EXPECT_FALSE(HasSceneWork(result));
            work.sampling = RenderSceneGISamplingStats{1, 16, 1, 64, 120};
            auto& screen = work.sampling->screen.emplace();
            screen = {.attempted = 120, .proposed = 120, .reused = 120, .eligibleSlots = 2};
            ASSERT_TRUE(HasSceneWork(result));
            RenderDiffuseGIStats completed;
            Accept(completed, result);
            MatchPresentation(completed, false, Frame, false, true, false);
            ASSERT_TRUE(completed.sceneGI);
            EXPECT_EQ(completed.rays, 0u);
            EXPECT_EQ(completed.hits, 0u);
            work.shadowRays = 1;
            EXPECT_FALSE(HasSceneWork(result));
            work.shadowRays = 0;
            screen = {.attempted = 120, .proposed = 119, .reused = 119, .hardwareFirst = 1, .eligibleSlots = 2};
            EXPECT_FALSE(HasSceneWork(result));
            work.receivers = work.lightEvaluations = work.sampling->tracedReceivers = 0;
            screen = {};
            EXPECT_FALSE(HasSceneWork(result));
        }

        TEST(SceneGICompletionValidation, ScreenVerificationRetainsAllHardwareFirstSegments)
        {
            using DiffuseGICompletion::HasSceneWork;
            auto result = SceneResult();
            auto& work = *result.sceneGI;
            work.sampling = RenderSceneGISamplingStats{1, 51, 1, 64, 16, 104};
            auto& screen = work.sampling->screen.emplace();
            screen = {.attempted = 16, .proposed = 4, .hardwareFirst = 16,
                      .matched = 3, .differentMaterial = 1, .eligibleSlots = 4};
            work.lightEvaluations = work.shadowRays = work.shadowVisible = 3;
            result.rays = 19;
            result.hits = 3;
            ASSERT_TRUE(HasSceneWork(result));
            --result.rays;
            EXPECT_FALSE(HasSceneWork(result));
            ++result.rays;
            screen.matched = 4;
            screen.differentMaterial = 0;
            EXPECT_FALSE(HasSceneWork(result));
            // These three comparisons all require a real diffuse first hit.
            screen.matched = 1;
            screen.differentPosition = screen.differentNormal = screen.differentTransport = 1;
            EXPECT_FALSE(HasSceneWork(result));
            result.hits = 4;
            EXPECT_TRUE(HasSceneWork(result));
            work.shadowVisible = 2;
            EXPECT_FALSE(HasSceneWork(result));
            work.shadowVisible = 3;
            result.transmissionSegments = 1;
            EXPECT_FALSE(HasSceneWork(result));
            // A single physical layer may be both transmission and a shadow hit.
            work.shadowVisible = 2;
            result.hits = 5;
            result.rays = 20;
            EXPECT_TRUE(HasSceneWork(result));
            work.shadowVisible = 3;
            result.rays = 19;
            result.hits = 3;
            result.transmissionSegments = 0;
            screen = {.attempted = 16, .hardwareFirst = 16, .sceneBlocked = 1};
            EXPECT_TRUE(HasSceneWork(result));
        }

        TEST(SceneGICompletionValidation, GatherBudgetsDirectionsAndPhysicalBranchesIndependently)
        {
            using DiffuseGICompletion::HasSceneWork;
            auto result = SceneResult();
            auto& work = *result.sceneGI;
            // Two anchors and four fallbacks trace twelve directions. One
            // shadow connection continues through a physical transmission.
            work.sampling = RenderSceneGISamplingStats{2, 65, 1, 64, 6, 114};
            auto& gather = work.sampling->gather.emplace();
            gather = {2560, 1440, 1280, 180, 2, 8, 4, 4, 116, 4, 16, 9, 2, 120, 0};
            work.lightEvaluations = 12;
            work.shadowRays = 13;
            work.shadowVisible = 10;
            result.rays = 25;
            result.hits = 15;
            result.transmissionSegments = 1;
            ASSERT_TRUE(HasSceneWork(result));
            const auto reject = [&](auto edit)
            {
                auto bad = result;
                edit(bad, *bad.sceneGI, *bad.sceneGI->sampling->gather);
                EXPECT_FALSE(HasSceneWork(bad));
            };
            reject([](auto& v, auto&, auto&) { ++v.rays; });
            reject([](auto& v, auto&, auto&) { --v.hits; });
            reject([](auto& v, auto&, auto&) { v.transmissionSegments = 0; });
            reject([](auto& v, auto&, auto&) { v.transmissionSegments = 4; });
            reject([](auto& v, auto&, auto&) { v.transmissionSegments = 0xffffffffu; });
            reject([](auto& v, auto& w, auto&) { ++w.lightEvaluations; ++v.hits; --w.shadowVisible; });
            reject([](auto&, auto& w, auto&) { --w.sampling->segmentLimit; });
            reject([](auto&, auto& w, auto&) { w.directionalCount = w.pointCount = w.spotCount = 0; });
            reject([](auto&, auto&, auto& g) { ++g.dispatchWidth; });
            reject([](auto&, auto&, auto& g) { ++g.resolvedFallback; });
            reject([](auto&, auto&, auto& g) { g.probeRays = 7; g.fallbackRays = 18; });
            reject([](auto&, auto&, auto& g) { g.probeRays = 22; g.fallbackRays = 3; });
            reject([](auto& v, auto&, auto& g) { --g.fallbackRays; --v.rays; --v.hits; });
            reject([](auto& v, auto&, auto& g)
            {
                // The combined budget has room, but at most 13 of the
                // probe branch's segments could be visibility rays.
                g.probeRays = 8u * 64u + 14u;
                v.rays = g.probeRays + g.fallbackRays;
                v.hits = v.rays - 10u;
            });
            reject([](auto& v, auto&, auto& g)
            {
                g.fallbackRays = 4u * 64u + 14u;
                v.rays = g.probeRays + g.fallbackRays;
                v.hits = v.rays - 10u;
            });
            reject([](auto&, auto&, auto& g)
            {
                g.width = g.height = 0xffffffffu;
                g.dispatchWidth = 0x80000000u;
                g.dispatchHeight = 0x20000000u;
            });
        }

        TEST(SceneGICompletionValidation, AdaptiveCompletionUsesActualFallbackPathsAndAdjacentPresentation)
        {
            using namespace DiffuseGICompletion;
            using Adaptive = RenderSceneGIAdaptiveMode;
            auto result = SceneResult();
            auto& work = *result.sceneGI;
            work.sampling = RenderSceneGISamplingStats{5, 577, 1, 64, 28, 92};
            auto& sampling = *work.sampling;
            sampling.gather = RenderSceneGIGatherStats{2560, 1440, 1280, 180, 2, 8, 32, 32, 88, 32, 8, 29, 2, 120, 0};
            sampling.adaptive = RenderSceneGIAdaptiveStats{
                Adaptive::Reuse, Frame - 1, 8, 1, 1, 1, 0, 5, 3, 5, 1, 1, 3, 2, 3, 26, 0};
            // 34 actual directions and three real visibility segments.
            work.lightEvaluations = 11;
            work.shadowRays = 3;
            work.shadowVisible = 2;
            result.rays = 37;
            result.hits = 12;
            result.transmissionSegments = 1;
            ASSERT_TRUE(HasSceneWork(result));
            RenderDiffuseGIStats completed;
            Accept(completed, result);
            MatchPresentation(completed, false, Frame, false, true, false);
            ASSERT_TRUE(completed.sceneGI && completed.sceneGI->sampling && completed.sceneGI->sampling->adaptive);
            EXPECT_EQ(completed.sceneGI->sampling->adaptive->sharedQuads, 3u);
            EXPECT_EQ(completed.rays, 37u);
            const auto reject = [&](auto edit)
            {
                auto bad = result;
                edit(bad, *bad.sceneGI, *bad.sceneGI->sampling);
                EXPECT_FALSE(HasSceneWork(bad));
            };
            reject([](auto&, auto&, auto& s) { --s.adaptive->sourceFrame; });
            reject([](auto&, auto&, auto& s) { s.adaptive->sourceFrame = Frame; });
            reject([](auto&, auto&, auto& s) { s.adaptive->sourceFrame = 0; });
            reject([](auto&, auto&, auto& s) { ++s.adaptive->failures; });
            reject([](auto& v, auto&, auto& s) { --v.rays; --s.gather->fallbackRays; });
            reject([](auto& v, auto&, auto&) { ++v.transmissionSegments; });
            reject([](auto& v, auto&, auto&) { --v.hits; });
            reject([](auto& v, auto& w, auto& s)
            {
                s.gather->fallbackRays = 26u * 64u + w.shadowRays + 1u;
                v.rays = s.gather->probeRays + s.gather->fallbackRays;
                v.hits = v.rays - w.shadowVisible;
            });
            work.shadowRays = work.shadowVisible = result.transmissionSegments = 0;
            result.rays = result.hits = 40;
            sampling.gather->fallbackRays = 32;
            work.lightEvaluations = 34;
            ASSERT_TRUE(HasSceneWork(result));
            reject([](auto&, auto& w, auto&) { ++w.lightEvaluations; });
            work.lightEvaluations = 0;
            result.hits = 6;
            ASSERT_TRUE(HasSceneWork(result));
            reject([](auto& v, auto&, auto&) { --v.hits; }); // 35 misses exceed the reduced budget.
            sampling.adaptive->mode = Adaptive::Observe;
            sampling.adaptive->sharedQuads = 0;
            sampling.adaptive->physicalFallback = 32;
            sampling.tracedReceivers = 34;
            sampling.sharedReceivers = 86;
            result.hits = 0;
            EXPECT_TRUE(HasSceneWork(result)); // Observe traces all 40 directions.
        }

        TEST(SceneGICompletionValidation, AdaptiveEmptyFramesCannotPublishOrConcealInvalidGroups)
        {
            using namespace DiffuseGICompletion;
            using Adaptive = RenderSceneGIAdaptiveMode;
            auto result = SceneResult();
            auto& work = *result.sceneGI;
            work.receivers = work.lightEvaluations = work.shadowRays = work.shadowVisible = 0;
            result.rays = result.hits = 0;
            work.sampling = RenderSceneGISamplingStats{5, 576, 1, 64};
            auto& sampling = *work.sampling;
            sampling.gather = RenderSceneGIGatherStats{2560, 1440, 1280, 180};
            EXPECT_FALSE(EmptySurfaceFrame(result));
            auto& a = sampling.adaptive.emplace();
            for (auto mode : {Adaptive::Observe, Adaptive::Reuse})
            {
                a = {mode, 0};
                EXPECT_TRUE(EmptySurfaceFrame(result));
                a.sourceFrame = Frame - 1;
                EXPECT_TRUE(EmptySurfaceFrame(result));
                EXPECT_FALSE(HasSceneWork(result));
            }
            RenderDiffuseGIStats completed;
            Accept(completed, result);
            EXPECT_FALSE(completed.sceneGI);
            EXPECT_EQ(completed.invalidSamples, 0u);
            --a.sourceFrame;
            EXPECT_FALSE(EmptySurfaceFrame(result));
            a.sourceFrame = 0;
            ++a.failures;
            EXPECT_FALSE(EmptySurfaceFrame(result));
            --a.failures;
            sampling.radianceCache.emplace();
            EXPECT_FALSE(EmptySurfaceFrame(result));
            sampling.radianceCache.reset();
            a.plannedQuads = 1;
            EXPECT_FALSE(EmptySurfaceFrame(result));
        }

        TEST(SceneGICompletionValidation, EmptySurfaceFrameRecoversWithoutPublishingOrConcealingErrors)
        {
            using namespace DiffuseGICompletion;
            auto value = SceneResult();
            auto& work = *value.sceneGI;
            work.receivers = work.lightEvaluations = work.shadowRays = work.shadowVisible = 0;
            value.rays = value.hits = 0;
            work.sampling = RenderSceneGISamplingStats{3, 193, 1, 64};
            work.sampling->gather = RenderSceneGIGatherStats{8, 8, 4, 1};
            auto& cache = work.sampling->surfaceCache.emplace();
            cache = {RenderSceneGISurfaceMode::Reuse, 2, Frame - 1, 65536, 48};
            ASSERT_TRUE(EmptySurfaceFrame(value));
            EXPECT_FALSE(HasSceneWork(value));
            RenderDiffuseGIStats observed;
            Accept(observed, value);
            EXPECT_FALSE(observed.sceneGI);
            EXPECT_EQ(observed.invalidSamples, 0u);
            auto next = SceneResult();
            ++next.frameSequence;
            Accept(observed, next);
            EXPECT_TRUE(HasSceneWork(observed));
            value.invalidSamples = 1;
            EXPECT_FALSE(EmptySurfaceFrame(value));
            value.invalidSamples = 0;
            ++work.sampling->gather->invalidPlans;
            EXPECT_FALSE(EmptySurfaceFrame(value));
            --work.sampling->gather->invalidPlans;
            cache.sourceFrame = Frame;
            EXPECT_FALSE(EmptySurfaceFrame(value));
            cache.sourceFrame = 0;
            cache.written = cache.eligible = 1;
            EXPECT_FALSE(EmptySurfaceFrame(value));
        }

        TEST(SceneGICompletionValidation, RadianceEmptyFramesRequireACompleteButUnusedCacheHeader)
        {
            using namespace DiffuseGICompletion;
            using Mode = RenderSceneGIRadianceMode;
            auto value = SceneResult();
            auto& work = *value.sceneGI;
            work.receivers = work.lightEvaluations = work.shadowRays = work.shadowVisible = 0;
            value.rays = value.hits = 0;
            work.sampling = RenderSceneGISamplingStats{4, 320, 1, 64};
            auto& sampling = *work.sampling;
            sampling.gather = RenderSceneGIGatherStats{2560, 1440, 1280, 180};
            EXPECT_FALSE(EmptySurfaceFrame(value));
            auto& cache = sampling.radianceCache.emplace();
            for (auto mode : {Mode::Source, Mode::Fill, Mode::Verify, Mode::Reuse})
            {
                cache = {mode, 2, 0, 131072, 32};
                EXPECT_TRUE(EmptySurfaceFrame(value));
                EXPECT_FALSE(HasSceneWork(value));
            }
            cache.sourceFrame = Frame - 1;
            ASSERT_TRUE(EmptySurfaceFrame(value));
            RenderDiffuseGIStats latest;
            Accept(latest, value);
            EXPECT_FALSE(latest.sceneGI);
            EXPECT_EQ(latest.invalidSamples, 0u);
            sampling.surfaceCache.emplace();
            EXPECT_FALSE(EmptySurfaceFrame(value));
            sampling.surfaceCache.reset();
            ++cache.failures;
            EXPECT_FALSE(EmptySurfaceFrame(value));
            --cache.failures;
            ++sampling.gather->invalidPlans;
            EXPECT_FALSE(EmptySurfaceFrame(value));
            --sampling.gather->invalidPlans;
            cache.sourceFrame = Frame - 9;
            EXPECT_FALSE(EmptySurfaceFrame(value));
            cache.sourceFrame = 0;
            cache.eligible = cache.written = cache.tailSegments = 1;
            EXPECT_FALSE(EmptySurfaceFrame(value));
        }

        TEST(SceneGICompletionValidation, RadianceReuseEndsOnlyTheTailOfAnActualDiffuseHit)
        {
            using namespace DiffuseGICompletion;
            using Mode = RenderSceneGIRadianceMode;
            auto value = SceneResult();
            auto& work = *value.sceneGI;
            work.sampling = RenderSceneGISamplingStats{4, 321, 1, 64, 6, 114};
            auto& sampling = *work.sampling;
            sampling.gather = RenderSceneGIGatherStats{2560, 1440, 1280, 180, 2, 8, 4, 4, 116, 4, 16, 7, 2, 120, 0};
            auto& cache = sampling.radianceCache.emplace();
            cache = {Mode::Reuse, 11, Frame - 8, 131072, 32, 11, 11, 5, 4, 1, 1, 1, 4, 1, 1, 1, 8, 1, 2, 3, 0};
            // Twelve directions, four early terminations and eight traced tail
            // segments. A shadow hit can be one of the two transmission hits.
            work.lightEvaluations = 11;
            work.shadowRays = 3;
            work.shadowVisible = 2;
            value.rays = 23;
            value.hits = 13;
            value.transmissionSegments = 2;
            ASSERT_TRUE(HasSceneWork(value));
            RenderDiffuseGIStats latest;
            Accept(latest, value);
            MatchPresentation(latest, false, Frame, false, true, false);
            ASSERT_TRUE(latest.sceneGI && latest.sceneGI->sampling && latest.sceneGI->sampling->radianceCache);
            EXPECT_EQ(latest.sceneGI->sampling->radianceCache->reused, 4u);
            EXPECT_EQ(latest.rays, 23u);
            const auto reject = [&](auto edit)
            {
                auto bad = value;
                edit(bad, *bad.sceneGI, *bad.sceneGI->sampling->radianceCache);
                EXPECT_FALSE(HasSceneWork(bad));
            };
            reject([](auto&, auto&, auto& c) { --c.sourceFrame; });
            reject([](auto&, auto&, auto& c) { c.sourceFrame = Frame; });
            reject([](auto&, auto&, auto& c) { c.sourceFrame = Frame + 1; });
            reject([](auto&, auto&, auto& c) { ++c.tailSegments; });
            reject([](auto& v, auto& w, auto&) { --w.lightEvaluations; ++v.transmissionSegments; });
            reject([](auto& v, auto& w, auto&)
            {
                --w.lightEvaluations;
                --w.shadowVisible;
                --v.transmissionSegments;
                --v.hits;
            });
            reject([](auto& v, auto& w, auto&) { ++v.rays; ++w.sampling->gather->probeRays; });
            reject([](auto& v, auto& w, auto&) { --v.rays; --w.sampling->gather->fallbackRays; });
            reject([](auto& v, auto&, auto&) { v.transmissionSegments = 0xffffffffu; });

            // If every tail is reused, every primary is still traced and hit.
            cache = {Mode::Reuse, 3, Frame - 1, 131072, 32, 12, 12, 12};
            cache.reused = 12;
            work.directionalCount = work.pointCount = work.spotCount = 0;
            work.lightEvaluations = work.shadowRays = work.shadowVisible = 0;
            value.transmissionSegments = 0;
            value.rays = value.hits = 12;
            sampling.gather->probeRays = 8;
            sampling.gather->fallbackRays = 4;
            ASSERT_TRUE(HasSceneWork(value));
            reject([](auto& v, auto&, auto&) { --v.hits; });
            reject([](auto&, auto&, auto& c) { c.tailSegments = 1; });
            reject([](auto&, auto&, auto& c) { c.written = 1; });
            reject([](auto&, auto& w, auto&) { w.lightEvaluations = 1; });
            cache = {Mode::Source, 4, 0, 131072, 32, 12};
            cache.tailSegments = 12;
            value.rays = 24;
            sampling.gather->probeRays = 16;
            sampling.gather->fallbackRays = 8;
            ASSERT_TRUE(HasSceneWork(value));
            cache.mode = Mode::Verify;
            cache.sourceFrame = Frame - 1;
            cache.queries = cache.hits = cache.verified = cache.written = cache.highResiduals = 12;
            EXPECT_TRUE(HasSceneWork(value));
        }

        TEST(SceneGICompletionValidation, SurfaceReuseNeverCreatesPhysicalIntersections)
        {
            using namespace DiffuseGICompletion;
            using Mode = RenderSceneGISurfaceMode;
            auto result = SceneResult();
            auto& work = *result.sceneGI;
            work.receivers = 64;
            work.sampling = RenderSceneGISamplingStats{3, 192, 1, 64, 1, 63};
            work.sampling->gather = RenderSceneGIGatherStats{8, 8, 4, 1, 1, 4, 0, 0, 64, 0, 6, 0, 1, 64, 0};
            auto& cache = work.sampling->surfaceCache.emplace();
            cache = {Mode::Reuse, 2, Frame - 8, 65536, 48, 4, 4, 3, 2, 2, 2, 1, 1};
            // One of two shadow rays hits a transmitting sheet. That hit
            // cannot be reused as a textured opaque shading hit.
            work.lightEvaluations = 1;
            work.shadowRays = 2;
            work.shadowVisible = 1;
            result.rays = 6;
            result.hits = 5;
            result.transmissionSegments = 1;
            ASSERT_TRUE(HasSceneWork(result));
            RenderDiffuseGIStats completed;
            Accept(completed, result);
            MatchPresentation(completed, false, Frame, false, true, false);
            ASSERT_TRUE(completed.sceneGI && completed.sceneGI->sampling &&
                        completed.sceneGI->sampling->surfaceCache);
            EXPECT_EQ(completed.sceneGI->sampling->surfaceCache->sourceFrame, Frame - 8);
            --cache.sourceFrame;
            EXPECT_FALSE(HasSceneWork(result));
            cache.sourceFrame = Frame;
            EXPECT_FALSE(HasSceneWork(result));
            cache.sourceFrame = Frame + 1;
            EXPECT_FALSE(HasSceneWork(result));
            cache.sourceFrame = Frame - 1;
            ++result.transmissionSegments;
            EXPECT_FALSE(HasSceneWork(result));
            --result.transmissionSegments;
            --work.shadowVisible;
            EXPECT_FALSE(HasSceneWork(result));
            ++work.shadowVisible;
            EXPECT_TRUE(HasSceneWork(result));
            cache = {Mode::Fill, 2, 0, 65536, 48, 0xffffffffu, 0, 0, 1, 0xfffffffeu};
            ASSERT_TRUE(cache.Matches());
            EXPECT_FALSE(HasSceneWork(result));
            cache = {Mode::Verify, 2, 0, 65536, 48, 0};
            work.directionalCount = work.pointCount = work.spotCount = 0;
            work.lightEvaluations = work.shadowRays = work.shadowVisible = 0;
            result.transmissionSegments = result.hits = 0;
            result.rays = work.sampling->gather->probeRays = 4;
            EXPECT_TRUE(HasSceneWork(result));
            cache.eligible = cache.written = 1;
            EXPECT_FALSE(HasSceneWork(result));
        }

        TEST(SceneGICompletionValidation, GatherPreservesUnlitAllFallbackAndAllProbeFrames)
        {
            using namespace DiffuseGICompletion;
            auto result = SceneResult();
            auto& work = *result.sceneGI;
            work.directionalCount = work.pointCount = work.spotCount = 0;
            work.lightEvaluations = work.shadowRays = work.shadowVisible = 0;
            result.hits = 0;
            result.rays = work.receivers = 3;
            work.sampling = RenderSceneGISamplingStats{2, 64, 1, 64, 3, 0};
            auto& gather = work.sampling->gather.emplace();
            gather = {3, 1, 4, 1, 0, 0, 3, 3, 0, 3, 0, 3, 0, 3, 0};
            ASSERT_TRUE(HasSceneWork(result));
            RenderDiffuseGIStats completed;
            Accept(completed, result);
            MatchPresentation(completed, false, Frame, false, true, false);
            ASSERT_TRUE(completed.sceneGI && completed.sceneGI->sampling && completed.sceneGI->sampling->gather);
            EXPECT_EQ(completed.sceneGI->sampling->gather->activeProbes, 0u);
            EXPECT_EQ(completed.sceneGI->sampling->gather->resolvedFallback, 3u);
            gather.probeRays = 1;
            ++result.rays;
            ++result.hits;
            EXPECT_FALSE(HasSceneWork(result));
            result.rays = 4;
            result.hits = 0;
            work.receivers = 64;
            work.sampling->tracedReceivers = 1;
            work.sampling->sharedReceivers = 63;
            gather = {8, 8, 4, 1, 1, 4, 0, 0, 64, 0, 4, 0, 1, 64, 0};
            ASSERT_TRUE(HasSceneWork(result));
            result.transmissionSegments = 1;
            EXPECT_FALSE(HasSceneWork(result));
            result.hits = 1;
            ++result.rays;
            ++gather.probeRays;
            EXPECT_TRUE(HasSceneWork(result));
            ++result.rays;
            ++gather.probeRays;
            EXPECT_FALSE(HasSceneWork(result)); // Five misses for four directions.
            result.transmissionSegments = result.hits = result.rays = gather.probeRays = 0;
            EXPECT_FALSE(HasSceneWork(result));
        }

        TEST(SceneGICompletionValidation, TraceBandsOnlyPartitionHighWorkVulkanLitFrames)
        {
            using namespace SceneGITraceBands;
            constexpr auto vk = RHIBackendType::Vulkan;
            EXPECT_TRUE(Required(vk, 3840, 2160, 4, true, 0));
            EXPECT_TRUE(Required(vk, 2560, 1440, 8, true, 0));
            EXPECT_FALSE(Required(vk, 3840, 2160, 8, true, 0));
            EXPECT_FALSE(Required(vk, 3840, 2160, 4, false, 0));
            EXPECT_FALSE(Required(vk, 3840, 2160, 4, true, 1));
            EXPECT_FALSE(Required(RHIBackendType::DX12, 3840, 2160, 4, true, 0));
            EXPECT_FALSE(Required(vk, 0xffffffffu, 0xffffffffu, 8, true, 0));
            for (uint32 samples : {1u, 2u})
            {
                EXPECT_FALSE(Required(vk, 3840, 2160, samples, true, 0));
                EXPECT_FALSE(Required(vk, 2560, 1440, samples, true, 0));
            }
        }

        TEST(SceneGICompletionValidation, FullHeightBandCoverageAndIndependentDispatchEvidence)
        {
            using namespace SceneGITraceBands;
            for (const uint32 height : {8u, 9u, 1440u, 2159u, 2160u, 2161u, 4097u})
            {
                uint32 next = 0;
                for (uint32 i = 0; i < RVX_COUNT; ++i)
                {
                    EXPECT_EQ(FirstRow(height, i), next);
                    ASSERT_GT(Rows(height, i), 0u);
                    next += Rows(height, i);
                    EXPECT_LE(next, height);
                }
                EXPECT_EQ(next, height);
                EXPECT_EQ(Rows(height, RVX_COUNT), 0u);
            }
            EXPECT_EQ(Rows(7u, 0u), 0u);
            EXPECT_TRUE(Complete(3840, 2160, 255, 2160, 8294400, 8, 0));
            EXPECT_FALSE(Complete(3840, 2160, 254, 2160, 8294400, 8, 0));
            EXPECT_FALSE(Complete(3840, 2160, 255, 2159, 8294400, 8, 0));
            EXPECT_FALSE(Complete(3840, 2160, 255, 2160, 8294399, 8, 0));
            EXPECT_FALSE(Complete(3840, 2160, 255, 2160, 8294400, 9, 0));
            EXPECT_FALSE(Complete(3840, 2160, 255, 2160, 8294400, 8, 1));
        }

        TEST(SceneGICompletionValidation, VisibilityAndPathSegmentsUseTheDispatchBudget)
        {
            using SceneGICounters::Consistent;
            auto work = *SceneResult(true).sceneGI;
            work.receivers = work.lightEvaluations = work.shadowVisible = 1;
            constexpr uint32 high = SceneGILights::SegmentLimit(2560, 1440, 8, true);
            constexpr uint32 low = SceneGILights::SegmentLimit(2560, 1440, 1, false);
            static_assert(high == 36 && low == 64);
            auto noShadows = work;
            noShadows.shadowRays = noShadows.lightEvaluations = noShadows.shadowVisible = 0;
            EXPECT_TRUE(Consistent(noShadows, 65, 63, 64, 1, low));
            EXPECT_FALSE(Consistent(noShadows, 66, 64, 65, 1, low));
            EXPECT_FALSE(Consistent(noShadows, 66, 64, 1, 1, low));
            // One reflected hit followed by 35 shadow hits and one visible
            // miss. All eight diffuse directions miss without a connection.
            work.shadowRays = high;
            EXPECT_TRUE(Consistent(work, 45, 36, 37, 8, high));
            EXPECT_FALSE(Consistent(work, 44, 36, 1, 8, high));
            ++work.shadowRays;
            EXPECT_FALSE(Consistent(work, 46, 37, 38, 8, high));
            work.shadowRays = 32;
            EXPECT_TRUE(Consistent(work, 41, 32, 33, 8, 32));
            EXPECT_FALSE(Consistent(work, 41, 32, 33, 8, 31));
            work.litReflections = false;
            work.shadowRays = low;
            EXPECT_TRUE(Consistent(work, 128, 127, 0, 1, low));
            EXPECT_FALSE(Consistent(work, 129, 128, 0, 1, low));
            EXPECT_FALSE(Consistent(work, 128, 127, 0, 1, 65));
            EXPECT_FALSE(Consistent(work, 128, 127, 0, 0, low));
            EXPECT_FALSE(Consistent(work, 128, 127, 0, 9, low));
            work.receivers = 0x80000001u;
            EXPECT_FALSE(Consistent(work, 128, 127, 0, 2, low));
        }

        TEST(SceneGICompletionValidation, TruncationRemainsVisibleAcrossNewerCompletions)
        {
            using namespace DiffuseGICompletion;
            auto latest = SceneResult();
            auto truncated = SceneResult();
            truncated.frameSequence = truncated.historyFrameSequence = Frame - 1;
            truncated.sceneGI->shadowTruncated = 1;
            truncated.firstInvalidPixel = 405;
            Accept(latest, truncated);
            auto later = SceneResult();
            later.frameSequence = later.historyFrameSequence = Frame + 1;
            Accept(latest, later);
            RenderDiffuseGIStats published;
            bool requested = true;
            Project(published, requested, latest, Frame + 1);
            EXPECT_FALSE(published.sceneGI);
            EXPECT_EQ(published.frameSequence, Frame - 1);
            EXPECT_EQ(published.firstInvalidPixel, 405u);
            EXPECT_EQ(published.failureMask, SceneGICounters::RVX_INVALID_READBACK);
            EXPECT_NE(published.invalidSamples, 0u);
        }

        TEST(SceneGICompletionValidation, LateCompletionCannotAttachToAnotherPublicFrameOrLegacyMode)
        {
            using namespace DiffuseGICompletion;
            RenderDiffuseGIStats published;
            bool requested = true;
            const auto scene = SceneResult();
            Project(published, requested, scene, Frame);
            ASSERT_TRUE(published.sceneGI);
            Project(published, requested, scene, Frame + 1);
            EXPECT_FALSE(published.sceneGI);
            Project(published, requested, scene, Frame);
            Project(published, requested, scene, 0);
            EXPECT_FALSE(published.sceneGI);
            auto legacy = scene;
            legacy.sceneGI.reset();
            Project(published, requested, scene, Frame);
            Project(published, requested, legacy, Frame);
            EXPECT_FALSE(published.sceneGI);
            auto orphan = scene;
            orphan.historyCommitted = false;
            Project(published, requested, orphan, Frame);
            EXPECT_FALSE(published.sceneGI);
        }

        TEST(SceneGICompletionValidation, FailureAndDeviceLossClearSceneEvidenceWithoutRelabeling)
        {
            using namespace DiffuseGICompletion;
            auto latest = SceneResult();
            auto failed = latest;
            failed.frameSequence = Frame - 1;
            failed.failureMask = 0x100000u;
            Accept(latest, failed);
            Accept(latest, SceneResult());
            EXPECT_FALSE(latest.sceneGI);
            EXPECT_EQ(latest.frameSequence, Frame - 1);
            EXPECT_NE(latest.invalidSamples, 0u);
            auto published = SceneResult();
            bool requested = true;
            Project(published, requested, failed, Frame);
            EXPECT_FALSE(published.sceneGI);
            EXPECT_EQ(published.frameSequence, Frame - 1);
            latest = SceneResult();
            Lost(latest, Frame + 1);
            EXPECT_FALSE(latest.sceneGI);
            EXPECT_NE(latest.failureMask, 0u);
        }
    }
}

namespace RVX
{
    namespace
    {
        TEST(SceneGICompletionValidation, LitTotalsGuardRejectsUnsupportedDispatchesEvenForEmptyWork)
        {
            using SceneGICounters::RepresentableLitTotals;
            EXPECT_TRUE(RepresentableLitTotals(3840, 2160, 4, 64, 0, 0, 0));
            EXPECT_TRUE(RepresentableLitTotals(3840, 2160, 2, 64, 0, 0, 0));
            EXPECT_FALSE(RepresentableLitTotals(0, 2160, 4, 64, 0, 0, 0));
            EXPECT_FALSE(RepresentableLitTotals(3840, 0, 4, 64, 0, 0, 0));
            EXPECT_FALSE(RepresentableLitTotals(3840, 2160, 0, 64, 0, 0, 0));
            EXPECT_FALSE(RepresentableLitTotals(1, 1, 9, 64, 0, 0, 0));
            EXPECT_FALSE(RepresentableLitTotals(3840, 2160, 8, 64, 0, 0, 0));
            EXPECT_FALSE(RepresentableLitTotals(0xffffffffu, 0xffffffffu, 8, 64, 0, 0, 0));
            EXPECT_TRUE(RepresentableLitTotals(0xffffffffu / 128u, 1, 1, 64, 0, 0, 0));
            EXPECT_FALSE(RepresentableLitTotals(0xffffffffu / 128u + 1u, 1, 1, 64, 0, 0, 0));
            for (uint32 limit : {0u, 31u, 32u, 36u, 63u, 65u, 0xffffffffu})
                EXPECT_FALSE(RepresentableLitTotals(3840, 2160, 4, limit, 0, 0, 0)) << limit;
        }

        TEST(SceneGICompletionValidation, LitTotalsBoundBothPartitionsAndRejectCombinedWrap)
        {
            using SceneGICounters::RepresentableLitTotals;
            constexpr uint64 word = uint64{1} << 32u;
            constexpr uint32 last = 0xffffffffu;
            constexpr uint64 bound = 2ull * 64 * 3840 * 2160 * 4;
            static_assert(bound == 4246732800ull && bound < word && bound * 2 > word);
            constexpr uint32 k = static_cast<uint32>(bound);
            const auto fits = [](uint32 total, uint32 reflected, uint32 shadow)
            {
                return RepresentableLitTotals(3840, 2160, 4, 64, total, reflected, shadow);
            };

            // Reflection and shadow overlap. They each partition the total
            // with their complement, never with one another.
            EXPECT_TRUE(fits(last, k, k / 2));
            EXPECT_TRUE(fits(last, k / 2, k));
            EXPECT_TRUE(fits(last, last - k, k / 2));
            EXPECT_TRUE(fits(last, k / 2, last - k));
            EXPECT_FALSE(fits(last, k + 1, k / 2));
            EXPECT_FALSE(fits(last, k / 2, k + 1));
            EXPECT_FALSE(fits(last, last - k - 1, k / 2));
            EXPECT_FALSE(fits(last, k / 2, last - k - 1));
            EXPECT_FALSE(fits(91, 92, 5));
            EXPECT_FALSE(fits(91, 5, 92));

            // Build true 64-bit totals and present only the hardware word.
            // Even the largest possible wrapped low word must be rejected.
            for (uint64 total : {word - 1, word, word + 1, bound * 2 - 1, bound * 2})
            {
                const uint32 low = static_cast<uint32>(total);
                const uint32 reflection = static_cast<uint32>(total / 2);
                const uint32 shadow = static_cast<uint32>(total - reflection);
                EXPECT_EQ(fits(low, reflection, shadow), total < word);
                EXPECT_EQ(low < reflection, total >= word);
                EXPECT_EQ(low < shadow, total >= word);
            }
        }

        TEST(SceneGICompletionValidation, LitCompletionRechecksHighSamplingAndExactUint32Endpoint)
        {
            using namespace DiffuseGICompletion;
            using SceneGICounters::Consistent;
            using SceneGICounters::ConsistentCompletion;
            using SceneGICounters::RepresentableLitTotals;
            struct Dispatch { uint32 width, height, spp; };
            for (const auto launch : {Dispatch{2560, 1440, 8}, Dispatch{3840, 2160, 4}})
            {
                SCOPED_TRACE(launch.spp);
                auto result = SceneResult(true);
                auto& work = *result.sceneGI;
                work.receivers = launch.width * launch.height;
                work.lightEvaluations = work.shadowRays = work.shadowVisible = 0;
                const uint32 directions = work.receivers * launch.spp;
                // Both lobes traverse 63 transmissive hits and miss on the
                // last segment. No visibility connection contributes here.
                result.rays = 128u * directions;
                result.reflectedRays = 64u * directions;
                result.hits = result.transmissionSegments = result.rays - 2u * directions;
                const auto old = SceneGILights::SegmentLimit(launch.width, launch.height, launch.spp, true);
                EXPECT_FALSE(Consistent(work, result.rays, result.hits, result.reflectedRays,
                                        launch.spp, old, result.transmissionSegments));
                ASSERT_TRUE(Consistent(work, result.rays, result.hits, result.reflectedRays,
                                       launch.spp, 64, result.transmissionSegments));
                EXPECT_TRUE(ConsistentCompletion(result));
                EXPECT_TRUE(HasSceneWork(result));
                auto impossible = result;
                ++impossible.rays;
                ++impossible.hits;
                EXPECT_FALSE(ConsistentCompletion(impossible));
                EXPECT_FALSE(HasSceneWork(impossible));
            }

            // 4K/4 spp: the same number of path segments plus one visible
            // connection on a subset of directions reaches UINT32_MAX exactly.
            auto full = SceneResult(true);
            auto& work = *full.sceneGI;
            work.receivers = 3840u * 2160u;
            constexpr uint32 last = 0xffffffffu;
            const uint32 directions = work.receivers * 4u;
            const uint32 paths = directions * 128u;
            work.shadowRays = work.shadowVisible = work.lightEvaluations = last - paths;
            full.rays = last;
            full.reflectedRays = 0x80000000u;
            full.hits = paths - 2u * directions;
            full.transmissionSegments = full.hits - work.lightEvaluations;
            ASSERT_TRUE(RepresentableLitTotals(3840, 2160, 4, 64, full.rays, full.reflectedRays, work.shadowRays));
            ASSERT_TRUE(Consistent(work, full.rays, full.hits, full.reflectedRays, 4, 64, full.transmissionSegments));
            ASSERT_TRUE(HasSceneWork(full));
            RenderDiffuseGIStats published;
            bool requested = true;
            Project(published, requested, full, Frame);
            ASSERT_TRUE(published.sceneGI);
            EXPECT_EQ(published.rays, last);

            // One more visible connection rolls the aggregate to zero. Neither
            // the completion projection nor a later clean frame may relabel it.
            auto wrapped = full;
            wrapped.rays = static_cast<uint32>(uint64{last} + 1u);
            ++wrapped.sceneGI->shadowRays;
            ++wrapped.sceneGI->shadowVisible;
            ++wrapped.sceneGI->lightEvaluations;
            --wrapped.transmissionSegments;
            EXPECT_FALSE(RepresentableLitTotals(3840, 2160, 4, 64, wrapped.rays,
                                                wrapped.reflectedRays, wrapped.sceneGI->shadowRays));
            EXPECT_FALSE(ConsistentCompletion(wrapped));
            Project(published, requested, wrapped, Frame);
            EXPECT_FALSE(published.sceneGI);
            wrapped.invalidSamples = 1;
            wrapped.failureMask = SceneGICounters::RVX_INVALID_READBACK;
            auto latest = full;
            Accept(latest, wrapped);
            full.frameSequence = full.historyFrameSequence = Frame + 1;
            Accept(latest, full);
            EXPECT_EQ(latest.frameSequence, Frame);
            EXPECT_EQ(latest.failureMask, SceneGICounters::RVX_INVALID_READBACK);
            EXPECT_FALSE(latest.sceneGI);
        }
    }
}
