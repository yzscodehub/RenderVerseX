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
    /**
     * Execute the production layered-IBL evaluator with analytical fixtures.
     * Base NoV = 1 and coat NoV = 1/2 make the independent Fresnel reference
     * exactly 0.04 + 0.96 / 32 = 0.07. Fixed BRDF LUT inputs then permit explicit
     * expected responses without reimplementing the shader evaluator on CPU.
     *
     * This validates the selected-lobe replacement payload, not execution of
     * the full SSR composite or per-pixel Forward+/Deferred raster parity.
     */
    inline void ValidateLayeredSpecularNative(
        IRHIDevice& device, const std::filesystem::path& shaderDirectory)
    {
        using Vector = std::array<float32, 4>;
        using Color = std::array<double, 3>;
        struct Input
        {
            Vector normalRoughness{0.0f, 0.0f, 1.0f, 0.6f};
            Vector coatNormalRoughness{0.8660254037844386f, 0.0f, 0.5f, 0.2f};
            Vector viewCoatFactor{0.0f, 0.0f, 1.0f, 1.0f};
            Vector f0MaterialAO{0.08f, 0.16f, 0.24f, 1.0f};
            Vector f90ScreenAO{1.0f, 1.0f, 1.0f, 1.0f};
            Vector brdf{0.5f, 0.125f, 0.75f, 0.0625f};
            Vector baseRadianceTextureIBL{2.0f, 4.0f, 8.0f, 1.0f};
            Vector coatRadiance{8.0f, 4.0f, 2.0f, 0.0f};
        };
        struct Expected
        {
            const char* name = "";
            Color baseResponse{};
            Color coatResponse{};
            uint32 selectedLobe = 0;
            bool rejected = false;
        };
        constexpr size_t kCaseCount = 18;
        static_assert(sizeof(Input) == 128);
        std::array<Input, kCaseCount> inputs{};
        std::array<Expected, kCaseCount> expected{};
        constexpr Color kCoatResponse{0.0925, 0.0925, 0.0925};
        constexpr Color kMixedBaseResponse{0.15345, 0.19065, 0.22785};
        const auto disableBase = [](Input& input)
        {
            input.f0MaterialAO = {0.0f, 0.0f, 0.0f, 1.0f};
            input.f90ScreenAO = {0.0f, 0.0f, 0.0f, 1.0f};
        };

        disableBase(inputs[0]);
        expected[0] = {"specularFactor zero retains clearcoat", {}, kCoatResponse, 2};
        inputs[1].viewCoatFactor[3] = 0.0f;
        expected[1] = {"base only", {0.165, 0.205, 0.245}, {}, 1};
        expected[2] = {"mixed base dominant", kMixedBaseResponse, kCoatResponse, 1};
        inputs[3].f0MaterialAO = {0.005f, 0.005f, 0.005f, 1.0f};
        inputs[3].f90ScreenAO = {0.05f, 0.05f, 0.05f, 1.0f};
        expected[3] = {"mixed coat dominant", {0.0081375, 0.0081375, 0.0081375},
            kCoatResponse, 2};
        disableBase(inputs[4]);
        inputs[4].viewCoatFactor[3] = 0.0f;
        expected[4] = {"no responding lobes"};
        inputs[5].f0MaterialAO[3] = 0.0f;
        expected[5] = {"material AO zero"};
        inputs[6].f90ScreenAO[3] = 0.0f;
        expected[6] = {"screen AO zero"};
        inputs[7].baseRadianceTextureIBL = {1024.0f, 8192.0f, 65536.0f, 1.0f};
        inputs[7].coatRadiance = {32768.0f, 2048.0f, 512.0f, 0.0f};
        expected[7] = {"linear HDR is not clamped", kMixedBaseResponse, kCoatResponse, 1};
        inputs[8].baseRadianceTextureIBL[3] = 0.0f;
        inputs[8].viewCoatFactor[3] = 0.5f;
        expected[8] = {"fallback mixed layers", {0.03088, 0.06176, 0.09264},
            {0.028, 0.028, 0.028}, 1};
        disableBase(inputs[9]);
        inputs[9].baseRadianceTextureIBL[3] = 0.0f;
        expected[9] = {"fallback clearcoat only", {}, {0.056, 0.056, 0.056}, 2};
        inputs[10].baseRadianceTextureIBL = {0.0f, 0.0f, 0.0f, 1.0f};
        inputs[10].coatRadiance = {};
        expected[10] = {"black environment does not change lobe selection",
            kMixedBaseResponse, kCoatResponse, 1};
        inputs[11].baseRadianceTextureIBL[2] = std::numeric_limits<float32>::quiet_NaN();
        expected[11] = {"NaN radiance rejected", {}, {}, 0, true};
        inputs[12].normalRoughness[2] = 3.0f;
        inputs[12].coatNormalRoughness[0] *= 2.0f;
        inputs[12].coatNormalRoughness[2] *= 2.0f;
        inputs[12].viewCoatFactor[2] = 4.0f;
        expected[12] = {"input normals normalized", kMixedBaseResponse, kCoatResponse, 1};
        inputs[13].viewCoatFactor[1] = std::numeric_limits<float32>::infinity();
        expected[13] = {"infinite direction rejected", {}, {}, 0, true};

        // Independent quadrature: integrate Fresnel inside the microfacet
        // integral. The GPU only receives the separated A/B coefficients.
        // This detects applying view Fresnel a second time to the LUT.
        for (size_t index = 14; index < kCaseCount; ++index)
        {
            const bool coat = (index & 1) != 0;
            const double nv = index < 16 ? 0.2 : 0.6;
            const double roughness = index < 16 ? 0.25 : 0.65;
            const double f0 = coat ? 0.04 : 0.12;
            const double f90 = coat ? 1.0 : 0.8;
            const double alpha = roughness * roughness;
            double a = 0, b = 0, integral = 0;
            constexpr uint32 steps = 256;
            for (uint32 y = 0; y < steps; ++y)
            for (uint32 x = 0; x < steps; ++x)
            {
                const double u = (y + 0.5) / steps;
                const double hz = std::sqrt((1.0 - u) / (1.0 + (alpha * alpha - 1.0) * u));
                const double hx = std::sqrt(1.0 - hz * hz) *
                    std::cos(6.283185307179586 * (x + 0.5) / steps);
                const double vh = std::sqrt(1.0 - nv * nv) * hx + nv * hz;
                const double nl = 2.0 * vh * hz - nv;
                if (nl <= 0 || vh <= 0) continue;
                const double k = alpha * 0.5;
                const double g = nv / (nv * (1.0 - k) + k) *
                    nl / (nl * (1.0 - k) + k);
                const double weight = g * vh / (hz * nv);
                const double fc = std::pow(1.0 - vh, 5.0);
                a += (1.0 - fc) * weight;
                b += fc * weight;
                integral += (f0 + (f90 - f0) * fc) * weight;
            }
            a /= steps * steps; b /= steps * steps; integral /= steps * steps;
            auto& input = inputs[index];
            input.normalRoughness = {0, 0, 1, static_cast<float32>(roughness)};
            input.coatNormalRoughness = input.normalRoughness;
            input.viewCoatFactor = {static_cast<float32>(std::sqrt(1.0 - nv * nv)),
                0, static_cast<float32>(nv), coat ? 0.65f : 0.0f};
            input.brdf = {static_cast<float32>(a), static_cast<float32>(b),
                static_cast<float32>(a), static_cast<float32>(b)};
            input.f0MaterialAO = {0.12f, 0.12f, 0.12f, 1};
            input.f90ScreenAO = {0.8f, 0.8f, 0.8f, 1};
            if (coat) disableBase(input);
            const double value = integral * (coat ? 0.65 : 1.0);
            const Color response{value, value, value};
            expected[index] = {"integrated Fresnel LUT basis",
                coat ? Color{} : response, coat ? response : Color{}, coat ? 2u : 1u};
        }

        const auto includePath = shaderDirectory / "Include" / "LayeredIndirectSpecular.hlsli";
        ASSERT_TRUE(std::filesystem::is_regular_file(includePath));
        const std::string source = "#include \"" + includePath.generic_string() + "\"\n" + R"(
struct LayeredInput
{
    float4 normalRoughness;
    float4 coatNormalRoughness;
    float4 viewCoatFactor;
    float4 f0MaterialAO;
    float4 f90ScreenAO;
    float4 brdf;
    float4 baseRadianceTextureIBL;
    float4 coatRadiance;
};
struct LayeredOutput
{
    float4 baseResponse;
    float4 coatResponse;
    float4 baseContribution;
    float4 coatContribution;
    float4 total;
    float4 selectedBaseline;
    float4 selectedResponse;
    float4 selectedNormalRoughness;
};
StructuredBuffer<LayeredInput> Inputs : register(t0);
RWStructuredBuffer<LayeredOutput> Outputs : register(u1);
[numthreads(16, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= 18u) return;
    const LayeredInput input = Inputs[id.x];
    const RVXLayeredIndirectSpecular result = RVX_EvaluateLayeredIndirectSpecular(
        input.normalRoughness.xyz, input.coatNormalRoughness.xyz,
        input.viewCoatFactor.xyz, input.f0MaterialAO.rgb, input.f90ScreenAO.rgb,
        input.normalRoughness.w, input.viewCoatFactor.w, input.coatNormalRoughness.w,
        input.f0MaterialAO.w, input.f90ScreenAO.w, input.baseRadianceTextureIBL.w != 0.0,
        input.brdf.xy, input.brdf.zw, input.baseRadianceTextureIBL.rgb,
        input.coatRadiance.rgb);
    LayeredOutput output = (LayeredOutput)0;
    output.baseResponse = float4(result.baseResponse, 0.0);
    output.coatResponse = float4(result.clearcoatResponse, 0.0);
    output.baseContribution = float4(result.baseContribution, 0.0);
    output.coatContribution = float4(result.clearcoatContribution, 0.0);
    output.total = float4(result.total, float(id.x + 1u));
    output.selectedBaseline = float4(result.selectedBaseline, 0.0);
    output.selectedResponse = float4(result.selectedResponse, float(result.selectedLobe));
    output.selectedNormalRoughness = float4(result.selectedNormal, result.selectedRoughness);
    Outputs[id.x] = output;
}
)";
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        ShaderCompileOptions options;
        options.stage = RHIShaderStage::Compute;
        options.entryPoint = "CSMain";
        options.sourceCode = source.c_str();
        options.sourcePath = "LayeredSpecularNative.hlsl";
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
        shaderDesc.debugName = "LayeredSpecularNative";
        auto shader = device.CreateShader(shaderDesc);
        ASSERT_TRUE(shader);
        RHIDescriptorSetLayoutDesc setLayoutDesc;
        setLayoutDesc.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
        setLayoutDesc.AddBinding(1, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
        auto setLayout = device.CreateDescriptorSetLayout(setLayoutDesc);
        ASSERT_TRUE(setLayout);
        RHIPipelineLayoutDesc pipelineLayoutDesc;
        pipelineLayoutDesc.setLayouts = {setLayout.Get()};
        auto pipelineLayout = device.CreatePipelineLayout(pipelineLayoutDesc);
        ASSERT_TRUE(pipelineLayout);
        RHIComputePipelineDesc pipelineDesc;
        pipelineDesc.computeShader = shader.Get();
        pipelineDesc.pipelineLayout = pipelineLayout.Get();
        pipelineDesc.debugName = "LayeredSpecularNative";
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

        struct Output
        {
            Vector baseResponse{};
            Vector coatResponse{};
            Vector baseContribution{};
            Vector coatContribution{};
            Vector total{};
            Vector selectedBaseline{};
            Vector selectedResponse{};
            Vector selectedNormalRoughness{};
        };
        static_assert(sizeof(Output) == 128);
        RHIBufferDesc outputDesc;
        outputDesc.size = kCaseCount * sizeof(Output);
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
        std::array<Output, kCaseCount> outputs{};
        std::memcpy(outputs.data(), readbackBytes, sizeof(outputs));
        readback->Unmap();
        const auto expectNear = [](double actual, double reference)
        {
            EXPECT_TRUE(std::isfinite(actual));
            EXPECT_NEAR(actual, reference, std::max(2.0e-6, std::abs(reference) * 5.0e-6));
        };
        constexpr Color kNewRadiance{5.0, 7.0, 11.0};
        for (size_t index = 0; index < kCaseCount; ++index)
        {
            SCOPED_TRACE(expected[index].name);
            const auto& reference = expected[index];
            const auto& output = outputs[index];
            EXPECT_FLOAT_EQ(output.total[3], static_cast<float32>(index + 1));
            EXPECT_FLOAT_EQ(output.selectedResponse[3], static_cast<float32>(reference.selectedLobe));
            for (size_t channel = 0; channel < 3; ++channel)
            {
                SCOPED_TRACE(channel);
                // Malformed input is rejected before any multiply (including NaN * 0).
                const double base = reference.rejected ? 0.0 :
                    reference.baseResponse[channel] * inputs[index].baseRadianceTextureIBL[channel];
                const double coat = reference.rejected ? 0.0 :
                    reference.coatResponse[channel] * inputs[index].coatRadiance[channel];
                const double response = reference.selectedLobe == 1 ? reference.baseResponse[channel] :
                    reference.selectedLobe == 2 ? reference.coatResponse[channel] : 0.0;
                const double baseline = reference.selectedLobe == 1 ? base :
                    reference.selectedLobe == 2 ? coat : 0.0;
                expectNear(output.baseResponse[channel], reference.baseResponse[channel]);
                expectNear(output.coatResponse[channel], reference.coatResponse[channel]);
                expectNear(output.baseContribution[channel], base);
                expectNear(output.coatContribution[channel], coat);
                expectNear(output.total[channel], base + coat);
                expectNear(output.selectedResponse[channel], response);
                expectNear(output.selectedBaseline[channel], baseline);
                // Conservation of the unselected lobe, using the GPU payload.
                // Do not pretend this arithmetic is execution of the SSR pass.
                const double unselected = reference.selectedLobe == 1 ? coat : base;
                // Compare the independent lobe payload; subtracting two
                // rounded FP32 HDR totals on CPU is cancellation-prone and
                // does not exercise the GPU composite in this fixture.
                const double unselectedGPU = reference.selectedLobe == 1 ?
                    output.coatContribution[channel] : output.baseContribution[channel];
                expectNear(unselectedGPU +
                    kNewRadiance[channel] * output.selectedResponse[channel],
                    unselected + kNewRadiance[channel] * response);
            }
            Vector guide = reference.selectedLobe == 1 ? inputs[index].normalRoughness :
                reference.selectedLobe == 2 ? inputs[index].coatNormalRoughness : Vector{};
            if (reference.selectedLobe != 0)
            {
                const float length = std::sqrt(guide[0]*guide[0] + guide[1]*guide[1] + guide[2]*guide[2]);
                for (size_t c = 0; c < 3; ++c) guide[c] /= length;
            }
            for (size_t channel = 0; channel < 4; ++channel)
            {
                expectNear(output.selectedNormalRoughness[channel], guide[channel]);
            }
        }
        EXPECT_GT(outputs[0].total[0], 0.5f) << "Base specular disabled must not erase clearcoat";
        EXPECT_GT(outputs[7].total[2], 1000.0f) << "Linear HDR must remain unclamped";
        EXPECT_GT(outputs[2].coatContribution[0], 0.5f) << "Base SSR leaves coat IBL intact";
        EXPECT_GT(outputs[3].baseContribution[2], 0.01f) << "Coat SSR leaves base IBL intact";
    }
} // namespace RVX::Test
