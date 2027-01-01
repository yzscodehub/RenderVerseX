#pragma once

#include "RHI/RHI.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace RVX::Test
{
    /** Probe production selection, light and receiver predicates against a
     * closed-form side-lit white sheet. Visibility is a prescribed blocker,
     * so this exercises neither ray traversal nor the scene lighting loop. */
    inline void ValidateSceneGITransportNative(
        IRHIDevice& device, const std::filesystem::path& shaderDirectory)
    {
        using F4 = std::array<float32, 4>;
        constexpr uint32 domain = 1u << 24;
        constexpr uint32 samples = 1u << 14;
        constexpr uint32 mixture = 1, shade = 2, lights = 4, casts = 8, blocked = 16;
        constexpr uint32 lit = mixture | shade | lights;
        constexpr uint32 unlit = 1u << 7, caster = 1u << 8, disableReception = 1u << 9;
        struct Input
        {
            F4 tintTau{1, 1, 1, 0};
            uint32 flags = 0, mode = lit, random24 = 0, specular = 0;
        };
        struct Output
        {
            F4 diffuseWeight, throughSignedId, directShadow, radianceLights, intervals;
        };
        static_assert(sizeof(Input) == 32 && sizeof(Output) == 80);

        // Number of transmitting integers among all 2^24 inputs. Specify
        // these independently of the shader, including both deterministic
        // endpoints and the last representable draw before each transition.
        struct Case
        {
            std::string name;
            Input input;
            uint32 threshold;
            uint32 sampleCount = samples;
        };
        std::vector<Case> cases{
            {"opaque", {}, 0},
            {"small", {{1, 1, 1, 0.0001f}}, 1678},
            {"half", {{1, 1, 1, 0.5f}}, domain / 2},
            {"below one bin", {{1, 1, 1, 0x1p-32f}}, 1},
            {"green peak", {{0.125f, 0.75f, 0.5f, 0.5f}}, 3 * domain / 8},
            {"blue peak", {{0, 0.25f, 1, 0.5f}}, domain / 2},
            {"red peak", {{1, 0.25f, 0, 0.5f}}, domain / 2},
            {"full with specular light", {{1, 1, 1, 1}, 0, lit, 0, 1}, 15 * domain / 16},
            {"full without light", {{1, 1, 1, 1}, 0, mixture | shade}, domain},
            {"full unlit", {{1, 1, 1, 1}, unlit}, domain},
            {"capped with diffuse", {{1, 1, 1, 1.0f - 0x1p-24f}, 0, mixture | shade}, 15 * domain / 16},
            {"EXIT", {{1, 1, 1, 0.5f}, 0, 0}, domain, 0},
            {"occlusion", {{1, 1, 1, 0.5f}, 0, lights}, domain, 0},
            {"occlusion opaque", {{1, 1, 1, 0}, 0, lights}, 0, 0},
            {"unlit", {{1, 1, 1, 0}, unlit}, 0, 0},
            {"no lights", {{1, 1, 1, 0}, 0, mixture | shade}, 0, 0},
            {"diffuse only candidate", {{1, 1, 1, 0.5f}, 0, mixture | shade}, domain / 2, 0}
        };
        for (uint32 bits = 0; bits < 16; ++bits)
        {
            Input input;
            input.flags = ((bits & 1) ? caster : 0) | ((bits & 2) ? disableReception : 0);
            input.mode = lit | ((bits & 4) ? casts : 0) | ((bits & 8) ? blocked : 0);
            cases.push_back({"shadow mask " + std::to_string(bits), input, 0, 0});
        }

        std::vector<Input> inputs;
        for (const auto& test : cases)
        {
            auto row = test.input;
            row.random24 = test.threshold ? test.threshold - 1 : domain - 1;
            inputs.push_back(row);
            row.random24 = test.threshold % domain;
            inputs.push_back(row);
            // One fixed-seed draw per equal-width stratum. The empirical
            // branch count can differ from its expectation by at most one.
            uint32 seed = 0x9e3779b9u;
            for (uint32 j = 0; j < test.sampleCount; ++j)
            {
                seed = 1664525u * seed + 1013904223u;
                row.random24 = j * (domain / samples) + (seed >> 22);
                inputs.push_back(row);
            }
        }
        const uint32 elements = static_cast<uint32>(inputs.size());
        const auto selection = shaderDirectory / "RayTracing" / "SceneGITransport.hlsli";
        const auto surface = shaderDirectory / "Include" / "SurfaceTransport.hlsli";
        ASSERT_TRUE(std::filesystem::is_regular_file(selection)) << selection;
        ASSERT_TRUE(std::filesystem::is_regular_file(surface)) << surface;
        const std::string source = "#include \"" + selection.generic_string() +
            "\"\n#include \"" + surface.generic_string() + "\"\n" +
            "#define TEST_ELEMENTS " + std::to_string(elements) + "u\n" + R"(
struct Probe { float4 tintTau; uint flags, mode, random24, specular; };
struct Result { float4 diffuseWeight, throughSignedId, directShadow, radianceLights, intervals; };
StructuredBuffer<Probe> Cases : register(t0);
RWStructuredBuffer<Result> Results : register(u1);
[numthreads(64,1,1)]
void CSMain(uint3 dispatch : SV_DispatchThreadID)
{
    uint i = dispatch.x;
    if (i >= TEST_ELEMENTS) return;
    Probe a = Cases[i];
    RVXTransportSurface s = (RVXTransportSurface)0;
    s.parameters.header.x = 1u;
    s.normal = float3(0, 0, 1);
    s.coatNormal = s.normal;
    s.baseColor = 1.0;
    s.roughness = 1.0;
    s.ior = 1.5;
    s.specular = float(a.specular);
    s.specularColor = 1.0;
    s.transmission = a.tintTau.w;
    float3 V = s.normal;
    float3 L = float3(0.6, 0.0, 0.8);
    float3 diffuse = RVXTransportDiffuseResponse(s, V);
    float3 through = RVXTransportTransmission(s, V, 0.0) * a.tintTau.rgb;
    bool candidate = RVXSceneCanEvaluateLights((a.mode & 2u) != 0u,
        (a.flags & RT_MATERIAL_UNLIT) != 0u, (a.mode & 4u) != 0u);
    bool shadow = RVXSceneRequiresShadow(a.flags, (a.mode & 8u) != 0u);
    RVXSceneTransportChoice choice = RVXSceneChooseTransport(
        diffuse, through, (a.mode & 1u) != 0u, candidate, a.random24);
    bool visible = !shadow || (a.mode & 16u) == 0u;
    float3 direct = candidate && visible && !choice.transmit ?
        RVXDirectSum(RVXEvaluateTransport(s, V, L)) * choice.weight : 0.0;
    // Both continuation directions see black. Emission is an independent
    // per-hit term and survives either choice, including a blocked light.
    float3 emission = float3(0.125, 0.25, 0.5);
    Result o;
    o.diffuseWeight = float4(choice.transmit ? 0.0 : diffuse * choice.weight, choice.weight);
    o.throughSignedId = float4(choice.transmit ? through * choice.weight : 0.0,
                              (choice.transmit ? -1.0 : 1.0) * float(i + 1u));
    o.directShadow = float4(direct, shadow ? 1.0 : 0.0);
    o.radianceLights = float4(emission + direct, candidate ? 1.0 : 0.0);
    o.intervals = float4(RVXSceneLocalShadowInterval(0.001, 0.001),
                         RVXSceneLocalShadowInterval(2.0, 0.001));
    Results[i] = o;
}
)";
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        ShaderCompileOptions options;
        options.stage = RHIShaderStage::Compute;
        options.entryPoint = "CSMain";
        options.sourceCode = source.c_str();
        options.sourcePath = "SceneGITransportNative.hlsl";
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
        shaderDesc.debugName = "SceneGITransportNative";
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
        pipelineDesc.debugName = "SceneGITransportNative";
        auto pipeline = device.CreateComputePipeline(pipelineDesc);
        ASSERT_TRUE(pipeline);

        RHIBufferDesc inputDesc;
        inputDesc.size = inputs.size() * sizeof(Input);
        inputDesc.stride = sizeof(Input);
        inputDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        inputDesc.memoryType = RHIMemoryType::Upload;
        auto inputBuffer = device.CreateBuffer(inputDesc);
        ASSERT_TRUE(inputBuffer);
        void* inputBytes = inputBuffer->Map();
        ASSERT_NE(inputBytes, nullptr);
        std::memcpy(inputBytes, inputs.data(), inputs.size() * sizeof(Input));
        ASSERT_TRUE(inputBuffer->CommitMappedWrite());

        RHIBufferDesc outputDesc;
        outputDesc.size = elements * sizeof(Output);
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
        ASSERT_TRUE(descriptorSet && descriptorSet->IsReadyForBinding(setLayout.Get()));
        auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
        ASSERT_TRUE(commands);
        commands->Begin();
        commands->BufferBarrier(outputBuffer.Get(), RHIResourceState::Common,
            RHIResourceState::UnorderedAccess);
        commands->SetPipeline(pipeline.Get());
        commands->SetDescriptorSet(0, descriptorSet.Get());
        commands->Dispatch((elements + 63u) / 64u, 1, 1);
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

        ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
        const void* readbackBytes = readback->Map();
        ASSERT_NE(readbackBytes, nullptr);
        std::vector<Output> outputs(elements);
        std::memcpy(outputs.data(), readbackBytes, outputs.size() * sizeof(Output));
        readback->Unmap();

        ::testing::Test::RecordProperty("Adapter", device.GetCapabilities().adapterName);
        ::testing::Test::RecordProperty("Driver", device.GetCapabilities().driverVersion);
        ::testing::Test::RecordProperty("ProbeCount", std::to_string(elements));
        ::testing::Test::RecordProperty("Strata", std::to_string(samples));
        constexpr double pi = 3.14159265358979323846;
        constexpr std::array<double, 3> emission{0.125, 0.25, 0.5};
        const auto matches = [](double actual, double expected)
        {
            return std::isfinite(actual) && std::abs(actual - expected) <=
                (std::max)(1.e-8, std::abs(expected) * 6.e-6);
        };
        ASSERT_FALSE(outputs.empty());
        const auto& range = outputs.front().intervals;
        EXPECT_NEAR(range[0], 0.00025f, 1.e-9f);
        EXPECT_NEAR(range[1], 0.00075f, 1.e-9f);
        EXPECT_NEAR(range[2], 0.001f, 1.e-9f);
        EXPECT_NEAR(range[3], 1.999f, 1.e-6f);
        size_t offset = 0;
        double opaqueDirect = 0, smallDirect = 0;
        for (const auto& test : cases)
        {
            SCOPED_TRACE(test.name);
            const auto& a = test.input;
            const bool canLight = (a.mode & (shade | lights)) == (shade | lights) && !(a.flags & unlit);
            const bool shadow = (a.mode & casts) && !(a.flags & disableReception);
            const bool visible = !shadow || !(a.mode & blocked);
            const double p = static_cast<double>(test.threshold) / domain;
            const double tau = a.tintTau[3];
            const double receiver = a.specular ? 0.96 : 1.0;
            const double diffuse = receiver * (1.0 - tau);
            // For N.V = 1, N.L = 0.8 and roughness 1, GGX D = 1/pi,
            // G = 1/(2*1.8), V.H = sqrt(0.9). A full sheet still reflects.
            const double fresnel = a.specular ? 0.04 + 0.96 * std::pow(1.0 - std::sqrt(0.9), 5) : 0;
            const double direct = canLight && visible ?
                (diffuse + fresnel / 3.6) * 0.8 / pi : 0;
            std::array<double, 3> diffuseSum{}, throughSum{}, directSum{};
            uint32 transmitted = 0;
            for (uint32 j = 0; j < 2 + test.sampleCount; ++j, ++offset)
            {
                const auto draw = inputs[offset].random24;
                const auto& o = outputs[offset];
                const bool transmit = draw < test.threshold;
                const double weight = 1.0 / (transmit ? p : 1.0 - p);
                const float32 id = static_cast<float32>(offset + 1);
                if (o.throughSignedId[3] != (transmit ? -id : id) ||
                    o.directShadow[3] != (shadow ? 1.0f : 0.0f) ||
                    o.radianceLights[3] != (canLight ? 1.0f : 0.0f) ||
                    !matches(o.diffuseWeight[3], weight))
                    FAIL() << "Draw " << draw << " expected transmit/weight/shadow/light "
                           << transmit << "/" << weight << "/" << shadow << "/" << canLight
                           << ", observed signed row/weight/shadow/light " << o.throughSignedId[3]
                           << "/" << o.diffuseWeight[3] << "/" << o.directShadow[3]
                           << "/" << o.radianceLights[3];
                if (j >= 2 && transmit)
                    ++transmitted;
                for (size_t c = 0; c < 3; ++c)
                {
                    const double d = transmit ? 0 : diffuse * weight;
                    const double t = transmit ? receiver * tau * a.tintTau[c] * weight : 0;
                    const double l = transmit ? 0 : direct * weight;
                    if (!matches(o.diffuseWeight[c], d) || !matches(o.throughSignedId[c], t) ||
                        !matches(o.directShadow[c], l) || !matches(o.radianceLights[c], emission[c] + l))
                        FAIL() << "Draw " << draw << " channel " << c
                               << " expected diffuse/through/direct/total " << d << "/" << t
                               << "/" << l << "/" << emission[c] + l << ", observed "
                               << o.diffuseWeight[c] << "/" << o.throughSignedId[c]
                               << "/" << o.directShadow[c] << "/" << o.radianceLights[c];
                    if (j >= 2)
                    {
                        diffuseSum[c] += o.diffuseWeight[c];
                        throughSum[c] += o.throughSignedId[c];
                        directSum[c] += o.directShadow[c];
                    }
                }
            }
            if (!test.sampleCount)
                continue;
            const double n = test.sampleCount;
            EXPECT_NEAR(transmitted, n * p, 1.0);
            // Exact stratum occupancy for integral n*p, otherwise account
            // for the one stratum split by the transport threshold.
            const double countError = std::abs(transmitted / n - p);
            const double surfaceError = p < 1 ? countError / (1.0 - p) : 0;
            const double transmissionError = p > 0 ? countError / p : 0;
            for (size_t c = 0; c < 3; ++c)
            {
                const double through = receiver * tau * a.tintTau[c];
                EXPECT_NEAR(diffuseSum[c] / n, diffuse, diffuse * surfaceError + 2.e-6);
                EXPECT_NEAR(throughSum[c] / n, through, through * transmissionError + 2.e-6);
                EXPECT_NEAR(directSum[c] / n, direct, direct * surfaceError + 2.e-6);
            }
            if (test.name == "opaque") opaqueDirect = directSum[0] / n;
            if (test.name == "small") smallDirect = directSum[0] / n;
            if (test.name == "full with specular light")
                EXPECT_GT(directSum[0] / n, 0.0028);
        }
        ASSERT_EQ(offset, outputs.size());
        ASSERT_GT(opaqueDirect, 0.25);
        EXPECT_NEAR(smallDirect / opaqueDirect, 0.9999, 1.0 / samples + 2.e-6);
        ::testing::Test::RecordProperty("OpaqueDirect", std::to_string(opaqueDirect));
        ::testing::Test::RecordProperty("SmallTransmissionDirect", std::to_string(smallDirect));
    }
} // namespace RVX::Test
