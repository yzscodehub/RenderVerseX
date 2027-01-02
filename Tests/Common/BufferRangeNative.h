#pragma once

#include "RHI/RHI.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <array>
#include <numeric>

namespace RVX::Test
{
    /** A shader must see exactly the part of a structured buffer that was bound, for reading and for writing. */
    inline void ValidateBufferRangesNative(IRHIDevice& device)
    {
        constexpr uint32 Stride = 16;
        // The offsets fit the 256 bytes that devices may ask for.
        constexpr uint32 InputOffset = 256;
        constexpr uint32 OutputOffset = 512;
        constexpr uint32 Count = 8;
        const char* source = R"(
StructuredBuffer<uint4> Input : register(t0);
RWStructuredBuffer<uint4> Output : register(u1);
[numthreads(8, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    uint count, stride;
    Input.GetDimensions(count, stride);
    Output[id.x] = uint4(Input[id.x].x, count, id.x, 7);
}
)";
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        ShaderCompileOptions options;
        options.stage = RHIShaderStage::Compute;
        options.entryPoint = "CSMain";
        options.sourceCode = source;
        options.sourcePath = "BufferRangeNative.hlsl";
        options.targetProfile = "cs_6_0";
        options.targetBackend = device.GetBackendType();
        const auto compiled = compiler->Compile(options);
        ASSERT_TRUE(compiled.success) << compiled.errorMessage;
        RHIShaderDesc shaderDesc;
        shaderDesc.stage = RHIShaderStage::Compute;
        shaderDesc.bytecode = compiled.bytecode.data();
        shaderDesc.bytecodeSize = compiled.bytecode.size();
        shaderDesc.entryPoint = "CSMain";
        auto shader = device.CreateShader(shaderDesc);

        RHIDescriptorSetLayoutDesc setLayoutDesc;
        setLayoutDesc.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
        setLayoutDesc.AddBinding(1, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
        auto setLayout = device.CreateDescriptorSetLayout(setLayoutDesc);
        auto pipelineLayout = device.CreatePipelineLayout({.setLayouts = {setLayout.Get()}});
        RHIComputePipelineDesc pipelineDesc;
        pipelineDesc.computeShader = shader.Get();
        pipelineDesc.pipelineLayout = pipelineLayout.Get();
        auto pipeline = device.CreateComputePipeline(pipelineDesc);
        ASSERT_TRUE(pipeline);

        // Every element holds its own position.
        std::array<std::array<uint32, 4>, 64> elements{};
        for (uint32 i = 0; i < elements.size(); ++i)
        {
            elements[i][0] = i;
        }
        auto input = device.CreateBuffer({.size = sizeof(elements),
                                          .usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
                                          .memoryType = RHIMemoryType::Upload,
                                          .stride = Stride});
        ASSERT_TRUE(input && input->Upload(elements.data(), elements.size()));
        auto output = device.CreateBuffer(
            {.size = sizeof(elements),
             .usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc,
             .stride = Stride});
        auto readback = device.CreateBuffer(
            {.size = sizeof(elements), .usage = RHIBufferUsage::CopyDst, .memoryType = RHIMemoryType::Readback});
        ASSERT_TRUE(output && readback);

        RHIDescriptorSetDesc setDesc;
        setDesc.SetLayout(setLayout.Get())
            .BindBuffer(0, input.Get(), InputOffset, uint64{Count} * Stride)
            .BindBuffer(1, output.Get(), OutputOffset, uint64{Count} * Stride);
        auto set = device.CreateDescriptorSet(setDesc);
        ASSERT_TRUE(set && set->IsReadyForBinding(setLayout.Get()));
        auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
        commands->Begin();
        commands->BufferBarrier(output.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
        commands->SetPipeline(pipeline.Get());
        commands->SetDescriptorSet(0, set.Get());
        commands->Dispatch(1, 1, 1);
        commands->BufferBarrier(output.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
        commands->CopyBuffer(output.Get(), readback.Get(), 0, 0, sizeof(elements));
        commands->End();
        auto fence = device.CreateFence(0);
        const uint64 submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
        ASSERT_NE(submitted, 0u);
        device.WaitForFence(fence.Get(), submitted);
        ASSERT_GE(fence->GetCompletedValue(), submitted);

        const auto* result = static_cast<const std::array<uint32, 4>*>(readback->Map());
        ASSERT_NE(result, nullptr);
        for (uint32 i = 0; i < Count; ++i)
        {
            const auto& element = result[OutputOffset / Stride + i];
            EXPECT_EQ(element[0], InputOffset / Stride + i);
            EXPECT_EQ(element[1], Count);
            EXPECT_EQ(element[2], i);
            EXPECT_EQ(element[3], 7u);
        }
        readback->Unmap();
    }
} // namespace RVX::Test
