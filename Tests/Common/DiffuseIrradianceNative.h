#pragma once

#include "RHI/RHI.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <numbers>
#include <string>

namespace RVX::Test
{
    /**
     * @brief Execute the production diffuse-IBL helper against a Lambert reference.
     *
     * A constant incident radiance L has hemispherical irradiance E = PI * L.
     * Its diffuse outgoing radiance is therefore reflectance * L. Inputs are
     * uploaded rather than shader constants, and output stays linear FP32:
     * exposure, tone mapping, Fresnel, specular IBL and AO cannot hide a PI error.
     * Consumer wiring is covered separately by PipelineCacheValidation; this
     * test is not evidence for a complete Forward+/Deferred environment draw.
     */
    inline void ValidateDiffuseIrradianceNative(
        IRHIDevice& device, const std::filesystem::path& shaderDirectory)
    {
        struct Case
        {
            std::array<float32, 3> incidentRadiance;
            std::array<float32, 3> diffuseReflectance;
        };
        constexpr std::array<Case, 6> cases{{
            {{1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f}},
            {{1.0f, 1.0f, 1.0f}, {0.18f, 0.18f, 0.18f}},
            {{0.25f, 1.0f, 2.0f}, {0.1f, 0.5f, 0.9f}},
            {{12.0f, 3.0f, 0.125f}, {0.75f, 0.25f, 0.5f}},
            {{0.0f, 0.0f, 0.0f}, {0.2f, 0.6f, 1.0f}},
            {{12.0f, 3.0f, 1.0f}, {0.0f, 0.0f, 0.0f}},
        }};
        struct Input
        {
            std::array<float32, 4> irradiance{};
            std::array<float32, 4> diffuseReflectance{};
        };
        static_assert(sizeof(Input) == 32);
        std::array<Input, cases.size()> inputs{};
        constexpr std::array<float32,6> cosines{0x1.000002p0f,1.0f,0.0f,0.5f,-1.0e-7f,1.01f};
        for (size_t index = 0; index < cases.size(); ++index)
        {
            inputs[index].irradiance[3] = cosines[index];
            for (size_t channel = 0; channel < 3; ++channel)
            {
                inputs[index].irradiance[channel] = static_cast<float32>(
                    std::numbers::pi * cases[index].incidentRadiance[channel]);
                inputs[index].diffuseReflectance[channel] =
                    cases[index].diffuseReflectance[channel];
            }
        }

        const auto includePath = shaderDirectory / "Include" / "BRDF.hlsli";
        ASSERT_TRUE(std::filesystem::is_regular_file(includePath));
        const std::string source = "#include \"" + includePath.generic_string() +
            "\"\n#include \"" + (shaderDirectory / "RayTracing/DiffuseGITransport.hlsli").generic_string() + "\"\n" + R"(
struct DiffuseInput
{
    float4 irradiance;
    float4 diffuseReflectance;
};
StructuredBuffer<DiffuseInput> Inputs : register(t0);
RWStructuredBuffer<float4> Outputs : register(u1);
[numthreads(8, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 12u) return;
    if (id.x >= 6u)
    {
        float4 moments = 0;
        for (uint i = 0; i < 4096u; ++i)
        {
            float3 a = RVX_ProgressiveDiffuseGIDirection(float3(0,0,1), i, id.x-6u, 0u);
            float3 b = RVX_ProgressiveDiffuseGIDirection(float3(0,0,1), i, id.x-6u, 1u);
            moments.xy += float2(a.z, (1-a.z*a.z)*(1-b.z*b.z)) / 4096.0;
            moments.z = max(moments.z, max(abs(dot(a,a)-1),abs(dot(b,b)-1)));
            moments.w += (!all(isfinite(a)) || !all(isfinite(b)) || a.z <= 0 || b.z <= 0) ? 1 : 0;
        }
        Outputs[id.x] = moments;
        return;
    }
    const DiffuseInput input = Inputs[id.x];
    Outputs[id.x] = float4(EvaluateLambertianIrradiance(
        input.irradiance.rgb, input.diffuseReflectance.rgb),
        F_SchlickRoughnessWithF90(input.irradiance.w,0.04.xxx,1.0.xxx,0.5).x);
}
)";
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        ShaderCompileOptions options;
        options.stage = RHIShaderStage::Compute;
        options.entryPoint = "CSMain";
        options.sourceCode = source.c_str();
        options.sourcePath = "DiffuseIrradianceNative.hlsl";
        options.targetProfile = "cs_6_0";
        options.targetBackend = device.GetBackendType();
        options.enableDebugInfo = true;
        const auto compiled = compiler->Compile(options);
        ASSERT_TRUE(compiled.success) << compiled.errorMessage;

        RHIShaderDesc shaderDesc;
        shaderDesc.stage = RHIShaderStage::Compute;
        shaderDesc.bytecode = compiled.bytecode.data();
        shaderDesc.bytecodeSize = compiled.bytecode.size();
        shaderDesc.entryPoint = "CSMain";
        shaderDesc.debugName = "DiffuseIrradianceNative";
        auto shader = device.CreateShader(shaderDesc);
        ASSERT_TRUE(shader);

        RHIDescriptorSetLayoutDesc setLayoutDesc;
        setLayoutDesc.AddBinding(0, RHIBindingType::ShaderResourceBuffer,
            RHIShaderStage::Compute);
        setLayoutDesc.AddBinding(1, RHIBindingType::StorageBuffer,
            RHIShaderStage::Compute);
        auto setLayout = device.CreateDescriptorSetLayout(setLayoutDesc);
        ASSERT_TRUE(setLayout);
        RHIPipelineLayoutDesc pipelineLayoutDesc;
        pipelineLayoutDesc.setLayouts = {setLayout.Get()};
        auto pipelineLayout = device.CreatePipelineLayout(pipelineLayoutDesc);
        ASSERT_TRUE(pipelineLayout);
        RHIComputePipelineDesc pipelineDesc;
        pipelineDesc.computeShader = shader.Get();
        pipelineDesc.pipelineLayout = pipelineLayout.Get();
        pipelineDesc.debugName = "DiffuseIrradianceNative";
        auto pipeline = device.CreateComputePipeline(pipelineDesc);
        ASSERT_TRUE(pipeline);

        RHIBufferDesc inputDesc;
        inputDesc.size = sizeof(inputs);
        inputDesc.stride = sizeof(Input);
        inputDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        inputDesc.memoryType = RHIMemoryType::Upload;
        auto inputBuffer = device.CreateBuffer(inputDesc);
        ASSERT_TRUE(inputBuffer);
        void* inputBytes = inputBuffer->Map();
        ASSERT_NE(inputBytes, nullptr);
        std::memcpy(inputBytes, inputs.data(), sizeof(inputs));
        inputBuffer->Unmap();

        using Output = std::array<float32, 4>;
        RHIBufferDesc outputDesc;
        outputDesc.size = 2 * cases.size() * sizeof(Output);
        outputDesc.stride = sizeof(Output);
        outputDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess |
            RHIBufferUsage::CopySrc;
        auto outputBuffer = device.CreateBuffer(outputDesc);
        ASSERT_TRUE(outputBuffer);
        RHIBufferDesc readbackDesc;
        readbackDesc.size = outputDesc.size;
        readbackDesc.usage = RHIBufferUsage::CopyDst;
        readbackDesc.memoryType = RHIMemoryType::Readback;
        auto readback = device.CreateBuffer(readbackDesc);
        ASSERT_TRUE(readback);

        RHIDescriptorSetDesc setDesc;
        setDesc.SetLayout(setLayout.Get()).BindBuffer(0, inputBuffer.Get())
            .BindBuffer(1, outputBuffer.Get());
        auto descriptorSet = device.CreateDescriptorSet(setDesc);
        ASSERT_TRUE(descriptorSet);
        auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
        ASSERT_TRUE(commands);
        commands->Begin();
        commands->BufferBarrier(outputBuffer.Get(), RHIResourceState::Common,
            RHIResourceState::UnorderedAccess);
        commands->SetPipeline(pipeline.Get());
        commands->SetDescriptorSet(0, descriptorSet.Get());
        commands->Dispatch(2, 1, 1);
        commands->BufferBarrier(outputBuffer.Get(), RHIResourceState::UnorderedAccess,
            RHIResourceState::CopySource);
        commands->CopyBuffer(outputBuffer.Get(), readback.Get(), 0, 0, outputDesc.size);
        commands->End();
        auto fence = device.CreateFence(0);
        ASSERT_TRUE(fence);
        const uint64 submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
        ASSERT_NE(submitted, 0u);
        device.WaitForFence(fence.Get(), submitted);
        ASSERT_GE(fence->GetCompletedValue(), submitted);

        const void* readbackBytes = readback->Map();
        ASSERT_NE(readbackBytes, nullptr);
        std::array<Output, 2 * cases.size()> outputs{};
        std::memcpy(outputs.data(), readbackBytes, sizeof(outputs));
        readback->Unmap();
        for (size_t index = 0; index < cases.size(); ++index)
        {
            SCOPED_TRACE(index);
            const double schlick = 0.04 + 0.46 * std::pow(1.0-std::clamp(double(cosines[index]),0.0,1.0),5.0);
            EXPECT_TRUE(std::isfinite(outputs[index][3]));
            EXPECT_NEAR(outputs[index][3],schlick,1.0e-6);
            for (size_t channel = 0; channel < 3; ++channel)
            {
                SCOPED_TRACE(channel);
                const double expected = static_cast<double>(
                    cases[index].incidentRadiance[channel]) *
                    cases[index].diffuseReflectance[channel];
                EXPECT_TRUE(std::isfinite(outputs[index][channel]));
                EXPECT_NEAR(outputs[index][channel], expected,
                    std::max(1.0e-6, std::abs(expected) * 2.0e-6));
            }
        }
        EXPECT_GT(outputs[3][0], 1.0f) << "Linear HDR radiance must not be clamped";
        for (size_t i = cases.size(); i < outputs.size(); ++i)
        {
            SCOPED_TRACE(i);
            EXPECT_NEAR(outputs[i][0], 2.0 / 3.0, 0.001);
            // Independent uniform radial squared samples have product mean 1/4.
            EXPECT_NEAR(outputs[i][1], 0.25, 0.01);
            EXPECT_LE(outputs[i][2], 2.0e-6f);
            EXPECT_FLOAT_EQ(outputs[i][3], 0.0f);
        }
    }
} // namespace RVX::Test
