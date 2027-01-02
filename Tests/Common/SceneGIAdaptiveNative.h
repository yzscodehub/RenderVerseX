#pragma once

#include "SceneGIGatherNative.h"

#include "Core/MathTypes.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <vector>

namespace RVX::Test::SceneGIAdaptive
{
    using namespace SceneGIGather;

    // A and B split tile zero down the middle. At seed 17 the left
    // candidate wins the 32:32 tie. B remains entirely in the fallback mask.
    // Also put nine receivers in the bottom-right incomplete tile.
    inline Fixture Boards(bool reverse, bool masked)
    {
        Fixture f(reverse);
        f.response.fill({});
        f.depth.fill(reverse ? 0.f : 1.f);
        f.material.fill(0);
        f.velocity.fill(0);
        f.materials[2].textureFlags = uint32(MaterialTextureFlags::HasBaseColor);
        for (uint32 i = 0; i < Width * Height; ++i)
        {
            const auto x = i % Width, y = i / Width;
            if (!(x < 8 && y < 8) && !(x >= 24 && y >= 24)) continue;
            f.material[i] = x < 4 ? 1 : masked ? 2 : 3;
            f.depth[i] = reverse ? .25f : .75f;
            f.response[i] = {0x3400, 0x3800, 0x3000, 0x3c00};
        }
        return f;
    }

    // Exercise the production helpers on a real pair of GPU-generated plan
    // planes. No ray traversal or production scene visibility is simulated.
    inline void CheckHelpers(IRHIDevice& device, const std::filesystem::path& directory,
                             const Plan& original, const AdaptiveFrame& frame)
    {
        const auto path = directory / "RayTracing" / "SceneGIAdaptive.hlsli";
        ASSERT_TRUE(std::filesystem::is_regular_file(path));
        const std::string source = "#include \"" + path.generic_string() + "\"\n" + R"(
struct Tile { uint4 original; uint4 extra; };
struct Observation { uint4 lanes; uint4 status; float4 mean; uint4 validation; };
StructuredBuffer<Tile> Tiles : register(t0);
RWStructuredBuffer<Observation> Observed : register(u1);

[numthreads(64, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    const uint q = id.x & 15u;
    const uint phase = id.x >> 4u;
    const uint orientation = RVXAdaptiveOrientation(0u, q, phase);
    Observation o;
    uint inverse = 0u;
    [unroll] for (uint i = 0u; i < 4u; ++i)
    {
        o.lanes[i] = RVXAdaptiveLane(q, orientation, i);
        inverse |= RVXAdaptiveQuad(o.lanes[i]) << (i * 8u);
    }
    float4 a = float4(.25, .5, .125, 10);
    float4 b = float4(.375, .5, .125, 10);
    float limit = .1;
    if (q == 1u) a.w = .1;                     // Exact near boundary
    if (q == 2u) b.w = -2;                     // Transmission
    if (q == 3u) a.w = 1;                      // Different first distances
    if (q == 4u) a.w = 65504;
    if (q == 5u) { a.w = 65504; b.w = 65504; }
    if (q == 6u) b.r = 1;
    if (q == 7u) b.b = 0;                      // Variance in only one channel
    if (q == 8u) a.r = -1;
    if (q == 9u) a.g = asfloat(0x7fc00000u);
    if (q == 10u) b.w = asfloat(0x7f800000u);
    if (q == 11u) limit = 0;
    if (q == 12u) b.w = 13.6;
    if (q == 13u) b.w = 13.4;
    if (q == 14u) b = a;
    const bool unsafePath = q == 15u;
    const uint ab = RVXAdaptiveDecision(a, b, unsafePath, limit);
    const uint ba = RVXAdaptiveDecision(b, a, unsafePath, limit);
    // 2^-24 is the smallest positive binary16 value. A single black
    // sample next to it passed the old absolute spread tolerance of 1e-5.
    const float tiny = asfloat(0x33800000u);
    float4 x = float4(0, 0, 0, 10);
    float4 y = x;
    if (q == 1u) y.r = tiny;
    if (q == 2u) y.g = tiny;
    if (q == 3u) y.b = tiny;
    if (q == 4u) { x.r = tiny; y.r = tiny; }
    if (q == 5u) { x.g = tiny; y.g = tiny; }
    if (q == 6u) { x.b = tiny; y.b = tiny; }
    if (q == 7u) { x.rgb = .25; y.rgb = .375; }
    if (q == 8u) x.w = .1;                     // Near contact wins over black
    if (q == 9u) y.w = -2;                     // Transmission also wins
    if (q == 10u) y.w = 65504;                 // Mixed sky and hit
    if (q == 11u) { x.w = 65504; y.w = 65504; }
    if (q == 12u) x.r = asfloat(0x80000000u);  // Signed zero is black
    if (q == 13u) { x.r = tiny; y.b = tiny; }  // Both have positive energy
    if (q == 14u) { x.g = .125; y.g = .5; }   // Existing variance rule
    const uint xy = RVXAdaptiveDecision(x, y, q == 15u, .1);
    const uint yx = RVXAdaptiveDecision(y, x, q == 15u, .1);
    o.status = uint4(RVXAdaptiveBase(q), orientation, inverse,
                     ab | (ba << 8u) | (xy << 16u) | (yx << 24u));
    o.mean = RVXAdaptiveEstimate(float4(.25,.5,.125,10), float4(.375,.5,.125,10));

    const uint2 extent = uint2(27,27);
    const uint2 tile = uint2(q % 4u, q / 4u);
    Tile t = Tiles[q];
    const bool valid = RVXAdaptivePlanValid(t.original, t.extra, tile, extent, 17u);
    uint4 broken = t.extra;
    broken.w ^= 1u;
    const bool badTag = RVXAdaptivePlanValid(t.original, broken, tile, extent, 17u);
    const bool stale = RVXAdaptivePlanValid(t.original, t.extra, tile, extent, 18u);
    // Valid checksum, illegal fields. Tile 0 bit 0 overlaps a probe.
    // Tile 15 contains a whole fallback quad but is clipped by the view.
    broken = t.extra;
    if (q == 0u || q == 15u) broken.x |= 1u;
    else if (q == 1u) broken.y = 1u;
    else if (q == 2u) broken.x |= 0x10000u;
    else broken.z = asuint(-1.0);
    broken.w = RVXAdaptiveTag(t.original, tile, extent, 17u, broken.xyz);
    const bool badData = RVXAdaptivePlanValid(t.original, broken, tile, extent, 17u);
    o.validation = uint4(valid, badTag, stale, badData);
    Observed[id.x] = o;
}
)";
        Program helper;
        RHIDescriptorSetLayoutDesc bindings;
        bindings.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
        bindings.AddBinding(1, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
        ASSERT_NO_FATAL_FAILURE(helper.Compile(device, "SceneGIAdaptiveNative.hlsl", source, bindings));

        struct Tile { Row original, extra; };
        struct Observation { Row lanes, status; std::array<float32, 4> mean; Row validation; };
        static_assert(sizeof(Tile) == 32 && sizeof(Observation) == 64);
        std::array<Tile, 16> tiles;
        for (uint32 i = 0; i < tiles.size(); ++i) tiles[i] = {original[i], frame.extra[i]};
        RHIBufferDesc upload;
        upload.size = sizeof(tiles);
        upload.stride = sizeof(Tile);
        upload.memoryType = RHIMemoryType::Upload;
        upload.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        auto input = device.CreateBuffer(upload);
        ASSERT_TRUE(input);
        auto* mapped = input->Map();
        ASSERT_TRUE(mapped);
        std::memcpy(mapped, tiles.data(), sizeof(tiles));
        ASSERT_TRUE(input->CommitMappedWrite());
        constexpr uint32 count = 16 * 128;
        RHIBufferDesc out;
        out.size = sizeof(Observation) * count;
        out.stride = sizeof(Observation);
        out.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc;
        auto output = device.CreateBuffer(out);
        RHIBufferDesc read;
        read.size = out.size;
        read.usage = RHIBufferUsage::CopyDst;
        read.memoryType = RHIMemoryType::Readback;
        auto readback = device.CreateBuffer(read);
        ASSERT_TRUE(output && readback);
        RHIDescriptorSetDesc set;
        set.SetLayout(helper.bindings.Get()).BindBuffer(0, input.Get()).BindBuffer(1, output.Get());
        auto descriptors = device.CreateDescriptorSet(set);
        ASSERT_TRUE(descriptors && descriptors->IsReadyForBinding(helper.bindings.Get()));
        auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
        auto fence = device.CreateFence(0);
        ASSERT_TRUE(commands && fence);
        commands->Begin();
        commands->BufferBarrier(output.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
        commands->SetPipeline(helper.pipeline.Get());
        commands->SetDescriptorSet(0, descriptors.Get());
        commands->Dispatch(count / 64, 1, 1);
        commands->BufferBarrier(output.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
        commands->CopyBuffer(output.Get(), readback.Get(), 0, 0, out.size);
        commands->End();
        const auto submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
        ASSERT_NE(submitted, 0u);
        device.WaitForFence(fence.Get(), submitted);
        ASSERT_GE(fence->GetCompletedValue(), submitted);
        ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
        std::vector<Observation> results(count);
        const auto* data = readback->Map();
        ASSERT_TRUE(data);
        std::memcpy(results.data(), data, results.size() * sizeof(Observation));
        readback->Unmap();

        constexpr uint32 decision[] = {3, 1, 1, 1, 1, 3, 2, 2, 1, 1, 1, 1, 1, 3, 3, 1};
        // Black or single-black pairs require variance fallback (2). Existing
        // contact guards (1) have priority. Nonzero, low-spread pairs share (3).
        constexpr uint32 darkDecision[] = {2, 2, 2, 2, 3, 3, 3, 3, 1, 1, 1, 2, 2, 3, 2, 1};
        constexpr std::array<float32, 4> mean{.3125f, .5f, .125f, 1.f};
        constexpr Row valid{1, 0, 0, 0};
        for (uint32 q = 0; q < 16; ++q)
        {
            SCOPED_TRACE(q);
            const auto base = 16 * (q / 4) + 2 * (q % 4);
            for (uint32 block = 0; block < 128; block += 64)
            {
                std::array<uint32, 8> strata{};
                for (uint32 phase = block; phase < block + 64; ++phase)
                {
                    const auto& o = results[16 * phase + q];
                    const auto diagonal = o.status[1];
                    ASSERT_LE(diagonal, 1u);
                    const Row expected = diagonal ? Row{base+1, base+8, base, base+9} :
                                                    Row{base, base+9, base+1, base+8};
                    ASSERT_EQ(o.lanes, expected);
                    ASSERT_EQ(o.status[0], base);
                    ASSERT_EQ(o.status[2], q * 0x01010101u);
                    ASSERT_EQ(o.status[3] & 0xffffu, decision[q] * 0x101u);
                    ASSERT_EQ(o.status[3] >> 16u, darkDecision[q] * 0x101u);
                    ASSERT_EQ(o.mean, mean);
                    ASSERT_EQ(o.validation, valid);
                    if (phase & 1u) ASSERT_NE(diagonal, results[16 * (phase-1) + q].status[1]);
                    if (phase == 17 && ((frame.extra[0][0] >> q) & 1u))
                        ASSERT_EQ(diagonal, (frame.counters[87] >> (16 + q)) & 1u);
                    strata[phase & 7u] += diagonal;
                }
                for (auto n : strata) ASSERT_EQ(n, 4u);
            }
        }
    }

    // Re-run the legacy kernel on exactly the same inputs. The original
    // packed plan, first 48 counters and gather pixels must remain bit exact.
    inline void Compare(IRHIDevice& device, const Program& original, const Program& adaptive,
                        const Program& gather, const Fixture& fixture, AdaptiveFrame& frame, Result& result)
    {
        Result baseline;
        ASSERT_NO_FATAL_FAILURE(Dispatch(device, original, gather, fixture, baseline));
        ASSERT_NO_FATAL_FAILURE(Dispatch(device, adaptive, gather, fixture, result, nullptr, &frame));
        ASSERT_EQ(result.plan, baseline.plan);
        ASSERT_EQ(result.planned, baseline.planned);
        ASSERT_EQ(result.resolved, baseline.resolved);
        ASSERT_EQ(result.resolved[47], 0u);
        ASSERT_EQ(result.image, baseline.image);
        const bool hole = fixture.response[5 + 3 * Width][3] == 0;
        ASSERT_EQ(result.plan[0][0], hole ? 0xd0f0f0f0u : 0xf0f0f0f0u);
        ASSERT_EQ(result.plan[0][1], 0xf0f0f0f0u);
        ASSERT_EQ(result.plan[0][3], 1u);
        ASSERT_EQ(result.plan[15][0], 0x00070707u);
        ASSERT_EQ(result.plan[15][1], 0u);
        ASSERT_EQ(frame.current[12 + 12 * GuideWidth], Row{});
        ASSERT_EQ(frame.extra[15][0], 0u);
        if (!frame.capture) return;

        // Reconstruct the counters from the independent per-tile diagnostic
        // suffix. No tracing stage has run yet, so all decisions remain zero.
        std::array<uint32, 7> counts{};
        for (uint32 tile = 0; tile < result.plan.size(); ++tile)
        {
            SCOPED_TRACE(tile);
            const auto* map = frame.counters.data() + 80 + 8 * tile;
            for (uint32 j = 0; j < 4; ++j) ASSERT_EQ(map[j], result.plan[tile][j]);
            ASSERT_EQ(map[6], 0u);
            const auto masked = map[7] & 0xffffu;
            uint32 candidates = 0;
            for (uint32 q = 0; q < 16; ++q)
            {
                const auto reason = (map[4 + q / 8] >> (4 * (q % 8))) & 15u;
                const auto bits = 0x303u << (16 * ((q / 4) % 2) + 2 * (q % 4));
                const bool full = tile == 0 && (map[q / 8] & bits) == bits;
                ASSERT_EQ(reason != 0, full) << q;
                ASSERT_LE(reason, 6u);
                if (!full)
                {
                    ASSERT_EQ(masked & (1u << q), 0u);
                    continue;
                }
                ++counts[0];
                ++counts[reason < 5 ? reason : 5];
                if (reason >= 5)
                {
                    candidates |= 1u << q;
                    ASSERT_EQ(bool(masked & (1u << q)), reason == 6);
                    if (reason == 6) ++counts[6];
                }
            }
            ASSERT_EQ(frame.extra[tile][0], candidates);
            ASSERT_EQ(frame.extra[tile][1], masked & candidates);
            ASSERT_EQ((map[7] >> 16) & ~candidates, 0u);
            ASSERT_EQ(std::bit_cast<float32>(frame.extra[tile][2]), .05f);
        }
        for (uint32 i = 0; i < counts.size(); ++i)
            ASSERT_EQ(frame.counters[52 + i], counts[i]) << "Counter " << 52 + i;
        for (uint32 i = 48; i < 80; ++i)
            if (i < 52 || i > 58) ASSERT_EQ(frame.counters[i], 0u) << i;
    }

    inline void CheckReprojection(IRHIDevice& device, const Program& original, const Program& adaptive,
                                  const Program& gather, bool reverse)
    {
        // q6 covers (4..5,2..3) on a ten-metre wall. Produce every previous
        // guide below with Plan8, including the occluder, hole and slot swap.
        enum Scenario : uint32 { Stable, Uncovered, PriorHole, SlotSwap, PanInside, PanOutside };
        constexpr uint32 q6 = 2 + GuideWidth, q11 = 3 + 2 * GuideWidth;
        for (auto scenario : {Stable, Uncovered, PriorHole, SlotSwap, PanInside, PanOutside})
        {
            SCOPED_TRACE(uint32(scenario));
            const bool pan = scenario == PanInside || scenario == PanOutside;
            const float32 dx = pan ? (scenario == PanInside ? 15.875f : 16.125f) : .25f;
            const float32 dy = .25f;
            auto now = Boards(reverse, false);
            now.materials[4].materialTableIndex = 4; // A second valid, visually identical material
            auto before = now;
            const auto s = now.params.inverseVP[0];
            const auto shiftX = 2 * dx / Width, shiftY = -2 * dy / Height;
            before.params.inverseVP[12] = -s * shiftX;
            before.params.inverseVP[13] = -s * shiftY;
            before.params.extent[3] = 16;
            before.params.flags = {0, 2, 0, 0};
            now.params.previousVP = {1/s,0,0,0, 0,1/s,0,0, shiftX,shiftY,
                                     reverse ? -.25f : 1.25f,1, 0,0,reverse ? 5.f : -5.f,0};
            now.params.flags = {1, 2, 42, 0};
            now.velocity.fill(glm::packHalf2x16(Vec2{-shiftX, -shiftY}));
            if (pan)
            {
                // The old *unprojected* location has the wrong slot. The
                // projected taps of q6 all land on slot 3 in tile (2,0)
                // for both offsets; only one is inside the 16 px radius.
                for (uint32 y = 0; y < 8; ++y)
                for (uint32 x = 0; x < 8; ++x)
                {
                    const auto i = x + Width * y;
                    if (x >= 4) before.material[i] = 4;
                    before.material[i + 16] = 3;
                    before.depth[i + 16] = before.depth[i];
                    before.response[i + 16] = before.response[i];
                }
            }
            if (scenario == PriorHole) before.response[5 + 3 * Width] = {};
            for (uint32 y = 2; y <= 3; ++y)
            for (uint32 x = 4; x <= 5; ++x)
            {
                const auto i = x + Width * y;
                if (scenario == SlotSwap) before.material[i] = 4;
                if (scenario != Uncovered) continue;
                // A same-material 20/3 m occluder moved two pixels down
                // and right, revealing the original wall in its old location.
                const auto j = i + 2 + 2 * Width;
                before.depth[i] = now.depth[j] = .5f;
                now.velocity[j] = glm::packHalf2x16(Vec2{4.f / Width - shiftX, -4.f / Height - shiftY});
            }
            AdaptiveFrame prior, current;
            Result result;
            ASSERT_NO_FATAL_FAILURE(Compare(device, original, adaptive, gather, before, prior, result));
            ASSERT_EQ(prior.counters[57], 0u);
            ASSERT_EQ(prior.current[q6][0], scenario == PriorHole ? 0u : pan || scenario == SlotSwap ? 4u : 3u);
            if (scenario != PriorHole)
                ASSERT_NEAR(std::bit_cast<float32>(prior.current[q6][1]),
                            scenario == Uncovered ? 20.f / 3.f : 10.f, 1.e-5f);
            if (pan)
            {
                ASSERT_EQ(result.plan[2][3], 3u);
                ASSERT_EQ((result.plan[2][2] >> 6) & 127u, 64u);
                for (uint32 y : {1u, 2u})
                    for (uint32 x : {9u, 10u, 11u}) ASSERT_EQ(prior.current[x + y * GuideWidth][0], 3u);
            }
            current.previous = prior.current;
            ASSERT_NO_FATAL_FAILURE(Compare(device, original, adaptive, gather, now, current, result));
            const bool eligible = scenario == Stable || scenario == PanInside;
            ASSERT_EQ((current.counters[84] >> 24) & 15u, eligible ? 5u : 4u);
            ASSERT_EQ((current.extra[0][0] >> 6) & 1u, uint32(eligible));
            ASSERT_EQ(current.current[q6][0], 3u);
            ASSERT_NEAR(std::bit_cast<float32>(current.current[q6][1]), 10.f, 1.e-5f);
            ASSERT_EQ(current.counters[52], 8u);
            ASSERT_EQ(current.counters[55], scenario == Uncovered ? 1u : 0u);
            if (scenario == Uncovered)
            {
                ASSERT_EQ((current.counters[85] >> 12) & 15u, 3u); // q11 is the moving occluder.
                ASSERT_EQ(current.current[q11], Row{});
            }
            if (pan) ASSERT_EQ(current.extra[0][0], eligible ? 0x0cccu : 0u);
        }
    }

    inline void Run(IRHIDevice& device, const std::filesystem::path& directory)
    {
        Program original, adaptive, gather;
        ASSERT_NO_FATAL_FAILURE(original.Initialize(device, directory, true));
        ASSERT_NO_FATAL_FAILURE(adaptive.Initialize(device, directory, true, true));
        ASSERT_NO_FATAL_FAILURE(gather.Initialize(device, directory, false));
        for (bool reverse : {false, true})
        {
            SCOPED_TRACE(reverse);
            ASSERT_NO_FATAL_FAILURE(CheckReprojection(device, original, adaptive, gather, reverse));
        }
        constexpr uint32 candidates = (1u << 2) | (1u << 6) | (1u << 10);
        constexpr uint32 normal = 512u | (512u << 10);
        constexpr uint32 center = 2 + GuideWidth, tap = 3 + 2 * GuideWidth;
        for (const bool reverse : {false, true})
        for (const bool masked : {false, true})
        {
            SCOPED_TRACE(reverse);
            SCOPED_TRACE(masked);
            const uint32 slot = masked ? 2 : 3;
            auto f = Boards(reverse, masked);
            const auto s = f.params.inverseVP[0];
            // A quarter-pixel offset keeps the four taps away from all
            // floor boundaries. The previous frame uses the matching inverse.
            auto prior = f;
            prior.params.inverseVP[12] = -s * .5f / Width;
            prior.params.inverseVP[13] = s * .5f / Height;
            prior.params.extent[3] = 16;
            prior.params.flags = {0, 1, 0, 0};
            AdaptiveFrame cold;
            Result result;
            ASSERT_NO_FATAL_FAILURE(Compare(device, original, adaptive, gather, prior, cold, result));
            ASSERT_EQ(result.planned[40], 41u);
            ASSERT_EQ(result.planned[45], 1u);
            ASSERT_EQ(result.planned[46], 73u);
            ASSERT_EQ(result.resolved[41], 32u);
            ASSERT_EQ(result.resolved[42], 41u);
            ASSERT_EQ(cold.counters[52], 8u);
            ASSERT_EQ(cold.counters[56], 8u);
            ASSERT_EQ(cold.counters[57], 0u);
            ASSERT_EQ(cold.counters[87], masked ? 0xccccu : 0u);
            ASSERT_EQ(cold.current[0][0], 1u); // Probe-supported guide
            ASSERT_EQ(cold.current[center][0], slot);
            ASSERT_EQ(cold.current[center][3], normal);
            for (uint32 i : {1u, 2u})
                ASSERT_NEAR(std::bit_cast<float32>(cold.current[center][i]), 10.f, 1.e-5f);

            f.params.previousVP = {1/s,0,0,0, 0,1/s,0,0, .5f/Width,-.5f/Height,
                                   reverse ? -.25f : 1.25f,1, 0,0,reverse ? 5.f : -5.f,0};
            f.params.flags = {1, 1, 42, 0};
            AdaptiveFrame warm;
            warm.previous = cold.current;
            ASSERT_NO_FATAL_FAILURE(Compare(device, original, adaptive, gather, f, warm, result));
            // The outer column and last row touch sky in the preceding
            // frame's four-tap footprint. Only q=2,6,10 are covered.
            ASSERT_EQ(warm.extra[0][0], candidates);
            ASSERT_EQ(warm.extra[0][1], masked ? candidates : 0u);
            ASSERT_EQ(warm.counters[52], 8u);
            ASSERT_EQ(warm.counters[56], 5u);
            ASSERT_EQ(warm.counters[57], 3u);
            ASSERT_EQ(warm.counters[58], masked ? 3u : 0u);
            if (!reverse && !masked)
            {
                ASSERT_NO_FATAL_FAILURE(CheckHelpers(device, directory, result.plan, warm));
            }
            f.params.flags[1] = 2;
            AdaptiveFrame clock;
            clock.previous = cold.current;
            clock.capture = false;
            ASSERT_NO_FATAL_FAILURE(Compare(device, original, adaptive, gather, f, clock, result));
            ASSERT_EQ(clock.extra, warm.extra);
            ASSERT_EQ(clock.current, warm.current);
            ASSERT_TRUE(std::equal(clock.counters.begin(), clock.counters.begin() + 80, warm.counters.begin()));

            enum Fault : uint32
            {
                MixedSlot, Transmitting, ThinWall, Grazing, NormalChange, Moving, Hole,
                NoHistory, NoMatrix, Exposed, PriorSlot, PriorDepth, PriorNormal, CorruptGuide
            };
            struct Case { Fault fault; uint32 reason; };
            constexpr Case tests[] = {
                {MixedSlot,2}, {Transmitting,2}, {ThinWall,1}, {Grazing,1}, {NormalChange,1},
                {Moving,3}, {Hole,0}, {NoHistory,4}, {NoMatrix,4}, {Exposed,4}, {PriorSlot,4},
                {PriorDepth,4}, {PriorNormal,4}, {CorruptGuide,4}
            };
            for (const auto [fault, reason] : tests)
            {
                SCOPED_TRACE(uint32(fault));
                auto input = f;
                AdaptiveFrame test;
                test.previous = cold.current;
                // Pixel (5,3) is in q6. Its far bilinear tap is in a
                // different previous guide cell than its own projected centre.
                constexpr auto i = 5 + 3 * Width;
                switch (fault)
                {
                case MixedSlot: input.material[i] = 1; break;
                case Transmitting: input.materials[slot].thinTransmissionParams.x = .5f; break;
                case ThinWall: input.depth[i] = reverse ? .249f : .751f; break; // 20 mm
                case Grazing: input.normal[i] = {255, 128, 128, 0}; break;
                case NormalChange: input.normal[i] = {0, 220, 128, 0}; break;
                case Moving: input.velocity[i] = 0x3800; break;
                case Hole: input.response[i] = {}; break;
                case NoHistory: input.params.flags[2] = 0; break;
                case NoMatrix: input.params.flags[0] = 0; break;
                case Exposed: test.previous[tap] = {}; break;
                case PriorSlot: test.previous[tap][0] = 1; break;
                case PriorDepth: test.previous[tap][1] = test.previous[tap][2] = std::bit_cast<uint32>(9.f); break;
                case PriorNormal: test.previous[tap][3] = normal | (1023u << 20); break;
                case CorruptGuide: test.previous[tap][1] = 0x7fc00000u; break;
                }
                ASSERT_NO_FATAL_FAILURE(Compare(device, original, adaptive, gather, input, test, result));
                ASSERT_EQ((test.counters[84] >> 24) & 15u, reason);
                ASSERT_EQ(test.extra[0][0] & (1u << 6), 0u);
                ASSERT_EQ(test.current[center][0], reason == 4 ? slot : 0u);
                ASSERT_EQ(test.counters[52], fault == Hole ? 7u : 8u);
            }
        }
    }
} // namespace RVX::Test::SceneGIAdaptive

namespace RVX::Test
{
    inline void ValidateSceneGIAdaptiveNative(IRHIDevice& device, const std::filesystem::path& directory)
    {
        ASSERT_FALSE(directory.empty());
        ::testing::Test::RecordProperty("Adapter", device.GetCapabilities().adapterName);
        ::testing::Test::RecordProperty("Driver", device.GetCapabilities().driverVersion);
        SceneGIAdaptive::Run(device, directory);
        device.WaitIdle();
        const auto validation = device.GetNativeValidationDiagnostics();
        ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
        EXPECT_EQ(validation.errorCount, 0u);
        EXPECT_EQ(validation.warningCount, 0u);
        EXPECT_EQ(validation.corruptionCount, 0u);
    }
} // namespace RVX::Test
