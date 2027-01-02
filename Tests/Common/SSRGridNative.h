#pragma once

#include "RHI/RHI.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>

namespace RVX::Test
{
    inline void ValidateSSRGridNative(IRHIDevice& device, const std::filesystem::path& shaderDirectory)
    {
        const auto path = shaderDirectory / "Reflection/HiZScreenSpaceReflection.hlsl";
        std::ifstream file(path);
        ASSERT_TRUE(file.is_open()) << path;
        std::string source{std::istreambuf_iterator<char>(file), {}};
        ASSERT_FALSE(source.empty());
        source += R"(
RWStructuredBuffer<float4> GridProbeOutput : register(u20, space0);
[numthreads(1, 1, 1)]
void CSGridProbe()
{
    uint width, height;
    HiZPyramid.GetDimensions(width, height);
    float2 uv;
    float travel;
    const bool found = RVX_GridTrace(float3(SourceSize.x, 0, 1), float3(0, 0, 1),
                                     uint2(width, height), uv, travel);
    GridProbeOutput[0] = float4(uv, travel, found ? 1.0 : 0.0);
    GridProbeOutput[1] = float4(HiZPyramid.Load(int3(int(SourceSize.y), 2, 0)),
                                float(width), float(height), SourceSize.z);
}
)";
        const auto sourcePath = path.string();
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        ShaderCompileOptions options;
        options.stage = RHIShaderStage::Compute;
        options.entryPoint = "CSGridProbe";
        options.sourceCode = source.c_str();
        options.sourcePath = sourcePath.c_str();
        options.targetProfile = "cs_6_0";
        options.targetBackend = device.GetBackendType();
        options.defines.push_back({"RVX_SSR_GRID_WALK", "1"});
        const auto compiled = compiler->Compile(options);
        ASSERT_TRUE(compiled.success) << compiled.errorMessage;
        RHIShaderDesc shaderDesc;
        shaderDesc.stage = RHIShaderStage::Compute;
        shaderDesc.entryPoint = "CSGridProbe";
        shaderDesc.bytecode = compiled.bytecode.data();
        shaderDesc.bytecodeSize = compiled.bytecode.size();
        auto shader = device.CreateShader(shaderDesc);
        ASSERT_TRUE(shader);
        RHIDescriptorSetLayoutDesc bindings;
        bindings.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Compute);
        bindings.AddBinding(4, RHIBindingType::SampledTexture, RHIShaderStage::Compute);
        bindings.AddBinding(20, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
        auto layout = device.CreateDescriptorSetLayout(bindings);
        ASSERT_TRUE(layout);
        RHIPipelineLayoutDesc layoutDesc;
        layoutDesc.setLayouts = {layout.Get()};
        auto pipelineLayout = device.CreatePipelineLayout(layoutDesc);
        ASSERT_TRUE(pipelineLayout);
        RHIComputePipelineDesc pipelineDesc;
        pipelineDesc.pipelineLayout = pipelineLayout.Get();
        pipelineDesc.computeShader = shader.Get();
        auto pipeline = device.CreateComputePipeline(pipelineDesc);
        ASSERT_TRUE(pipeline);

        constexpr float32 limit = 100.0f;
        constexpr float32 thickness = 0.1f;
        constexpr uint32 height = 4;
        constexpr uint32 pitch = 256; // One aligned row, including the 64-wide case.
        struct Case
        {
            const char* name;
            uint32 width;
            float32 originX;
            uint32 column;
            float32 depth;
            bool hit;
            bool adjacent = false;
        };
        // With x(t) = 16 - 15.5 / (1+t), column 14 spans [6.75,14.5).
        // Six bisections can overshoot the last 0.11 m of the depth slab.
        const Case cases[] = {
            {"single-cell slab", 32, -0.96875f, 14, 15.49f, true},
            {"plausible adjacent plane", 32, -0.96875f, 14, 15.49f, true, true},
            {"ordinary crossing", 32, -0.96875f, 14, 12.0f, true},
            {"reverse crossing", 32, 0.96875f, 17, 12.0f, true},
            {"empty far sentinel", 64, -0.96875f, 31, limit, false},
            {"finite near limit", 64, -0.96875f, 31, 99.95f, true},
            {"last finite float", 64, -0.96875f, 31, std::nextafter(limit, 0.0f), true},
        };
        uint32 sequence = 0;
        for (const auto& test : cases)
        {
            SCOPED_TRACE(test.name);
            ++sequence;
            auto depth = device.CreateTexture(RHITextureDesc::Texture2D(test.width, height, RHIFormat::R32_FLOAT,
                RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst));
            ASSERT_TRUE(depth);
            RHITextureViewDesc viewDesc;
            viewDesc.type = RHITextureViewType::ShaderResource;
            viewDesc.format = RHIFormat::R32_FLOAT;
            auto view = device.CreateTextureView(depth.Get(), viewDesc);
            ASSERT_TRUE(view);
            RHIBufferDesc uploadDesc;
            uploadDesc.size = pitch * height;
            uploadDesc.usage = RHIBufferUsage::CopySrc;
            uploadDesc.memoryType = RHIMemoryType::Upload;
            auto upload = device.CreateBuffer(uploadDesc);
            ASSERT_TRUE(upload);
            std::array<float32, pitch * height / sizeof(float32)> image;
            image.fill(limit);
            const size_t offset = 2 * pitch / sizeof(float32) + test.column;
            image[offset] = test.depth;
            if (test.adjacent)
                image[offset + 1] = 15.5f;
            void* mapped = upload->Map();
            ASSERT_NE(mapped, nullptr);
            std::memcpy(mapped, image.data(), sizeof(image));
            ASSERT_TRUE(upload->CommitMappedWrite());

            // SSR.cpp::SSRGPUConstants. Column-major VP projects (x,y,z,1)
            // to (x,y,z,z). The camera faces +Z, so linear view depth is 1+t.
            std::array<float32, 512> constants{};
            constants[0] = float32(test.width);
            constants[1] = float32(height);
            constants[4] = test.originX;
            constants[5] = float32(test.column);
            constants[6] = float32(sequence);
            constants[8] = limit;
            constants[9] = thickness;
            constants[12] = std::bit_cast<float32>(64u);
            constants[13] = std::bit_cast<float32>(6u);
            constants[14] = std::bit_cast<float32>(1u); // Only mip zero is bound.
            constants[22] = 1;
            constexpr size_t vp = (1968 - 64) / sizeof(float32);
            constants[vp] = constants[vp + 5] = constants[vp + 10] = constants[vp + 11] = 1;
            RHIBufferDesc cbDesc;
            cbDesc.size = sizeof(constants);
            cbDesc.usage = RHIBufferUsage::Constant;
            cbDesc.memoryType = RHIMemoryType::Upload;
            auto cb = device.CreateBuffer(cbDesc);
            ASSERT_TRUE(cb);
            mapped = cb->Map();
            ASSERT_NE(mapped, nullptr);
            std::memcpy(mapped, constants.data(), sizeof(constants));
            ASSERT_TRUE(cb->CommitMappedWrite());

            std::array<float32, 8> result{};
            RHIBufferDesc outDesc;
            outDesc.size = sizeof(result);
            outDesc.stride = 16;
            outDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc;
            auto output = device.CreateBuffer(outDesc);
            ASSERT_TRUE(output);
            RHIBufferDesc readDesc;
            readDesc.size = sizeof(result);
            readDesc.usage = RHIBufferUsage::CopyDst;
            readDesc.memoryType = RHIMemoryType::Readback;
            auto readback = device.CreateBuffer(readDesc);
            ASSERT_TRUE(readback);
            RHIDescriptorSetDesc setDesc;
            setDesc.SetLayout(layout.Get()).BindBuffer(0, cb.Get(), 0, sizeof(constants))
                .BindTexture(4, view.Get()).BindBuffer(20, output.Get());
            auto set = device.CreateDescriptorSet(setDesc);
            ASSERT_TRUE(set);
            auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
            ASSERT_TRUE(commands);
            auto fence = device.CreateFence(0);
            ASSERT_TRUE(fence);
            RHIBufferTextureCopyDesc copy;
            copy.bufferRowPitch = pitch;
            copy.textureRegion = {0, 0, test.width, height};
            commands->Begin();
            commands->TextureBarrier(depth.Get(), RHIResourceState::Undefined, RHIResourceState::CopyDest);
            commands->CopyBufferToTexture(upload.Get(), depth.Get(), copy);
            commands->TextureBarrier(depth.Get(), RHIResourceState::CopyDest, RHIResourceState::ShaderResource);
            commands->BufferBarrier(output.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
            commands->SetPipeline(pipeline.Get());
            commands->SetDescriptorSet(0, set.Get());
            commands->Dispatch(1, 1, 1);
            commands->BufferBarrier(output.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
            commands->CopyBuffer(output.Get(), readback.Get(), 0, 0, sizeof(result));
            commands->End();
            const auto submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
            ASSERT_NE(submitted, 0u);
            ASSERT_NE(submitted, (std::numeric_limits<uint64>::max)());
            device.WaitForFence(fence.Get(), submitted);
            const auto completed = fence->GetCompletedValue();
            ASSERT_NE(completed, (std::numeric_limits<uint64>::max)());
            ASSERT_GE(completed, submitted);
            mapped = readback->Map();
            ASSERT_NE(mapped, nullptr);
            std::memcpy(result.data(), mapped, sizeof(result));
            readback->Unmap();
            for (const auto value : result)
                ASSERT_TRUE(std::isfinite(value));
            // The final float4 proves which upload and dispatch produced this result.
            ASSERT_EQ(result[4], test.depth);
            ASSERT_EQ(result[5], float32(test.width));
            ASSERT_EQ(result[6], float32(height));
            ASSERT_EQ(result[7], float32(sequence));
            EXPECT_EQ(result[3], test.hit ? 1.0f : 0.0f);
            if (!test.hit || result[3] != 1.0f)
                continue;
            // Independent plane intersection in double precision. The shader
            // may return any point inside the thickness band in the same cell.
            const double exactT = double(test.depth) - 1.0;
            const auto projectX = [&](double t) { return (1.0 + test.originX / (1.0 + t)) * 0.5; };
            ASSERT_EQ(std::floor(projectX(exactT) * test.width), double(test.column));
            const double travel = result[2];
            ASSERT_GT(travel, 0.0);
            ASSERT_LT(travel, limit);
            EXPECT_NEAR(travel, exactT, double(thickness) + 1.0e-5);
            EXPECT_NEAR(result[0], projectX(travel), 1.0e-6);
            EXPECT_NEAR(result[1], 0.5, 1.0e-6);
            EXPECT_EQ(std::floor(double(result[0]) * test.width), double(test.column));
            EXPECT_EQ(std::floor(double(result[1]) * height), 2.0);
        }
    }
} // namespace RVX::Test
