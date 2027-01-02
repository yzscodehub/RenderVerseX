#pragma once

#include "RHI/RHI.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace RVX::Test
{
    // Compare the production bit partition with scalar rank enumeration.
    // Record each one-based local pixel in its own byte. An unused byte
    // stays zero. This checks exact writer, iteration order and multiplicity.
    inline void ValidateSceneGIFallbackNative(IRHIDevice& device, const std::filesystem::path& directory)
    {
        using Mask = std::array<uint32, 2>;
        using Sequence = std::array<uint32, 4>;
        constexpr uint32 count = 2u * 65536u + 144u;
        std::vector<Mask> masks(count);
        for (uint32 i = 0; i < 65536u; ++i)
        {
            masks[i] = {i << 16u, i};
            const uint32 a = i * 0x9e3779b9u;
            masks[i + 65536u] = {a ^ (a >> 16u), std::rotl(a * 0x85ebca6bu, 11)};
        }
        for (uint32 i = 0; i < 64; ++i)
        {
            masks[count - 144 + i][i / 32u] = 1u << (i % 32u);
            const uint64 bits = ~uint64{0} >> i;
            masks[count - 80 + i] = {static_cast<uint32>(bits), static_cast<uint32>(bits >> 32u)};
        }
        for (uint32 i = 0; i < 16; ++i)
            masks[count - 16 + i] = {0x11111111u * i, 0x11111111u * (15 - i)};

        const auto path = directory / "RayTracing" / "SceneGIFallback.hlsli";
        const auto source = std::string("#include \"") + path.generic_string() + "\"\n" + R"(
StructuredBuffer<uint2> Tiles : register(t0);
RWStructuredBuffer<uint4> Lanes : register(u1);
[numthreads(64,1,1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    uint2 pending = RVXFallbackLane(Tiles[id.x >> 2u], id.x & 3u);
    uint4 sequence = 0u;
    [loop] for (uint i = 0u; any(pending != 0u) && i < 16u; ++i)
    {
        const uint pixel = RVXTakeFallback(pending);
        sequence[i >> 2u] |= (pixel + 1u) << ((i & 3u) * 8u);
    }
    if (any(pending != 0u)) sequence = 0xffffffffu;
    Lanes[id.x] = sequence;
}
)";
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        ShaderCompileOptions options;
        options.stage = RHIShaderStage::Compute;
        options.targetBackend = device.GetBackendType();
        options.targetProfile = "cs_6_0";
        options.sourceCode = source.c_str();
        options.sourcePath = "SceneGIFallbackNative.hlsl";
        options.entryPoint = "CSMain";
        const auto code = compiler->Compile(options);
        ASSERT_TRUE(code.success) << code.errorMessage;
        RHIShaderDesc shaderDesc;
        shaderDesc.stage = options.stage;
        shaderDesc.entryPoint = options.entryPoint;
        shaderDesc.bytecode = code.bytecode.data();
        shaderDesc.bytecodeSize = code.bytecode.size();
        auto shader = device.CreateShader(shaderDesc);
        ASSERT_TRUE(shader);
        RHIDescriptorSetLayoutDesc set;
        set.AddBinding(0, RHIBindingType::ShaderResourceBuffer, options.stage);
        set.AddBinding(1, RHIBindingType::StorageBuffer, options.stage);
        auto bindings = device.CreateDescriptorSetLayout(set);
        ASSERT_TRUE(bindings);
        RHIPipelineLayoutDesc layoutDesc;
        layoutDesc.setLayouts = {bindings.Get()};
        auto layout = device.CreatePipelineLayout(layoutDesc);
        ASSERT_TRUE(layout);
        RHIComputePipelineDesc desc;
        desc.pipelineLayout = layout.Get();
        desc.computeShader = shader.Get();
        auto pipeline = device.CreateComputePipeline(desc);
        ASSERT_TRUE(pipeline);

        RHIBufferDesc input;
        input.size = count * sizeof(Mask);
        input.stride = sizeof(Mask);
        input.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        input.memoryType = RHIMemoryType::Upload;
        auto tiles = device.CreateBuffer(input);
        ASSERT_TRUE(tiles);
        auto* upload = tiles->Map();
        ASSERT_TRUE(upload);
        std::memcpy(upload, masks.data(), static_cast<size_t>(input.size));
        ASSERT_TRUE(tiles->CommitMappedWrite());

        RHIBufferDesc output;
        output.size = 4u * count * sizeof(Sequence);
        output.stride = sizeof(Sequence);
        output.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc;
        auto lanes = device.CreateBuffer(output);
        RHIBufferDesc read;
        read.size = output.size;
        read.usage = RHIBufferUsage::CopyDst;
        read.memoryType = RHIMemoryType::Readback;
        auto readback = device.CreateBuffer(read);
        ASSERT_TRUE(lanes && readback);
        RHIDescriptorSetDesc inputs;
        inputs.SetLayout(bindings.Get()).BindBuffer(0, tiles.Get()).BindBuffer(1, lanes.Get());
        auto descriptors = device.CreateDescriptorSet(inputs);
        ASSERT_TRUE(descriptors && descriptors->IsReadyForBinding(bindings.Get()));
        auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
        auto fence = device.CreateFence(0);
        ASSERT_TRUE(commands && fence);
        commands->Begin();
        commands->BufferBarrier(lanes.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
        commands->SetPipeline(pipeline.Get());
        commands->SetDescriptorSet(0, descriptors.Get());
        static_assert((count * 4u) % 64u == 0u);
        commands->Dispatch(count * 4u / 64u, 1, 1);
        commands->BufferBarrier(lanes.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
        commands->CopyBuffer(lanes.Get(), readback.Get(), 0, 0, output.size);
        commands->End();
        const auto submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
        ASSERT_NE(submitted, 0u);
        device.WaitForFence(fence.Get(), submitted);
        ASSERT_GE(fence->GetCompletedValue(), submitted);
        ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
        std::vector<Sequence> observed(count * 4u);
        const auto* bytes = readback->Map();
        ASSERT_TRUE(bytes);
        std::memcpy(observed.data(), bytes, static_cast<size_t>(output.size));
        readback->Unmap();

        for (uint32 tile = 0; tile < count; ++tile)
        {
            std::array<Sequence, 4> expected{};
            uint32 rank = 0;
            for (uint32 bit = 0; bit < 64; ++bit)
            {
                const auto one = 1u << (bit % 32u);
                if (!(masks[tile][bit / 32u] & one)) continue;
                const uint32 iteration = rank / 4u;
                expected[rank % 4u][iteration / 4u] |= (bit + 1u) << (8u * (iteration % 4u));
                ++rank;
            }
            for (uint32 lane = 0; lane < 4; ++lane)
                ASSERT_EQ(observed[4u * tile + lane], expected[lane]) << "tile " << tile << ", lane " << lane;
        }
        ::testing::Test::RecordProperty("CheckedFallbackMasks", std::to_string(count));
    }
}
