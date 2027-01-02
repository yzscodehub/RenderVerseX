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

namespace RVX::Test::SceneGISurfaceCache
{
    using Row = std::array<uint32, 4>;
    using Table = std::vector<uint32>;
    using Record = std::array<uint32, 12>;
    using Counts = std::array<uint32, 10>;
    constexpr uint32 Capacity = 65536, HeaderWords = 32, RecordWords = 12;
    constexpr uint32 TableWords = HeaderWords + RecordWords * Capacity;
    constexpr uint32 Tag = 0x53464331u;
    enum Mode : uint32 { Source = 1, Fill, Verify, Reuse };

    struct Parameters
    {
        std::array<uint32, 28> reserved{};
        Row frame{4, 1, 0, 0}; // Test lane count, sequence lo/hi, unused
        std::array<uint32, 16> scene{};
        Row control{Tag, Source, Capacity, 48};
        Row stamp{1, 0, 0, 0}; // Generation and previous sequence
        Row keys{};
        Row padding{};
    };
    static_assert(sizeof(Parameters) == 256 && offsetof(Parameters, frame) == 112 &&
                  offsetof(Parameters, control) == 192 &&
                  offsetof(Parameters, stamp) == 208);

    struct Observation { uint32 slot, flags; };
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
            const auto header = directory / "RayTracing" / "SceneGISurfaceCache.hlsli";
            ASSERT_TRUE(std::filesystem::is_regular_file(header));
            const std::string source = R"(
cbuffer Constants : register(b6)
{
    uint4 Reserved[7];
    uint4 GIPointLightHeader;
    uint4 Scene[4];
    uint4 GISurfaceControl;
    uint4 GISurfaceStamp;
    uint4 TestKeys;
    uint4 Padding;
};
RWStructuredBuffer<uint2> Observed : register(u0);
)" + std::string("#include \"") + header.generic_string() + "\"\n" + R"(
[numthreads(64,1,1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= GIPointLightHeader.x) return;
    if (!RVXSurfaceReady())
    {
        Observed[id.x] = uint2(0xffffffffu, 0xf0000000u | id.x);
        return;
    }
    if (id.x == 0u) RVXSurfaceBegin();
    const uint key = GIPointLightHeader.x > 64u ? id.x : TestKeys[id.x & 3u];
    const uint instanceId = 0x1234u;
    const uint primitiveId = 0x01000000u + key;
    RVXSurfaceTriangle previous;
    const bool found = RVXSurfaceProbe(instanceId, primitiveId, previous);
    const bool reused = RVXSurfaceReuse(instanceId, primitiveId, found);
    RVXSurfaceTriangle chosen;
    if (reused) chosen = previous;
    else
    {
        // Above float's consecutive integer range. UVs include signed zero,
        // non-half-representable fractions, and a negative coordinate.
        chosen.indices = uint3(0x01000001u, 0x02000003u, 0x04000005u) + key;
        chosen.uv0 = uint2(0x80000000u, 0x3eaaaaabu + key);
        chosen.uv1 = uint2(0x3f800003u + key, 0xbf150001u);
        chosen.uv2 = uint2(0x3f400012u, 0x3dccccddu + key);
    }
    const bool ok = RVXSurfaceFinish(instanceId, primitiveId, found, previous, chosen, reused);
    Observed[id.x] = uint2(RVXSurfaceIndex(instanceId, primitiveId),
        1u | (found ? 2u : 0u) | (reused ? 4u : 0u) | (ok ? 8u : 0u));
}
)";
            auto compiler = CreateShaderCompiler();
            ASSERT_TRUE(compiler);
            ShaderCompileOptions options;
            options.stage = RHIShaderStage::Compute;
            options.targetBackend = device.GetBackendType();
            options.targetProfile = "cs_6_0";
            options.sourcePath = "SceneGISurfaceCacheNative.hlsl";
            options.sourceCode = source.c_str();
            options.entryPoint = "CSMain";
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
        }
    };

    inline Record SourceRecord(uint32 key)
    {
        return {Tag, 0x1234u, 0x01000000u + key, 0x01000001u + key,
                0x02000003u + key, 0x04000005u + key, 0x80000000u, 0x3eaaaaabu + key,
                0x3f800003u + key, 0xbf150001u, 0x3f400012u, 0x3dccccddu + key};
    }

    inline uint32 Offset(uint32 slot) { return HeaderWords + slot * RecordWords; }

    // Compare every word, including reserved header bytes and unclaimed
    // slots. A contended slot may have either winner but never a torn record.
    inline void Check(const Parameters& params, const Result& result, Counts counts,
                      const Row& slots = {}, uint32 writers = 0)
    {
        Table expected(TableWords);
        const Row start{Tag, params.control[1], params.frame[1], params.frame[2]};
        std::copy(start.begin(), start.end(), expected.begin());
        std::copy(params.stamp.begin(), params.stamp.end(), expected.begin() + 4);
        expected[8] = Capacity;
        expected[9] = 48;
        std::copy(counts.begin(), counts.end(), expected.begin() + 10);
        for (uint32 i = 0; i < 4; ++i)
        {
            if ((writers & (1u << i)) == 0) continue;
            ASSERT_LT(slots[i], Capacity);
            const auto record = SourceRecord(params.keys[i]);
            std::copy(record.begin(), record.end(), expected.begin() + Offset(slots[i]));
        }
        ASSERT_EQ(result.table.size(), expected.size());
        const auto diff = std::mismatch(expected.begin(), expected.end(), result.table.begin());
        if (diff.first != expected.end())
            FAIL() << "Surface DWORD " << (diff.first - expected.begin()) << " expected "
                   << *diff.first << " observed " << *diff.second;
    }

    inline void Run(IRHIDevice& device, const std::filesystem::path& directory)
    {
        Program program;
        ASSERT_NO_FATAL_FAILURE(program.Initialize(device, directory));
        const Table empty(HeaderWords);
        Result source, cold, hot;
        Parameters params;
        // More unique keys than slots guarantee a real collision. Select
        // refresh classes from the shader's observations without copying its hash.
        params.frame[0] = Capacity + 1;
        ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, params, empty, source));
        ASSERT_NO_FATAL_FAILURE(Check(params, source, {Capacity + 1}));
        Row slots{}, collision{};
        std::vector<uint32> first(Capacity, 0xffffffffu);
        uint32 classes = 0, collisionSlot = Capacity;
        for (uint32 key = 0; key <= Capacity; ++key)
        {
            const auto [slot, flags] = source.lanes[key];
            ASSERT_EQ(flags, 9u) << key;
            ASSERT_LT(slot, Capacity);
            if (first[slot] != 0xffffffffu && collisionSlot == Capacity)
            {
                collisionSlot = slot;
                collision = {first[slot], key, first[slot], key};
            }
            first[slot] = key;
            const auto phase = slot & 3u;
            classes |= 1u << phase;
            params.keys[phase] = key;
            slots[phase] = slot;
        }
        ASSERT_EQ(classes, 15u);
        ASSERT_LT(collisionSlot, Capacity);
        ::testing::Test::RecordProperty("CollisionSlot", std::to_string(collisionSlot));
        params.frame[0] = 4;
        params.control[1] = Fill;
        ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, params, empty, cold));
        ASSERT_NO_FATAL_FAILURE(Check(params, cold, {4, 0, 0, 4}, slots, 15));
        for (const auto& lane : cold.lanes) ASSERT_EQ(lane.flags, 9u);

        for (const auto mode : {Verify, Reuse})
        {
            SCOPED_TRACE(uint32(mode));
            Parameters before = params;
            before.control[1] = mode;
            before.frame = {4, 0xffffffffu, 2, 0};
            before.stamp = {23, 7, 0, 0};
            ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, before, empty, cold));
            ASSERT_NO_FATAL_FAILURE(Check(before, cold, {4, 0, 0, 4}, slots, 15));
            for (const auto& lane : cold.lanes) ASSERT_EQ(lane.flags, 9u);

            // Exactly eight frames later, across the low-word wrap. Class
            // three refreshes because the current low word is seven.
            Parameters after = before;
            after.frame = {4, 7, 3, 0};
            after.stamp = {23, 7, 0xffffffffu, 2};
            ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, after, cold.table, hot));
            const Counts counts = mode == Verify ? Counts{4, 4, 4, 4, 0, 0, 0, 4} :
                                                   Counts{4, 4, 4, 4, 0, 3, 1, 1};
            ASSERT_NO_FATAL_FAILURE(Check(after, hot, counts, slots, 15));
            for (uint32 i = 0; i < 4; ++i)
            {
                ASSERT_EQ(hot.lanes[i].slot, slots[i]);
                ASSERT_EQ(hot.lanes[i].flags, mode == Reuse && i != 3 ? 15u : 11u);
            }

            if (mode == Verify)
            {
                // Four independent corruptions. A numeric float comparison
                // would miss the change from -0 to +0 in the first UV.
                Table altered = cold.table;
                altered[Offset(slots[0]) + 6] ^= 0x80000000u;
                altered[Offset(slots[1]) + 8] ^= 1u;
                altered[Offset(slots[2]) + 11] ^= 1u;
                altered[Offset(slots[3]) + 4] ^= 1u;
                ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, after, altered, hot));
                ASSERT_NO_FATAL_FAILURE(Check(after, hot, {4, 4, 4, 0, 0, 0, 0, 4, 4}));
                for (const auto& lane : hot.lanes) ASSERT_EQ(lane.flags, 3u);
                continue;
            }

            // Changing any one element of the key makes the old slot a
            // miss. Only the untouched fourth entry should reach refresh.
            Table altered = cold.table;
            for (uint32 i = 0; i < 3; ++i) altered[Offset(slots[i]) + i] ^= 1u;
            ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, after, altered, hot));
            ASSERT_NO_FATAL_FAILURE(Check(after, hot, {4, 4, 1, 4, 0, 0, 1, 1}, slots, 15));
            for (uint32 i = 0; i < 4; ++i) ASSERT_EQ(hot.lanes[i].flags, i == 3 ? 11u : 9u);

            altered = cold.table;
            altered[Offset(slots[3]) + 10] ^= 1u;
            ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, after, altered, hot));
            ASSERT_NO_FATAL_FAILURE(Check(after, hot, {4, 4, 4, 3, 0, 3, 1, 1, 1}, slots, 7));
            ASSERT_EQ(hot.lanes[3].flags, 3u);

            const auto reject = [&](Parameters invalid, const Table& history)
            {
                ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, invalid, history, hot));
                for (uint32 i = 0; i < hot.lanes.size(); ++i)
                {
                    ASSERT_EQ(hot.lanes[i].slot, 0xffffffffu);
                    ASSERT_EQ(hot.lanes[i].flags, 0xf0000000u | i);
                }
                ASSERT_TRUE(std::all_of(hot.table.begin(), hot.table.end(), [](uint32 v) { return v == 0; }));
            };
            auto invalid = after;
            ++invalid.stamp[1]; // Same low generation, wrong high word
            ASSERT_NO_FATAL_FAILURE(reject(invalid, cold.table));
            invalid = after;
            ++invalid.frame[1]; // Age nine
            ASSERT_NO_FATAL_FAILURE(reject(invalid, cold.table));
            invalid.frame = before.frame; // Same frame
            ASSERT_NO_FATAL_FAILURE(reject(invalid, cold.table));
            invalid.frame = {4, 7, 2, 0}; // Earlier frame, same apparent low-word delta
            ASSERT_NO_FATAL_FAILURE(reject(invalid, cold.table));
            invalid = after;
            invalid.control[1] = Verify;
            ASSERT_NO_FATAL_FAILURE(reject(invalid, cold.table));
            ASSERT_NO_FATAL_FAILURE(reject(after, empty));
            altered = cold.table;
            altered[18] = 1; // A predecessor with a prior mismatch is ineligible.
            ASSERT_NO_FATAL_FAILURE(reject(after, altered));
        }

        // Thirty-two lanes of each key compete for the same slot. Replay
        // against the complete winning record. The other key must always miss.
        params.control[1] = Verify;
        params.keys = collision;
        params.frame[0] = 64;
        for (uint32 round = 0; round < 2; ++round)
        {
            SCOPED_TRACE(round);
            auto& result = round ? hot : cold;
            ASSERT_NO_FATAL_FAILURE(program.Dispatch(device, params, round ? cold.table : empty, result));
            const auto winner = result.table[Offset(collisionSlot) + 2] - 0x01000000u;
            ASSERT_TRUE(winner == collision[0] || winner == collision[1]);
            const Row location{collisionSlot, collisionSlot};
            const Counts expected = round ? Counts{64, 64, 32, 1, 63, 0, 0, 32} : Counts{64, 0, 0, 1, 63};
            ASSERT_NO_FATAL_FAILURE(Check(params, result, expected, location, winner == collision[0] ? 1 : 2));
            const auto prior = cold.table[Offset(collisionSlot) + 2] - 0x01000000u;
            for (uint32 lane = 0; lane < 64; ++lane)
            {
                ASSERT_EQ(result.lanes[lane].slot, collisionSlot);
                ASSERT_EQ(result.lanes[lane].flags, round && collision[lane & 3u] == prior ? 11u : 9u);
            }
            params.frame[1] = 2;
            params.stamp[2] = 1;
        }
    }
} // namespace RVX::Test::SceneGISurfaceCache

namespace RVX::Test
{
    inline void ValidateSceneGISurfaceCacheNative(IRHIDevice& device, const std::filesystem::path& directory)
    {
        ASSERT_FALSE(directory.empty());
        ::testing::Test::RecordProperty("Adapter", device.GetCapabilities().adapterName);
        ::testing::Test::RecordProperty("Driver", device.GetCapabilities().driverVersion);
        SceneGISurfaceCache::Run(device, directory);
        device.WaitIdle();
        const auto validation = device.GetNativeValidationDiagnostics();
        ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
        EXPECT_EQ(validation.errorCount, 0u);
        EXPECT_EQ(validation.warningCount, 0u);
        EXPECT_EQ(validation.corruptionCount, 0u);
    }
} // namespace RVX::Test
