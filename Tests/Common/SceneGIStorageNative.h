#pragma once

#include "RHI/RHI.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>

namespace RVX::Test
{
    /** Exercise a real RGBA16F UAV -> SRV, not just a half conversion intrinsic.
     * Alpha is an unscaled validity/age signal. The final HDR range is a
     * separate decision from admission of a high-valued incident estimate. */
    inline void ValidateSceneGIStorageNative(
        IRHIDevice& device, const std::filesystem::path& shaderDirectory)
    {
        struct Probe
        {
            float32 value;
            float32 expectedStored;
            float32 age;
            float32 irradianceScale;
        };
        // Expected binary16 values computed independently in indexed test
        // data. Include actual Northline peaks and nearest-even subnormals.
        constexpr float32 maxInput = 16.0f * 65504.0f;
        constexpr std::array probes{
            Probe{0.0f, 0.0f, 1.0f, 1.0f},
            Probe{0x1p-21f, 0.0f, 0.25f, 1.0f},
            Probe{0x1p-20f, 0x1p-24f, 0.5f, 1.0f},
            Probe{0x1p-10f, 0x1p-14f, 1.0f, 1.0f},
            Probe{1.0f, 0.0625f, 0.75f, 1.0f},
            Probe{1.0f + 0x1p-11f, 0.0625f, 0.5f, 1.0f},
            Probe{0.1f, 0.00624847412109375f, 0.125f, 1.0f},
            Probe{65504.0f, 4094.0f, 1.0f, 0.5f},
            Probe{66755.609375f, 4172.0f, 0.75f, 1.0f},
            Probe{106877.6796875f, 6680.0f, 1.0f, 0.25f},
            Probe{maxInput, 65504.0f, 1.0f, 1.0f},
            Probe{1.0f + 3.0f * 0x1p-11f, 0.0626220703125f, 0.5f, 1.0f},
            Probe{0x1p-10f - 0x1p-21f, 0x1p-14f, 0.25f, 1.0f},
            Probe{2.0f - 0x1p-11f, 0.125f, 0.125f, 1.0f},
            Probe{maxInput + 1.0f, -1.0f, 1.0f, 1.0f},
            Probe{-1.0f, -1.0f, 1.0f, 1.0f},
            Probe{std::numeric_limits<float32>::infinity(), -1.0f, 0.75f, 1.0f},
            Probe{std::numeric_limits<float32>::quiet_NaN(), -1.0f, 0.5f, 1.0f}
        };
        constexpr uint32 count = static_cast<uint32>(probes.size());
        struct Output
        {
            float32 stored, decoded, age, identity;
            float32 diffuse, materialized, diffuseFits, materializedFits;
        };
        static_assert(sizeof(Probe) == 16 && sizeof(Output) == 32);
        const auto storage = shaderDirectory / "RayTracing" / "SceneGIStorage.hlsli";
        const auto composite = shaderDirectory / "RayTracing" / "DiffuseGIComposite.hlsli";
        ASSERT_TRUE(std::filesystem::is_regular_file(storage));
        ASSERT_TRUE(std::filesystem::is_regular_file(composite));
        const std::string source = "#include \"" + storage.generic_string() +
            "\"\n#include \"" + composite.generic_string() + "\"\n" + R"(
#if WRITE_MODE
StructuredBuffer<float4> TestCases : register(t0);
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> Stored : register(u1);
#else
Texture2D<float4> Source : register(t0);
struct Result { float4 observed; float4 replaced; };
RWStructuredBuffer<Result> Results : register(u1);
#endif

[numthreads(1,1,1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
#if WRITE_MODE
    float4 args = TestCases[id.x];
    float value = args.x * RVX_SCENE_GI_STORAGE_SCALE;
    bool accept = (asuint(args.x) & 0x7fffffffu) < 0x7f800000u &&
                  RVX_IsDiffuseGIRadiance(value.xxx) && value <= 65504.0;
    float stored = -1.0;
    if (accept)
        stored = RVXRoundSceneGIStorage(value.xxx).x;
    Stored[id.xy] = float4(stored, args.w, float(id.x + 1u), accept ? args.z : -1.0);
#else
    float4 data = Source.Load(int3(id.xy, 0));
    float decoded = data.x * RVX_SCENE_GI_DECODE_SCALE;
    float3 diffuse, lit;
    bool a = RVX_TryReplaceIndirectDiffuse(4.0.xxx, 1.0.xxx, 0.75.xxx, decoded.xxx, data.y, diffuse);
    bool b = RVX_TryReplaceMaterializedIndirect(4.0.xxx, 1.0.xxx, 0.5.xxx, decoded.xxx, lit);
    Result result;
    result.observed = float4(data.x, decoded, data.a, data.z);
    result.replaced = float4(diffuse.x, lit.x, a && diffuse.x <= 65504.0 ? 1.0 : 0.0,
                             b && lit.x <= 65504.0 ? 1.0 : 0.0);
    Results[id.x] = result;
#endif
}
)";
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);

        RHIBufferDesc inputDesc;
        inputDesc.size = sizeof(probes);
        inputDesc.stride = sizeof(Probe);
        inputDesc.memoryType = RHIMemoryType::Upload;
        inputDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        auto input = device.CreateBuffer(inputDesc);
        ASSERT_TRUE(input);
        auto* mapped = input->Map();
        ASSERT_TRUE(mapped);
        std::memcpy(mapped, probes.data(), sizeof(probes));
        ASSERT_TRUE(input->CommitMappedWrite());

        auto texDesc = RHITextureDesc::Texture2D(count, 1, RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess);
        auto texture = device.CreateTexture(texDesc);
        ASSERT_TRUE(texture);
        RHITextureViewDesc texView;
        texView.format = texDesc.format;
        texView.type = RHITextureViewType::UnorderedAccess;
        auto uav = device.CreateTextureView(texture.Get(), texView);
        texView.type = RHITextureViewType::ShaderResource;
        auto srv = device.CreateTextureView(texture.Get(), texView);
        ASSERT_TRUE(uav && srv);

        RHIBufferDesc outputDesc;
        outputDesc.stride = sizeof(Output);
        outputDesc.size = sizeof(Output) * count;
        outputDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc;
        auto output = device.CreateBuffer(outputDesc);
        RHIBufferDesc readDesc;
        readDesc.size = outputDesc.size;
        readDesc.usage = RHIBufferUsage::CopyDst;
        readDesc.memoryType = RHIMemoryType::Readback;
        auto readback = device.CreateBuffer(readDesc);
        ASSERT_TRUE(output && readback);
        struct Stage
        {
            RHIShaderRef shader;
            RHIDescriptorSetLayoutRef setLayout;
            RHIPipelineLayoutRef layout;
            RHIPipelineRef pipeline;
            RHIDescriptorSetRef set;
        };
        std::array<Stage, 2> stages;
        for (uint32 i = 0; i < stages.size(); ++i)
        {
            auto& stage = stages[i];
            const bool encoding = i == 0u;
            ShaderCompileOptions options;
            options.stage = RHIShaderStage::Compute;
            options.entryPoint = "CSMain";
            options.sourceCode = source.c_str();
            options.sourcePath = "SceneGIStorageNative.hlsl";
            options.targetProfile = "cs_6_0";
            options.targetBackend = device.GetBackendType();
            options.defines.push_back({"WRITE_MODE", encoding ? "1" : "0"});
            const auto compiled = compiler->Compile(options);
            ASSERT_TRUE(compiled.success) << compiled.errorMessage;
            RHIShaderDesc shaderDesc;
            shaderDesc.stage = RHIShaderStage::Compute;
            shaderDesc.bytecode = compiled.bytecode.data();
            shaderDesc.bytecodeSize = compiled.bytecode.size();
            shaderDesc.entryPoint = "CSMain";
            stage.shader = device.CreateShader(shaderDesc);
            ASSERT_TRUE(stage.shader);
            RHIDescriptorSetLayoutDesc desc;
            desc.AddBinding(0, encoding ? RHIBindingType::ShaderResourceBuffer :
                                         RHIBindingType::SampledTexture, RHIShaderStage::Compute);
            desc.AddBinding(1, encoding ? RHIBindingType::StorageTexture :
                                         RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
            stage.setLayout = device.CreateDescriptorSetLayout(desc);
            ASSERT_TRUE(stage.setLayout);
            RHIPipelineLayoutDesc layout;
            layout.setLayouts = {stage.setLayout.Get()};
            stage.layout = device.CreatePipelineLayout(layout);
            ASSERT_TRUE(stage.layout);
            RHIComputePipelineDesc pipe;
            pipe.pipelineLayout = stage.layout.Get();
            pipe.computeShader = stage.shader.Get();
            stage.pipeline = device.CreateComputePipeline(pipe);
            ASSERT_TRUE(stage.pipeline);
            RHIDescriptorSetDesc set;
            set.SetLayout(stage.setLayout.Get());
            if (encoding)
                set.BindBuffer(0, input.Get()).BindTexture(1, uav.Get());
            else
                set.BindTexture(0, srv.Get()).BindBuffer(1, output.Get());
            stage.set = device.CreateDescriptorSet(set);
            ASSERT_TRUE(stage.set && stage.set->IsReadyForBinding(stage.setLayout.Get()));
        }

        auto context = device.CreateCommandContext(RHICommandQueueType::Graphics);
        auto fence = device.CreateFence(0);
        ASSERT_TRUE(context && fence);
        context->Begin();
        context->TextureBarrier(texture.Get(), RHIResourceState::Undefined, RHIResourceState::UnorderedAccess);
        context->SetPipeline(stages[0].pipeline.Get());
        context->SetDescriptorSet(0, stages[0].set.Get());
        context->Dispatch(count, 1, 1);
        context->TextureBarrier(texture.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::ShaderResource);
        context->BufferBarrier(output.Get(), RHIResourceState::Common, RHIResourceState::UnorderedAccess);
        context->SetPipeline(stages[1].pipeline.Get());
        context->SetDescriptorSet(0, stages[1].set.Get());
        context->Dispatch(count, 1, 1);
        context->BufferBarrier(output.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
        context->CopyBuffer(output.Get(), readback.Get(), 0, 0, outputDesc.size);
        context->End();
        const auto submitted = device.SubmitCommandContext(context.Get(), fence.Get());
        ASSERT_NE(submitted, 0u);
        device.WaitForFence(fence.Get(), submitted);
        ASSERT_GE(fence->GetCompletedValue(), submitted);
        ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);

        std::array<Output, count> results{};
        const auto* data = readback->Map();
        ASSERT_TRUE(data);
        std::memcpy(results.data(), data, sizeof(results));
        readback->Unmap();
        ::testing::Test::RecordProperty("Adapter", device.GetCapabilities().adapterName);
        ::testing::Test::RecordProperty("Driver", device.GetCapabilities().driverVersion);
        for (uint32 i = 0; i < count; ++i)
        {
            SCOPED_TRACE(i);
            const auto& test = probes[i];
            const auto& actual = results[i];
            EXPECT_EQ(actual.identity, static_cast<float32>(i + 1));
            EXPECT_EQ(actual.stored, test.expectedStored);
            if (test.expectedStored < 0)
            {
                EXPECT_EQ(actual.age, -1.0f);
                EXPECT_EQ(actual.diffuseFits, 0.0f);
                EXPECT_EQ(actual.materializedFits, 0.0f);
                continue;
            }
            EXPECT_EQ(actual.age, test.age);
            const double decoded = test.expectedStored * 16.0;
            EXPECT_EQ(actual.decoded, decoded);
            const double diffuse = 3.0 + decoded * 0.75 * test.irradianceScale / 3.141592653589793;
            EXPECT_NEAR(actual.diffuse, diffuse, (std::max)(1.e-6, diffuse * 2.e-6));
            EXPECT_NEAR(actual.materialized, decoded + 2.5, (std::max)(1.e-6, decoded * 2.e-7));
            EXPECT_EQ(actual.diffuseFits, diffuse <= 65504.0 ? 1.0f : 0.0f);
            EXPECT_EQ(actual.materializedFits, decoded + 2.5 <= 65504.0 ? 1.0f : 0.0f);
            const auto prefix = "StorageCase" + std::to_string(i);
            ::testing::Test::RecordProperty(prefix + "Incident", std::to_string(test.value));
            ::testing::Test::RecordProperty(prefix + "Stored", std::to_string(actual.stored));
            ::testing::Test::RecordProperty(prefix + "Decoded", std::to_string(actual.decoded));
        }
        ::testing::Test::RecordProperty("ProbeCount", std::to_string(count));
    }
} // namespace RVX
