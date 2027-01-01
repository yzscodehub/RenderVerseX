#pragma once

#include "RHI/RHI.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace RVX::Test::SceneGIRadianceCache
{
    using Row = std::array<uint32, 4>;
    using Table = std::vector<uint32>;
    using Color = std::array<float32, 4>;
    struct Counts
    {
        uint32 eligible{}, queries{}, hits{}, written{}, collisions{}, rejected{}, overflow{};
        uint32 reused{}, refreshed{}, verified{}, highResiduals{}, tailSegments{};
        uint32 keyMisses{}, underfilled{}, poisoned{}, failures{};
    };
    static_assert(sizeof(Counts) == 64);
    constexpr uint32 Capacity = 131072, HeaderWords = 32, RecordWords = 8;
    constexpr uint32 TableWords = HeaderWords + RecordWords * Capacity;
    constexpr uint32 Tag = 0x52444331u;
    enum Mode : uint32 { Source = 1, Fill, Verify, Reuse };
    enum Pattern : uint32
    {
        Constant, Survey, KeyLimits, Samples, Residuals, ForceRefresh, Incomplete, NoTail, DirectionSeeds
    };

    struct Parameters
    {
        std::array<uint32, 28> reserved{};
        Row frame{4, 1, 0, 0}; // Test lane count, sequence lo/hi, input pattern
        std::array<uint32, 16> scene{};
        Row control{Tag, Source, Capacity, 32};
        Row stamp{1, 0, 0, 0}; // Generation and previous sequence
        Row keys{32766, 32766, 32766, 32766};
        Color incoming{4, 0.5f, 0.125f, 0};
    };
    static_assert(sizeof(Parameters) == 256 && offsetof(Parameters, frame) == 112 &&
                  offsetof(Parameters, control) == 192 &&
                  offsetof(Parameters, stamp) == 208);

    // status = slot, one-based invocation, stage bits, requested refresh.
    // Bits 0..4 = ready, probe succeeded, hit, reuse, finish succeeded.
    struct Observation { Row key, status; Color estimate; };
    static_assert(sizeof(Observation) == 48);
    struct Result
    {
        Table table;
        std::vector<Observation> lanes;
    };

    struct Program
    {
        RHIShaderRef shader;
        RHIDescriptorSetLayoutRef bindings;
        RHIPipelineLayoutRef layout;
        RHIPipelineRef pipeline;

        void Initialize(IRHIDevice& device, const std::filesystem::path& directory)
        {
            const auto header = directory / "RayTracing" / "SceneGIRadianceCache.hlsli";
            ASSERT_TRUE(std::filesystem::is_regular_file(header));
            const std::string source = R"(
cbuffer Constants : register(b6)
{
    uint4 Reserved[7];
    uint4 GIPointLightHeader;
    uint4 Scene[4];
    uint4 GIRadianceControl;
    uint4 GIRadianceStamp;
    uint4 TestKeys;
    float4 Incoming;
};
struct Observation { uint4 key; uint4 status; float4 estimate; };
RWStructuredBuffer<Observation> Observed : register(u0);
)" + std::string("#include \"") + header.generic_string() + "\"\n" + R"(
[numthreads(64,1,1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    const uint lane = id.x;
    if (lane >= GIPointLightHeader.x) return;
    Observation result = (Observation)0;
    result.status.y = lane + 1u;
    if (!RVXRadianceReady())
    {
        Observed[lane] = result;
        return;
    }
    if (lane == 0u) RVXRadianceBegin();
    const uint pattern = GIPointLightHeader.w;
    const uint sampleId = pattern == SURVEY ? lane : TestKeys[lane & 3u];
    // More than 131072 unique suffixes with the same first three words.
    const uint face = sampleId / 65535u;
    float3 normal = face == 0 ? float3(0,0,-1) :
        normalize(float3(face == 1 ? -1 : 1, -1, -2));
    float3 position = float3(-0.0625, 0.49, (int(sampleId % 65535u) - 32767) * 0.25);
    uint instanceId = 0xffffffu;
    uint primitiveId = 0xfffffffeu;
    bool front = true;
    if (pattern == KEY_LIMITS)
    {
        if (lane == 1u) front = false;
        if (lane == 2u) instanceId = 0x1000000u;
        if (lane == 3u) primitiveId = 0xffffffffu;
        if (lane == 4u) position.x = -8192.0;
        if (lane == 5u) position.y = 8192.0;
        if (lane == 6u) position.z = asfloat(0x7fc00000u);
        if (lane == 7u) position.x = asfloat(0xff800000u);
        if (lane == 8u) normal.y = asfloat(0x7fc00000u);
        if (lane == 9u) normal.z = asfloat(0x7f800000u);
        if (lane == 10u) normal = 0.0;
    }
    result.key = RVXRadianceKey(instanceId, primitiveId, front, position, normal);
    result.status.z = 1u;
    if (any(result.key == 0u) || pattern == KEY_LIMITS)
    {
        Observed[lane] = result;
        return;
    }
    result.status.x = RVXRadianceIndex(result.key);
    const bool refresh = pattern == FORCE_REFRESH ||
        (pattern == DIRECTION_SEEDS && RVXRadianceRefresh(lane));
    result.status.w = refresh ? 1u : 0u;
    RVXRadiancePath path;
    if (RVXRadianceProbe(result.key, refresh, path))
    {
        result.status.z |= 2u | (path.found ? 4u : 0u) | (path.reuse ? 8u : 0u);
        if (path.found) result.estimate = float4(path.estimate, 1);
        if (!path.reuse)
        {
            float3 fresh = Incoming.xyz;
            if (pattern == SAMPLES) fresh.r = 1.0 + 2.0 * float(lane & 3u);
            if (pattern == RESIDUALS)
            {
                if (lane == 1u) fresh.r += 0.25;
                if (lane == 2u) fresh.r += 1.0;
                if (lane == 3u) fresh.g += 0.5;
            }
            if (RVXRadianceFinish(path, fresh, pattern == NO_TAIL ? 0u : 2u, pattern != INCOMPLETE))
                result.status.z |= 16u;
        }
    }
    Observed[lane] = result;
}
)";
            auto compiler = CreateShaderCompiler();
            ASSERT_TRUE(compiler);
            ShaderCompileOptions options;
            options.stage = RHIShaderStage::Compute;
            options.targetBackend = device.GetBackendType();
            options.targetProfile = "cs_6_0";
            options.sourcePath = "SceneGIRadianceCacheNative.hlsl";
            options.sourceCode = source.c_str();
            options.entryPoint = "CSMain";
            options.defines = {{"SURVEY", std::to_string(Survey)}, {"KEY_LIMITS", std::to_string(KeyLimits)},
                {"SAMPLES", std::to_string(Samples)}, {"RESIDUALS", std::to_string(Residuals)},
                {"FORCE_REFRESH", std::to_string(ForceRefresh)}, {"INCOMPLETE", std::to_string(Incomplete)},
                {"NO_TAIL", std::to_string(NoTail)}, {"DIRECTION_SEEDS", std::to_string(DirectionSeeds)}};
            const auto compiled = compiler->Compile(options);
            ASSERT_TRUE(compiled.success) << compiled.errorMessage;
            RHIShaderDesc desc;
            desc.stage = options.stage;
            desc.entryPoint = options.entryPoint;
            desc.bytecode = compiled.bytecode.data();
            desc.bytecodeSize = compiled.bytecode.size();
            shader = device.CreateShader(desc);
            ASSERT_TRUE(shader);
            RHIDescriptorSetLayoutDesc set;
            set.AddBinding(0, RHIBindingType::StorageBuffer, options.stage);
            set.AddBinding(6, RHIBindingType::UniformBuffer, options.stage);
            set.AddBinding(18, RHIBindingType::ShaderResourceBuffer, options.stage);
            set.AddBinding(19, RHIBindingType::StorageBuffer, options.stage);
            bindings = device.CreateDescriptorSetLayout(set);
            ASSERT_TRUE(bindings);
            RHIPipelineLayoutDesc layoutDesc;
            layoutDesc.setLayouts = {bindings.Get()};
            layout = device.CreatePipelineLayout(layoutDesc);
            ASSERT_TRUE(layout);
            RHIComputePipelineDesc pipe;
            pipe.pipelineLayout = layout.Get();
            pipe.computeShader = shader.Get();
            pipeline = device.CreateComputePipeline(pipe);
            ASSERT_TRUE(pipeline);
        }

        void Dispatch(IRHIDevice& device, const Parameters& params, const Table& previous, Result& result) const
        {
            constexpr uint32 bytes = sizeof(uint32) * TableWords;
            const uint32 count = params.frame[0];
            const auto laneBytes = count * sizeof(Observation);
            RHIBufferRef constants, history, zero;
            const auto upload = [&](RHIBufferRef& buffer, RHIBufferUsage usage, const void* data, size_t size)
            {
                RHIBufferDesc desc;
                desc.size = size;
                desc.usage = usage;
                desc.memoryType = RHIMemoryType::Upload;
                buffer = device.CreateBuffer(desc);
                ASSERT_TRUE(buffer);
                auto* mapped = buffer->Map();
                ASSERT_TRUE(mapped);
                if (data) std::memcpy(mapped, data, size);
                else std::memset(mapped, 0, size);
                ASSERT_TRUE(buffer->CommitMappedWrite());
            };
            ASSERT_NO_FATAL_FAILURE(upload(constants, RHIBufferUsage::Constant, &params, sizeof(params)));
            ASSERT_NO_FATAL_FAILURE(upload(history, RHIBufferUsage::ShaderResource,
                previous.data(), previous.size() * sizeof(uint32)));
            ASSERT_NO_FATAL_FAILURE(upload(zero, RHIBufferUsage::CopySrc, nullptr, bytes));
            RHIBufferDesc tableDesc;
            tableDesc.size = bytes;
            tableDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc | RHIBufferUsage::CopyDst;
            auto current = device.CreateBuffer(tableDesc);
            RHIBufferDesc output;
            output.size = laneBytes;
            output.stride = sizeof(Observation);
            output.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc;
            auto lanes = device.CreateBuffer(output);
            RHIBufferDesc read;
            read.size = bytes + laneBytes;
            read.usage = RHIBufferUsage::CopyDst;
            read.memoryType = RHIMemoryType::Readback;
            auto readback = device.CreateBuffer(read);
            ASSERT_TRUE(current && lanes && readback);
            RHIDescriptorSetDesc set;
            set.SetLayout(bindings.Get()).BindBuffer(0, lanes.Get()).BindBuffer(6, constants.Get(), 0, sizeof(params))
                .BindBuffer(18, history.Get()).BindBuffer(19, current.Get());
            auto descriptors = device.CreateDescriptorSet(set);
            ASSERT_TRUE(descriptors && descriptors->IsReadyForBinding(bindings.Get()));
            auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
            auto fence = device.CreateFence(0);
            ASSERT_TRUE(commands && fence);
            commands->Begin();
            commands->BufferBarrier(current.Get(), RHIResourceState::Common, RHIResourceState::CopyDest);
            commands->CopyBuffer(zero.Get(), current.Get(), 0, 0, bytes);
            commands->BufferBarrier(current.Get(), RHIResourceState::CopyDest, RHIResourceState::UnorderedAccess);
            commands->BufferBarrier(lanes.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
            commands->SetPipeline(pipeline.Get());
            commands->SetDescriptorSet(0, descriptors.Get());
            commands->Dispatch((count + 63) / 64, 1, 1);
            commands->BufferBarrier(current.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
            commands->BufferBarrier(lanes.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
            commands->CopyBuffer(current.Get(), readback.Get(), 0, 0, bytes);
            commands->CopyBuffer(lanes.Get(), readback.Get(), 0, bytes, laneBytes);
            commands->End();
            const auto submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
            ASSERT_NE(submitted, 0u);
            device.WaitForFence(fence.Get(), submitted);
            ASSERT_GE(fence->GetCompletedValue(), submitted);
            ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
            const auto* data = static_cast<const uint8*>(readback->Map());
            ASSERT_TRUE(data);
            result.table.resize(TableWords);
            result.lanes.resize(count);
            std::memcpy(result.table.data(), data, bytes);
            std::memcpy(result.lanes.data(), data + bytes, laneBytes);
            readback->Unmap();
            for (uint32 i = 0; i < count; ++i)
                ASSERT_EQ(result.lanes[i].status[1], i + 1) << "Missing GPU invocation " << i;
        }
    };

    // Hand-packed coordinates (-1,1,z) with oct pairs (63,63), (8,8)
    // and (55,8). The index and the choice of refresh lanes remain GPU decisions.
    inline Row Key(uint32 id = 32766)
    {
        constexpr uint32 oct[] = {0xfffu, 0x208u, 0x237u};
        return {0x03000000u, 0xffffffffu, 0x80017fffu, (oct[id / 65535] << 16) | (id % 65535 + 1)};
    }

    inline uint32 Offset(uint32 slot) { return HeaderWords + slot * RecordWords; }

    // The fixtures write at most one slot. Check all untouched bytes too,
    // including the entire body when every direction reused history.
    inline void Check(const Parameters& p, const Result& result, Counts counts, Row sums = {}, Row key = Key())
    {
        Table expected(TableWords);
        const Row start{Tag, p.control[1], p.frame[1], p.frame[2]};
        std::copy(start.begin(), start.end(), expected.begin());
        std::copy(p.stamp.begin(), p.stamp.end(), expected.begin() + 4);
        expected[8] = Capacity;
        expected[9] = 32;
        std::memcpy(expected.data() + 10, &counts, sizeof(counts));
        if (sums[0])
        {
            const auto slot = result.lanes[0].status[0];
            ASSERT_LT(slot, Capacity);
            const auto at = expected.begin() + Offset(slot);
            std::copy(key.begin(), key.end(), at);
            std::copy(sums.begin(), sums.end(), at + 4);
        }
        ASSERT_EQ(result.table.size(), expected.size());
        const auto diff = std::mismatch(expected.begin(), expected.end(), result.table.begin());
        if (diff.first != expected.end())
            FAIL() << "Radiance DWORD " << (diff.first - expected.begin()) << " expected "
                   << *diff.first << " observed " << *diff.second;
    }

    inline void CheckKeys(IRHIDevice& device, const Program& program, const Table& empty)
    {
        Parameters p;
        Result result;
        p.frame = {11, 1, 0, KeyLimits};
        ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, empty, result));
        ASSERT_NO_FATAL_FAILURE(Check(p, result, {}));
        Row back = Key();
        back[0] = 0x01000000u;
        ASSERT_EQ(result.lanes[0].key, Key());
        ASSERT_EQ(result.lanes[1].key, back);
        for (uint32 i = 2; i < p.frame[0]; ++i) ASSERT_EQ(result.lanes[i].key, Row{}) << i;

        // Pigeonhole a real suffix collision without duplicating the hash.
        constexpr uint32 n = Capacity + 1;
        p.frame = {n, 1, 0, Survey};
        ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, empty, result));
        ASSERT_NO_FATAL_FAILURE(Check(p, result, {.eligible=n, .tailSegments=2*n}));
        std::vector<uint32> first(Capacity, n);
        uint32 collision = Capacity;
        for (uint32 i = 0; i < n; ++i)
        {
            const auto& lane = result.lanes[i];
            ASSERT_EQ(lane.key, Key(i)) << i;
            ASSERT_EQ(lane.status[2], 19u);
            const auto slot = lane.status[0];
            ASSERT_LT(slot, Capacity);
            if (first[slot] != n && collision == Capacity)
            {
                collision = slot;
                p.keys = {first[slot], i, first[slot], i};
            }
            first[slot] = i;
        }
        ASSERT_LT(collision, Capacity);
        ::testing::Test::RecordProperty("RadianceCollisionSlot", std::to_string(collision));
        p.control[1] = Verify;
        p.frame = {64, 1, 0, Samples};
        ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, empty, result));
        const auto suffix = result.table[Offset(collision) + 3];
        const bool even = suffix == Key(p.keys[0])[3];
        const auto winner = Key(p.keys[even ? 0 : 1]);
        ASSERT_EQ(suffix, winner[3]);
        // Even lanes contributed 1 and 5, odd lanes 3 and 7. A mixed sum
        // or a winning prefix with the wrong suffix cannot pass this check.
        const Row sum{32, (even ? 3u : 5u) * 32 * 1024, 32 * 512, 32 * 128};
        ASSERT_NO_FATAL_FAILURE(Check(p, result, {.eligible=64, .written=32, .collisions=32,
            .tailSegments=128}, sum, winner));
        Result next;
        p.frame[1] = 2;
        p.stamp[2] = 1;
        ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, result.table, next));
        for (const auto& lane : next.lanes)
        {
            ASSERT_EQ(lane.status[0], collision);
            ASSERT_EQ(lane.status[2], lane.key == winner ? 23u : 19u);
            if (lane.key == winner) ASSERT_EQ(lane.estimate[0], even ? 3.f : 5.f);
        }
        const bool nextEven = next.table[Offset(collision) + 3] == Key(p.keys[0])[3];
        const Row nextSum{32, (nextEven ? 3u : 5u) * 32 * 1024, 32 * 512, 32 * 128};
        ASSERT_NO_FATAL_FAILURE(Check(p, next, {.eligible=64, .queries=64, .hits=32, .written=32,
            .collisions=32, .verified=32, .highResiduals=32, .tailSegments=128, .keyMisses=32},
            nextSum, Key(p.keys[nextEven ? 0 : 1])));
    }

    inline void CheckHistory(IRHIDevice& device, const Program& program, const Table& empty)
    {
        constexpr Color average{4.f, .5f, .125f, 1.f};
        constexpr Row four{4, 16384, 2048, 512};
        Result cold, hot;
        for (auto mode : {Fill, Verify, Reuse})
        {
            SCOPED_TRACE(uint32(mode));
            Parameters p;
            p.control[1] = mode;
            p.frame = {4, 0xffffffffu, 2, Samples};
            p.stamp = {23, 7, 0, 0};
            ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, empty, cold));
            ASSERT_NO_FATAL_FAILURE(Check(p, cold, {.eligible=4, .written=4, .tailSegments=8}, four));
            for (const auto& lane : cold.lanes) ASSERT_EQ(lane.status[2], 19u);
            if (mode == Fill) continue;

            // Re-upload exactly the completed GPU result as a separate SRV.
            // Age eight crosses a frame low-word wrap.
            p.frame = {4, 7, 3, Residuals};
            p.stamp = {23, 7, 0xffffffffu, 2};
            ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, cold.table, hot));
            for (const auto& lane : hot.lanes)
            {
                ASSERT_EQ(lane.estimate, average);
                ASSERT_EQ(lane.status[2], mode == Verify ? 23u : 15u);
            }
            if (mode == Verify)
            {
                // R deltas 0, .25, 1 and a G delta .5. Only the last two
                // exceed the relative threshold. All four fresh tails write.
                ASSERT_NO_FATAL_FAILURE(Check(p, hot, {.eligible=4, .queries=4, .hits=4, .written=4,
                    .verified=4, .highResiduals=2, .tailSegments=8}, {4, 17664, 2560, 512}));
                p.frame[3] = Incomplete;
                ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, cold.table, hot));
                ASSERT_NO_FATAL_FAILURE(Check(p, hot, {.eligible=4, .queries=4, .hits=4,
                    .tailSegments=8, .failures=4}));
                for (const auto& lane : hot.lanes) ASSERT_EQ(lane.status[2], 7u);
                continue;
            }
            ASSERT_NO_FATAL_FAILURE(Check(p, hot, {.eligible=4, .queries=4, .hits=4, .reused=4}));
            p.frame[3] = ForceRefresh;
            p.incoming[0] = 8.f;
            ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, cold.table, hot));
            ASSERT_NO_FATAL_FAILURE(Check(p, hot, {.eligible=4, .queries=4, .hits=4, .written=4,
                .refreshed=4, .verified=4, .highResiduals=4, .tailSegments=8}, {4, 32768, 2048, 512}));
            p.frame = {256, 7, 3, DirectionSeeds};
            ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, cold.table, hot));
            uint32 fresh = 0;
            for (const auto& lane : hot.lanes)
            {
                ASSERT_EQ(lane.estimate, average);
                ASSERT_EQ(lane.status[2], lane.status[3] ? 23u : 15u);
                fresh += lane.status[3];
            }
            ASSERT_GT(fresh, 0u);
            ASSERT_LT(fresh, 256u);
            ASSERT_NO_FATAL_FAILURE(Check(p, hot, {.eligible=256, .queries=256, .hits=256, .written=fresh,
                .reused=256-fresh, .refreshed=fresh, .verified=fresh, .highResiduals=fresh, .tailSegments=2*fresh},
                {fresh, 8192*fresh, 512*fresh, 128*fresh}));

            const auto reject = [&](const Parameters& invalid, const Table& table)
            {
                ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, invalid, table, hot));
                for (const auto& lane : hot.lanes) ASSERT_EQ(lane.status[2], 0u);
                ASSERT_TRUE(std::all_of(hot.table.begin(), hot.table.end(), [](uint32 v) { return !v; }));
            };
            auto invalid = p;
            ++invalid.frame[1]; // Age nine
            ASSERT_NO_FATAL_FAILURE(reject(invalid, cold.table));
            invalid.frame = {4, 0xffffffffu, 2, Constant}; // Self
            ASSERT_NO_FATAL_FAILURE(reject(invalid, cold.table));
            invalid.frame = {4, 7, 2, Constant}; // Future frame, apparent low-word age eight
            ASSERT_NO_FATAL_FAILURE(reject(invalid, cold.table));
            invalid = p;
            ++invalid.stamp[1]; // Same low generation, changed geometry or lighting generation
            ASSERT_NO_FATAL_FAILURE(reject(invalid, cold.table));
            invalid = p;
            invalid.control[1] = Verify;
            ASSERT_NO_FATAL_FAILURE(reject(invalid, cold.table));
            ASSERT_NO_FATAL_FAILURE(reject(p, empty));
            cold.table[25] = 1;
            ASSERT_NO_FATAL_FAILURE(reject(p, cold.table));
        }
    }
    inline void CheckLimits(IRHIDevice& device, const Program& program, const Table& empty)
    {
        Parameters p;
        p.control[1] = Reuse;
        p.frame[0] = 1;
        Result prior, next;
        const auto query = [&](Counts counts, Row sums, uint32 flags)
        {
            Parameters q;
            q.frame = {1, 2, 0, Constant};
            q.control[1] = Reuse;
            q.stamp[2] = 1;
            ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, q, prior.table, next));
            ASSERT_NO_FATAL_FAILURE(Check(q, next, counts, sums));
            ASSERT_EQ(next.lanes[0].status[2], flags);
        };
        constexpr Row one{1, 4096, 512, 128};
        for (uint32 n : {1u, 3u})
        {
            p.frame[0] = n;
            ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, empty, prior));
            ASSERT_NO_FATAL_FAILURE(Check(p, prior, {.eligible=n, .written=n, .tailSegments=2*n},
                {n, 4096*n, 512*n, 128*n}));
            ASSERT_NO_FATAL_FAILURE(query({.eligible=1, .queries=1, .written=1, .tailSegments=2, .underfilled=1},
                one, 19));
        }

        constexpr uint32 limit = 16384, poison = 0x80000000u;
        constexpr float32 peak = 262143.f / 1024.f;
        p.incoming = {peak, peak, peak, 0};
        for (const uint32 n : {limit, limit + 1})
        {
            p.frame[0] = n;
            ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, empty, prior));
            // 16384 * 262143 = 0xffffc000. A further sample must poison
            // the cell without wrapping the sum or entering the average.
            const uint32 count = n == limit ? n : poison | n;
            ASSERT_NO_FATAL_FAILURE(Check(p, prior, {.eligible=n, .written=limit, .overflow=n-limit,
                .tailSegments=2*n}, {count, 0xffffc000u, 0xffffc000u, 0xffffc000u}));
            if (n == limit)
            {
                ASSERT_NO_FATAL_FAILURE(query({.eligible=1, .queries=1, .hits=1, .reused=1}, {}, 15));
                const Color maxColor{peak, peak, peak, 1};
                ASSERT_EQ(next.lanes[0].estimate, maxColor);
            }
            else
            {
                ASSERT_NO_FATAL_FAILURE(query({.eligible=1, .queries=1, .written=1, .tailSegments=2, .poisoned=1},
                    one, 19));
            }
        }

        p.incoming[1] = 256.f;
        p.frame[0] = 1;
        ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, empty, prior));
        ASSERT_NO_FATAL_FAILURE(Check(p, prior, {.eligible=1, .overflow=1, .tailSegments=2}, {poison, 0, 0, 0}));
        ASSERT_NO_FATAL_FAILURE(query({.eligible=1, .queries=1, .written=1, .tailSegments=2, .poisoned=1}, one, 19));

        // Keep the observed matching key. Override only the counter or
        // fixed-point sums, with no poison bit to explain the invalid data.
        const auto offset = Offset(prior.lanes[0].status[0]);
        for (Row bad : {Row{}, Row{limit + 1, 0, 0, 0}, Row{4, 0, 0, 4 * 262143 + 1}})
        {
            std::copy(bad.begin(), bad.end(), prior.table.begin() + offset + 4);
            ASSERT_NO_FATAL_FAILURE(query({.eligible=1, .queries=1, .failures=1}, {}, 1));
        }
        const Row valid{4, 16384, 2048, 512};
        std::copy(valid.begin(), valid.end(), prior.table.begin() + offset + 4);
        for (uint32 word = 0; word < 4; ++word)
        {
            prior.table[offset + word] ^= 1u;
            ASSERT_NO_FATAL_FAILURE(query({.eligible=1, .queries=1, .written=1, .tailSegments=2, .keyMisses=1},
                one, 19));
            prior.table[offset + word] ^= 1u;
        }
        p.incoming = {1, 1, 1, 0};
        p.frame[3] = Incomplete;
        ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, empty, prior));
        ASSERT_NO_FATAL_FAILURE(Check(p, prior, {.eligible=1, .rejected=1, .tailSegments=2}));
        p.frame[3] = NoTail;
        ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, p, empty, prior));
        ASSERT_NO_FATAL_FAILURE(Check(p, prior, {.eligible=1, .failures=1}));
        ASSERT_EQ(prior.lanes[0].status[2], 3u);
    }

    inline void Run(IRHIDevice& device, const std::filesystem::path& directory)
    {
        Program program;
        ASSERT_NO_FATAL_FAILURE(program.Initialize(device, directory));
        const Table empty(HeaderWords);
        ASSERT_NO_FATAL_FAILURE(CheckKeys(device, program, empty));
        ASSERT_NO_FATAL_FAILURE(CheckHistory(device, program, empty));
        ASSERT_NO_FATAL_FAILURE(CheckLimits(device, program, empty));
    }
} // namespace RVX::Test::SceneGIRadianceCache

namespace RVX::Test
{
    inline void ValidateSceneGIRadianceCacheNative(IRHIDevice& device, const std::filesystem::path& directory)
    {
        ASSERT_FALSE(directory.empty());
        ::testing::Test::RecordProperty("Adapter", device.GetCapabilities().adapterName);
        ::testing::Test::RecordProperty("Driver", device.GetCapabilities().driverVersion);
        SceneGIRadianceCache::Run(device, directory);
        device.WaitIdle();
        const auto validation = device.GetNativeValidationDiagnostics();
        ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
        EXPECT_EQ(validation.errorCount, 0u);
        EXPECT_EQ(validation.warningCount, 0u);
        EXPECT_EQ(validation.corruptionCount, 0u);
    }
} // namespace RVX::Test
