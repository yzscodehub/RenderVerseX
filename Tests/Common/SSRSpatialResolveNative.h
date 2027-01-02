#pragma once

#include "Common/SSRGridNative.h"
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
#include <string>
#include <vector>

namespace RVX::Test
{
    // Executes the production receiver-space filter, not a copied CPU shader.
    // Exact constant/mirror/edge identities and checkerboard attenuation do
    // not rely on duplicating the implementation's Gaussian coefficients.
    inline void ValidateSSRSpatialResolveVariant(
        IRHIDevice& device, const std::filesystem::path& shaderDirectory, bool skipEmpty)
    {
        SCOPED_TRACE(skipEmpty);
        const auto path = shaderDirectory / "Reflection/HiZScreenSpaceReflection.hlsl";
        std::ifstream file(path);
        ASSERT_TRUE(file.is_open());
        std::string source{std::istreambuf_iterator<char>(file), {}};
        source += R"(
RWStructuredBuffer<float4> ProbeOutput : register(u20, space0);
[numthreads(1, 1, 1)]
void CSFilterProbe(uint3 id : SV_DispatchThreadID)
{
    // Check the actual gather decision against individual mip-zero loads.
    // The CPU also knows where the only nonzero sample was uploaded.
    const bool footprintCase = TraceControl.x != 0u;
    if (footprintCase)
    {
        const int2 size = int2(SourceSize.xy);
        const int radius = int(id.z) + 1;
        const int2 lo = max(int2(0, 0), int2(id.xy) - radius);
        const int2 hi = min(size - 1, int2(id.xy) + radius);
        uint bits = 0u;
        [loop] for (int y = lo.y; y <= hi.y; ++y)
        [loop] for (int x = lo.x; x <= hi.x; ++x)
            bits |= asuint(ReflectionConfidence.Load(int3(x, y, 0)));
        const uint index = id.x + uint(size.x) * (id.y + uint(size.y) * id.z);
        ProbeOutput[4 + index] = float4(
            RVX_SSRFootprintIsEmpty(lo, hi) ? 1.0 : 0.0, bits == 0u ? 1.0 : 0.0,
            ReflectionConfidence.Load(int3(id.xy, 0)), float(index + 1u));
        if (index != 0u) return;
    }
    const uint2 pixel = uint2(RenderSize.xy) / 2u + (footprintCase ? 0u : 1u);
    const float2 uv = (float2(pixel) + 0.5) / RenderSize.xy;
    float3 radiance;
    float confidence;
    const float4 reflectionGuide = NormalRoughness.Load(int3(pixel, 0));
    RVX_ResolveScreenSpaceSample(pixel, uv, float3(0, 0, 2),
        float3(0, 0, 1), reflectionGuide, radiance, confidence);
    ProbeOutput[0] = float4(radiance, confidence);
    ProbeOutput[1] = float4(42, 43, 44, 45);
    // Accepted geometry must not fade into an unrelated fallback solely
    // because its hit is distant. Roughness coverage, admission cutoffs and
    // viewport-edge rejection remain separate conditions.
    ProbeOutput[2] = float4(
        RVX_ConfirmedSSRHitConfidence(float2(0.5,0.5), 1.0, 0.04),
        RVX_ConfirmedSSRHitConfidence(float2(0.5,0.5), 90.0, 0.04),
        RVX_ConfirmedSSRHitConfidence(float2(0.5,0.5), 1.0, 0.9),
        RVX_ConfirmedSSRHitConfidence(float2(0.5,0.5), 101.0, 0.04));
    ProbeOutput[3] = float4(
        RVX_ConfirmedSSRHitConfidence(float2(0.0,0.5), 1.0, 0.04),
        RVX_ConfirmedSSRHitConfidence(float2(0.5,0.5), -1.0, 0.04),
        RVX_ConfirmedSSRHitConfidence(float2(0.5,0.5), 1.0, asfloat(0x7fc00000u)), 42);
}
)";
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        ShaderCompileOptions options;
        options.stage = RHIShaderStage::Compute;
        options.entryPoint = "CSFilterProbe";
        options.sourceCode = source.c_str();
        const auto sourcePath = path.string();
        options.sourcePath = sourcePath.c_str();
        options.targetProfile = "cs_6_0";
        options.targetBackend = device.GetBackendType();
        if (skipEmpty)
            options.defines.push_back({"RVX_SSR_EMPTY_FOOTPRINT", "1"});
        const auto compiled = compiler->Compile(options);
        ASSERT_TRUE(compiled.success) << compiled.errorMessage;
        RHIShaderDesc sd;
        sd.stage = RHIShaderStage::Compute;
        sd.bytecode = compiled.bytecode.data(); sd.bytecodeSize = compiled.bytecode.size();
        sd.entryPoint = "CSFilterProbe";
        auto shader = device.CreateShader(sd);
        ASSERT_TRUE(shader);
        RHIDescriptorSetLayoutDesc ld;
        ld.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Compute);
        for (uint32 binding : {2u, 3u, 5u, 6u})
            ld.AddBinding(binding, RHIBindingType::SampledTexture, RHIShaderStage::Compute);
        ld.AddBinding(19, RHIBindingType::Sampler, RHIShaderStage::Compute);
        ld.AddBinding(20, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
        auto layout = device.CreateDescriptorSetLayout(ld);
        ASSERT_TRUE(layout);
        RHIPipelineLayoutDesc pld; pld.setLayouts = {layout.Get()};
        auto pipelineLayout = device.CreatePipelineLayout(pld);
        ASSERT_TRUE(pipelineLayout);
        RHIComputePipelineDesc pd;
        pd.computeShader = shader.Get(); pd.pipelineLayout = pipelineLayout.Get();
        auto pipeline = device.CreateComputePipeline(pd);
        ASSERT_TRUE(pipeline);
        auto sampler = device.CreateSampler(RHISamplerDesc::LinearClamp());
        ASSERT_TRUE(sampler);
        struct FootprintCase
        {
            uint32 width, height; // Full resolution. The half-resolution trace rounds up.
            int32 hitX, hitY;
            bool nan = false;
        };
        constexpr FootprintCase footprints[] = {
            {17, 13, -1, -1}, {17, 13, 4, 3}, {17, 13, 2, 5},
            {17, 13, 0, 0}, {17, 13, 8, 0}, {17, 13, 0, 6}, {17, 13, 8, 6},
            {1, 17, 0, 4}, {17, 1, 4, 0}, {1, 1, -1, -1}, {1, 1, 0, 0},
            {17, 13, 4, 3, true},
        };
        constexpr uint32 pitch = 512; // Align the longest row of 17 RGBA32F texels.
        constexpr uint32 filterCases = 10;
        for (bool half : {false, true})
        for (uint32 test = 0; test < filterCases + (half && skipEmpty ? std::size(footprints) : 0); ++test)
        {
            SCOPED_TRACE(half);
            SCOPED_TRACE(test);
            // 0 constant HDR; 1 rough checkerboard; 2 exact mirror;
            // 3 no hits; 4 lobe edge; 5 normal edge; 6 depth edge;
            // 7 roughness edge; 8 receiver excluded by the trace cutoff;
            // 9 valid hits but the screen-space source was not requested.
            const auto* footprint = test < filterCases ? nullptr : &footprints[test - filterCases];
            const uint32 width = footprint ? footprint->width : 16;
            const uint32 height = footprint ? footprint->height : 16;
            const uint32 traceWidth = half ? (width + 1) / 2 : width;
            const uint32 traceHeight = half ? (height + 1) / 2 : height;
            const uint32 traceCenter = half ? 4 : 9;
            const uint32 extra = footprint ? 3 * traceWidth * traceHeight : 0;
            const uint32 outputBytes = 16 * (4 + extra);
            auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
            ASSERT_TRUE(commands); commands->Begin();
            std::array<RHITextureRef, 3> textures;
            std::array<RHITextureViewRef, 3> views;
            std::array<RHIBufferRef, 3> uploads;
            for (uint32 i = 0; i < 3; ++i)
            {
                const uint32 w = i == 0 ? width : traceWidth;
                const uint32 h = i == 0 ? height : traceHeight;
                const uint32 channels = i == 2 ? 1 : 4;
                const auto format = i != 2 ? RHIFormat::RGBA32_FLOAT :
                    (footprint && !footprint->nan ? RHIFormat::R8_UNORM : RHIFormat::R32_FLOAT);
                textures[i] = device.CreateTexture(RHITextureDesc::Texture2D(w, h,
                    format, RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst));
                ASSERT_TRUE(textures[i]);
                RHITextureViewDesc vd; vd.type = RHITextureViewType::ShaderResource; vd.format = format;
                views[i] = device.CreateTextureView(textures[i].Get(), vd); ASSERT_TRUE(views[i]);
                RHIBufferDesc ud; ud.size = pitch * h; ud.usage = RHIBufferUsage::CopySrc;
                ud.memoryType = RHIMemoryType::Upload;
                uploads[i] = device.CreateBuffer(ud); ASSERT_TRUE(uploads[i]);
                auto* bytes = static_cast<uint8*>(uploads[i]->Map()); ASSERT_TRUE(bytes);
                std::memset(bytes, 0, static_cast<size_t>(ud.size));
                for (uint32 y = 0; y < h; ++y)
                for (uint32 x = 0; x < w; ++x)
                {
                    if (footprint)
                    {
                        auto* row = bytes + y * pitch;
                        if (i < 2)
                        {
                            constexpr float32 guide[] = {0.5f, 0.5f, 0.2f, 1.0f};
                            constexpr float32 raw[] = {2.0f, 3.0f, 4.0f, 2.0f};
                            std::memcpy(row + x * sizeof(guide), i == 0 ? guide : raw, sizeof(guide));
                        }
                        else if (int32(x) == footprint->hitX && int32(y) == footprint->hitY)
                        {
                            constexpr uint32 nan = 0x7fc00000u;
                            if (footprint->nan)
                                std::memcpy(row + x * sizeof(nan), &nan, sizeof(nan));
                            else
                                row[x] = 1; // Smallest positive R8_UNORM, against zeros.
                        }
                        continue;
                    }
                    auto* p = reinterpret_cast<float32*>(bytes + y * pitch) + x * channels;
                    const bool center = x == (i == 0 ? 9u : traceCenter) &&
                                        y == (i == 0 ? 9u : traceCenter);
                    if (i == 0)
                    {
                        p[0] = p[1] = 0.5f;
                        p[2] = test == 2 ? 0.04f : (test == 8 ? 0.9f : 0.4f); p[3] = 1;
                        if (!center && test == 4) p[3] = 2;
                        if (!center && test == 5) p[0] = 1;
                        if (!center && test == 7) p[2] = 0.9f;
                    }
                    else if (i == 1)
                    {
                        const float value = test >= 4 ? (center ? 1.0f : 100.0f) :
                            ((x + y) % 2 == 0 ? 1.0f : 0.0f);
                        p[0] = test == 0 ? 2 : value;
                        p[1] = test == 0 ? 3 : value;
                        p[2] = test == 0 ? 4 : value;
                        p[3] = !center && test == 6 ? 20.0f : 2.0f;
                    }
                    else p[0] = test == 3 ? 0.0f : 1.0f;
                }
                ASSERT_TRUE(uploads[i]->CommitMappedWrite());
                RHIBufferTextureCopyDesc copy;
                copy.bufferRowPitch = pitch; copy.textureRegion = {0, 0, w, h};
                commands->TextureBarrier(textures[i].Get(), RHIResourceState::Undefined, RHIResourceState::CopyDest);
                commands->CopyBufferToTexture(uploads[i].Get(), textures[i].Get(), copy);
                commands->TextureBarrier(textures[i].Get(), RHIResourceState::CopyDest, RHIResourceState::ShaderResource);
            }
            std::array<float32, 1024> constants{};
            constants[0] = float32(width); constants[1] = float32(height);
            constants[2] = 1.0f / width; constants[3] = 1.0f / height;
            constants[4] = float32(traceWidth); constants[5] = float32(traceHeight);
            constants[6] = 1.0f / traceWidth; constants[7] = 1.0f / traceHeight;
            constants[12] = std::bit_cast<float32>(footprint ? 1u : 0u); // Probe selection only.
            constants[8] = 100; constants[9] = 0.1f; constants[10] = 0.65f; constants[11] = 0.08f;
            // Match SSR.cpp's TraceControl.w. Case nine deliberately
            // leaves the request bit clear while keeping valid guide data.
            constexpr uint32 normalSource = 1u << 1u;
            constexpr uint32 screenSpaceRequested = 1u << 10u;
            constexpr uint32 halfResolution = 1u << 12u;
            constants[15] = std::bit_cast<float32>(normalSource |
                (test == 9 ? 0u : screenSpaceRequested) | (half ? halfResolution : 0u));
            constants[22] = 1; // CameraForward.z, CameraPosition=0.
            RHIBufferDesc cbDesc; cbDesc.size = sizeof(constants); cbDesc.usage = RHIBufferUsage::Constant;
            cbDesc.memoryType = RHIMemoryType::Upload;
            auto cb = device.CreateBuffer(cbDesc); ASSERT_TRUE(cb);
            void* ptr = cb->Map(); ASSERT_TRUE(ptr); std::memcpy(ptr, constants.data(), sizeof(constants)); ASSERT_TRUE(cb->CommitMappedWrite());
            RHIBufferDesc outputDesc; outputDesc.size = outputBytes; outputDesc.stride = 16;
            outputDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc;
            auto output = device.CreateBuffer(outputDesc); ASSERT_TRUE(output);
            RHIBufferDesc readDesc; readDesc.size = outputBytes; readDesc.usage = RHIBufferUsage::CopyDst;
            readDesc.memoryType = RHIMemoryType::Readback;
            auto readback = device.CreateBuffer(readDesc); ASSERT_TRUE(readback);
            RHIDescriptorSetDesc ds;
            ds.SetLayout(layout.Get()).BindBuffer(0, cb.Get(), 0, sizeof(constants))
                .BindTexture(2, views[2].Get()).BindTexture(3, views[0].Get())
                .BindTexture(5, views[1].Get()).BindTexture(6, views[2].Get())
                .BindSampler(19, sampler.Get()).BindBuffer(20, output.Get());
            auto descriptors = device.CreateDescriptorSet(ds); ASSERT_TRUE(descriptors);
            commands->BufferBarrier(output.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
            commands->SetPipeline(pipeline.Get()); commands->SetDescriptorSet(0, descriptors.Get());
            commands->Dispatch(footprint ? traceWidth : 1u, footprint ? traceHeight : 1u, footprint ? 3u : 1u);
            commands->BufferBarrier(output.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
            commands->CopyBuffer(output.Get(), readback.Get(), 0, 0, outputBytes); commands->End();
            auto fence = device.CreateFence(0); ASSERT_TRUE(fence);
            const auto submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
            ASSERT_NE(submitted, 0u); device.WaitForFence(fence.Get(), submitted);
            ASSERT_GE(fence->GetCompletedValue(), submitted);
            std::vector<float32> result(outputBytes / sizeof(float32));
            ptr = readback->Map(); ASSERT_TRUE(ptr); std::memcpy(result.data(), ptr, outputBytes); readback->Unmap();
            EXPECT_FLOAT_EQ(result[4], 42); EXPECT_FLOAT_EQ(result[7], 45);
            EXPECT_GT(result[8], 0.9f); EXPECT_LE(result[8], 1.0f);
            EXPECT_FLOAT_EQ(result[8], result[9]);
            for (uint32 c = 10; c < 15; ++c) EXPECT_FLOAT_EQ(result[c], 0);
            EXPECT_FLOAT_EQ(result[15], 42);
            for (uint32 c = 0; c < 4; ++c) EXPECT_TRUE(std::isfinite(result[c]));
            if (footprint)
            {
                for (uint32 i = 0; i < extra; ++i)
                {
                    const int32 x = int32(i % traceWidth);
                    const int32 y = int32((i / traceWidth) % traceHeight);
                    const int32 radius = 1 + int32(i / (traceWidth * traceHeight));
                    const bool empty = footprint->hitX < 0 ||
                        std::abs(x - footprint->hitX) > radius || std::abs(y - footprint->hitY) > radius;
                    const auto* row = result.data() + 16 + i * 4;
                    ASSERT_FLOAT_EQ(row[3], float32(i + 1));
                    ASSERT_FLOAT_EQ(row[1], empty ? 1.0f : 0.0f) << "Load oracle at " << i;
                    EXPECT_FLOAT_EQ(row[0], row[1]) << "Gather at " << x << "," << y << " radius " << radius;
                    if (x != footprint->hitX || y != footprint->hitY)
                        EXPECT_FLOAT_EQ(row[2], 0.0f);
                    else if (footprint->nan)
                        EXPECT_TRUE(std::isnan(row[2]));
                    else
                        EXPECT_NEAR(row[2], 1.0f / 255.0f, 1.0e-8f);
                }
                if (footprint->hitX < 0)
                    for (uint32 c = 0; c < 4; ++c) EXPECT_FLOAT_EQ(result[c], 0.0f);
                if (!footprint->nan && traceWidth == 9 && traceHeight == 7 &&
                    footprint->hitX == 4 && footprint->hitY == 3)
                {
                    // At roughness 0.2, sigma clamps to 0.5. All eight
                    // neighbors miss, but still contribute to the denominator.
                    const float32 axis = 1.0f + 2.0f * std::exp(-2.0f);
                    for (uint32 c = 0; c < 3; ++c)
                        EXPECT_NEAR(result[c], float32(c + 2), 1.0e-5f);
                    EXPECT_NEAR(result[3], (1.0f / 255.0f) / (axis * axis), 1.0e-6f);
                }
                continue;
            }
            if (test == 3 || test == 8 || test == 9)
            {
                for (uint32 c = 0; c < 4; ++c) EXPECT_FLOAT_EQ(result[c], 0);
                continue;
            }
            if (test == 0)
                for (uint32 c = 0; c < 3; ++c) EXPECT_NEAR(result[c], float32(c + 2), 1.0e-5f);
            else if (test == 1)
                for (uint32 c = 0; c < 3; ++c) { EXPECT_GT(result[c], 0.35f); EXPECT_LT(result[c], 0.65f); }
            else if (test == 2)
                for (uint32 c = 0; c < 3; ++c) EXPECT_NEAR(result[c], half ? 0.625f : 1.0f, 1.0e-5f);
            else
                for (uint32 c = 0; c < 3; ++c) EXPECT_NEAR(result[c], 1.0f, 1.0e-5f);
            EXPECT_NEAR(result[3], 1.0f, 1.0e-5f);
        }
    }

    inline void ValidateSSRSpatialResolveNative(
        IRHIDevice& device, const std::filesystem::path& shaderDirectory)
    {
        ASSERT_NO_FATAL_FAILURE(ValidateSSRSpatialResolveVariant(device, shaderDirectory, false));
        ASSERT_NO_FATAL_FAILURE(ValidateSSRSpatialResolveVariant(device, shaderDirectory, true));
        ASSERT_NO_FATAL_FAILURE(ValidateSSRGridNative(device, shaderDirectory));
    }
} // namespace RVX::Test
