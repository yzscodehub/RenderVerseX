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
#include <utility>
#include <vector>

namespace RVX::Test
{
    /** Native arithmetic and angular quadrature of the production HLSL header.
     * The tests do not trace rays or establish raster, visibility or scene parity.
     * The slab and 80-micrometre fiber controls cover only the local models. */
    inline void ValidateSurfaceTransportNative(
        IRHIDevice& device, const std::filesystem::path& shaderDirectory)
    {
        using V4 = std::array<float32, 4>;
        constexpr double pi = 3.14159265358979323846;
        constexpr float32 halfPi = 1.5707963267948966f;
        constexpr uint32 anisotropy = 1, sheen = 2, leaf = 4, solid = 8, subsurface = 16, fiber = 32;
        struct Input
        {
            std::array<uint32, 4> header{1, 0, 0, 0};
            V4 normalRoughness{0, 0, 1, 0.5f};
            V4 coatNormalRoughness{0, 0, 1, 0.5f};
            V4 tangentSign{1, 0, 0, 1};
            V4 baseMetal{1, 1, 1, 0};
            V4 optical{1.5f, 1, 0, 0}; // IOR, specular weight, coat, transmission
            V4 specularThickness{1, 1, 1, 0.01f};
            V4 absorptionDistance{0.25f, 0.5f, 1, 0.5f};
            V4 viewPath{0, 0, 1, 0};
            V4 light{0, 0, 1, 0};
            V4 grain{0, 0, 0.35f, 0.65f};
            V4 cloth{0, 0, 0, 0.55f};
            V4 foliage{0, 0, 0, 0};
            V4 slab{0.01f, 0.01f, 0.01f, 0};
            V4 absorption{};
        };
        enum Term : size_t
        {
            Diffuse, Specular, Coat, Sheen, Through, Total, Indirect, Transmission, Volume, TermCount
        };
        using Output = std::array<V4, TermCount>;
        static_assert(sizeof(Input) == 240 && sizeof(Output) == 144);
        std::vector<Input> inputs;
        std::vector<const char*> labels;
        const auto add = [&](const char* label, const Input& input)
        {
            inputs.push_back(input);
            labels.push_back(label);
            return inputs.size() - 1;
        };

        Input white;
        Input base = white;
        base.baseMetal = {0.25f, 0.5f, 0.75f, 0};
        const auto dielectric = add("normal dielectric", base);
        const auto normalWhite = add("normal white", white);
        auto material = base;
        material.baseMetal[3] = 1;
        const auto conductor = add("normal conductor", material);
        material = base;
        material.normalRoughness[3] = 1;
        const auto roughLimit = add("roughness one", material);
        material = base;
        material.optical[0] = 2;
        const auto highIor = add("normal IOR 2", material);
        material = base;
        material.specularThickness = {0.25f, 0.5f, 1, 0.01f};
        const auto tinted = add("specular tint", material);
        material = base;
        material.optical[1] = 0;
        const auto noSpecular = add("zero specular weight", material);
        material = base;
        material.viewPath = {0.866025404f, 0, 0.5f, 0};
        material.light = {-0.866025404f, 0, 0.5f, 0};
        const auto mirror60 = add("60 degree mirror pair", material);
        material = base;
        material.light = {0.866025404f, 0, 0.5f, 0};
        const auto angled = add("incidence 60", material);
        std::swap(material.viewPath, material.light);
        const auto swapped = add("outgoing 60", material);
        material = base;
        material.light = {0, 0, -1, 0};
        const auto opposite = add("exactly opposite directions", material);
        material.light = {1, 0, 0, 0};
        const auto horizon = add("lighting on horizon", material);
        material.viewPath = {-1, 0, 0, 0};
        add("antipodal horizon, no half vector", material);

        material = base;
        material.optical[2] = 1;
        const auto alignedCoat = add("aligned dielectric coat", material);
        material.coatNormalRoughness = {0.866025404f, 0, 0.5f, 0.5f};
        const auto tiltCoat = add("coat faces both directions at 60 degrees", material);
        material.light = {0.866025404f, 0, -0.5f, 0};
        const auto coatOnly = add("positive coat over unlit base", material);
        material.light = {-0.866025404f, 0, 0.5f, 0};
        const auto backCoat = add("light behind coat", material);
        std::swap(material.viewPath, material.light);
        const auto backCoatView = add("view behind coat", material);

        Input brushed = white;
        brushed.header[1] = anisotropy;
        brushed.light = {0.6f, 0, 0.8f, 0};
        const auto isotropicFlag = add("zero anisotropy", brushed);
        material = brushed;
        material.header[1] = 0;
        const auto isotropic = add("isotropic reference", material);
        brushed.grain[0] = 0.6f;
        const auto along = add("along tangent", brushed);
        material = brushed;
        material.light = {0, 0.6f, 0.8f, 0};
        const auto across = add("across tangent", material);
        material.grain[1] = halfPi;
        const auto rotatedAcross = add("rotated across", material);
        material = brushed;
        material.grain[1] = halfPi;
        const auto rotatedAlong = add("rotated along", material);
        material = brushed;
        material.tangentSign = {0, 0, 1, -1};
        const auto collinear = add("parallel tangent and normal", material);
        material.tangentSign = {};
        const auto noGrain = add("zero tangent", material);

        Input thin = white;
        thin.optical[3] = 1;
        const auto sheet = add("thin sheet with no volume segment", thin);
        material = base;
        material.optical[3] = 0.25f;
        const auto partial = add("partial transmission reserves diffuse energy", material);
        Input glass = thin;
        glass.header[1] = solid;
        const auto missingExit = add("solid without exit", glass);
        glass.viewPath[3] = -0.25f;
        const auto invalidExit = add("negative exit segment", glass);
        glass.viewPath[3] = 0.25f;
        const auto halfPath = add("half attenuation distance", glass);
        glass.viewPath[3] = 0.5f;
        const auto onePath = add("one attenuation distance", glass);
        glass.viewPath[3] = 1;
        const auto twoPaths = add("two attenuation distances", glass);
        material = glass;
        material.absorptionDistance = {0, 0, 0, 0};
        const auto disabledVolume = add("disabled absorption", material);
        material.absorptionDistance[3] = 1;
        const auto blackVolume = add("opaque absorption", material);
        material.viewPath[3] = 0;
        const auto zeroPower = add("zero path and zero attenuation color", material);

        Input cloth = white;
        cloth.header[1] = sheen;
        cloth.cloth = {0.75f, 0.35f, 0.1f, 0.55f};
        Input blade = white;
        blade.header[1] = leaf;
        blade.foliage = {0.85f, 0.45f, 0.15f, 0.75f};
        blade.light = {0.6f, 0, -0.8f, 0};
        const auto backLeaf = add("tinted leaf backlight", blade);
        material = blade;
        material.foliage[3] = 0;
        const auto dryLeaf = add("zero leaf weight", material);
        Input skin = white;
        skin.header[1] = subsurface;
        skin.slab = {0.04f, 0.02f, 0.01f, 0.8f};
        skin.light = blade.light;
        const auto thinSkin = add("local slab at 10 mm", skin);
        material = skin;
        material.specularThickness[3] = 0.08f;
        const auto thickSkin = add("local slab at 80 mm", material);
        material = skin;
        material.slab[3] = 0;
        const auto noSlab = add("zero slab weight", material);
        Input hair = white;
        hair.header[1] = fiber;
        material = hair;
        material.tangentSign = {0, 0, 0, 1};
        const auto noStrand = add("fiber missing tangent", material);
        material.tangentSign = {1, 0, 0, 0};
        const auto noHandedness = add("fiber missing handedness", material);
        material = thin;
        material.absorptionDistance[0] = std::numeric_limits<float32>::quiet_NaN();
        const auto badColor = add("NaN attenuation color at zero length", material);
        material = thin;
        material.absorptionDistance[3] = std::numeric_limits<float32>::infinity();
        const auto badDistance = add("infinite attenuation distance at zero length", material);
        material = thin;
        material.absorptionDistance[3] = 0;
        material.viewPath[3] = std::numeric_limits<float32>::quiet_NaN();
        const auto badLength = add("NaN path length with absorption disabled", material);

        // Each angular row spans both hemispheres. The counter-based fixed
        // phase shifts azimuth uniformly within a ring without sampling poles.
        const size_t points = inputs.size();
        constexpr uint32 samples = 2 * 64 * 64;
        const auto whiteFurnace = add("white dielectric", white);
        material = white;
        material.baseMetal[3] = 1;
        const auto metalFurnace = add("single-scatter white conductor", material);
        material = white;
        material.optical[2] = 1;
        add("coated white", material);
        material = white;
        material.viewPath = {0.6f, 0, 0.8f, 0};
        add("white at oblique view", material);
        add("anisotropic white", brushed);
        const auto clothFurnace = add("cloth", cloth);
        const auto leafFurnace = add("leaf", blade);
        const auto skinFurnace = add("subsurface slab", skin);
        const auto hairFurnace = add("neutral fiber", hair);
        material = hair;
        std::swap(material.grain[2], material.grain[3]);
        const auto swappedFiber = add("exchanged fiber widths", material);
        material = hair;
        material.absorption = {0, 12500, 50000, 0};
        const auto dyedFiber = add("fiber absorption over 80 micrometres", material);
        const auto thinFurnace = add("thin sheet including discrete transmission", thin);
        const auto glassFurnace = add("solid including measured transmission", glass);

        const uint32 elements = static_cast<uint32>(points + (inputs.size() - points) * samples);
        const auto includePath = shaderDirectory / "Include" / "SurfaceTransport.hlsli";
        ASSERT_TRUE(std::filesystem::is_regular_file(includePath)) << includePath;
        const std::string source = "#include \"" + includePath.generic_string() + "\"\n" +
            "#define TEST_POINTS " + std::to_string(points) + "u\n" +
            "#define TEST_SAMPLES " + std::to_string(samples) + "u\n" +
            "#define TEST_ELEMENTS " + std::to_string(elements) + "u\n" + R"(
struct SurfaceCase
{
    uint4 header;
    float4 normalRoughness, coatNormalRoughness, tangentSign, baseMetal;
    float4 optical, specularThickness, absorptionDistance, viewPath, light;
    float4 grain, cloth, foliage, slab, absorption;
};
struct Response { float4 terms[9]; };
StructuredBuffer<SurfaceCase> Cases : register(t0);
RWStructuredBuffer<Response> Results : register(u1);
[numthreads(64,1,1)]
void CSMain(uint3 dispatch : SV_DispatchThreadID)
{
    uint i = dispatch.x;
    if (i >= TEST_ELEMENTS) return;
    uint index = i < TEST_POINTS ? i : TEST_POINTS + (i - TEST_POINTS) / TEST_SAMPLES;
    SurfaceCase a = Cases[index];
    RVXTransportSurface s = (RVXTransportSurface)0;
    s.normal = a.normalRoughness.xyz;
    s.roughness = a.normalRoughness.w;
    s.coatNormal = a.coatNormalRoughness.xyz;
    s.coatRoughness = a.coatNormalRoughness.w;
    s.tangent = a.tangentSign.xyz;
    s.tangentSign = a.tangentSign.w;
    s.baseColor = a.baseMetal.xyz;
    s.metallic = a.baseMetal.w;
    s.ior = a.optical.x;
    s.specular = a.optical.y;
    s.coat = a.optical.z;
    s.transmission = a.optical.w;
    s.specularColor = a.specularThickness.xyz;
    s.thickness = a.specularThickness.w;
    s.attenuationColor = a.absorptionDistance.xyz;
    s.attenuationDistance = a.absorptionDistance.w;
    s.parameters.header = a.header;
    s.parameters.grain = a.grain;
    s.parameters.sheen = a.cloth;
    s.parameters.leaf = a.foliage;
    s.parameters.subsurface = a.slab;
    s.parameters.fiber = a.absorption;
    float3 V = a.viewPath.xyz;
    float3 L = a.light.xyz;
    if (i >= TEST_POINTS)
    {
        uint sampleIndex = (i - TEST_POINTS) % TEST_SAMPLES;
        uint ring = sampleIndex / 64u;
        uint phase = (0x53a9u + ring * 40503u) & 65535u;
        float z = (float(ring) + 0.5) / 64.0 - 1.0;
        float phi = (float(sampleIndex % 64u) + float(phase) / 65536.0) * (6.283185307179586 / 64.0);
        L = float3(cos(phi), sin(phi), 0.0) * sqrt(1.0 - z*z) + float3(0.0, 0.0, z);
    }
    RVXDirectTransport response = RVXEvaluateTransport(s, V, L);
    Response o;
    o.terms[0] = float4(response.diffuse, 0);
    o.terms[1] = float4(response.specular, 0);
    o.terms[2] = float4(response.clearcoat, 0);
    o.terms[3] = float4(response.sheen, 0);
    const float handedWeight = (i & 2u) ? ((i & 1u) ? -1.e-7 : 1.e-7) : (0.5 * a.optical.x - 0.5 * a.optical.x);
    o.terms[4] = float4(response.through, RVXInterpolatedHandedness(handedWeight));
    // Three unit vertex normals (-X,+X,+X), near cancellation, and
    // inverse-transpose X scale of about 1/100 as seen on real facades.
    // Read a varying input so these are not just compile-time constants.
    const float orientation = (i & 1u) ? -1.0 : 1.0;
    const float residual = a.optical.x;
    o.terms[0].w = RVXNormalizeShadingNormal(float3(orientation * residual * 1.0e-8, 0, 0)).x;
    o.terms[1].w = RVXNormalizeShadingNormal(float3(orientation * residual * 1.0e+22, 0, 0)).x;
    o.terms[2].w = RVXNormalizeShadingNormal(float3(0, 0, 0)).x;
    o.terms[3].w = RVXNormalizeShadingNormal(float3(asfloat(0x7fc00000u), 0, 0)).x;
    o.terms[5] = float4(RVXDirectSum(response), float(i + 1u));
    o.terms[6] = float4(RVXTransportDiffuseResponse(s, V), float(index + 1u));
    o.terms[7] = float4(RVXTransportTransmission(s, V, a.viewPath.w), L.z);
    o.terms[8] = float4(RVXVolumeTransmittance(s.attenuationColor, s.attenuationDistance, a.viewPath.w), 0);
    o.terms[8].w = RVX_MATERIAL_TRANSPORT_ANISOTROPY == 1u && RVX_MATERIAL_TRANSPORT_SHEEN == 2u &&
                   RVX_MATERIAL_TRANSPORT_LEAF == 4u && RVX_MATERIAL_TRANSPORT_SOLID == 8u &&
                   RVX_MATERIAL_TRANSPORT_SUBSURFACE == 16u && RVX_MATERIAL_TRANSPORT_FIBER == 32u ? 1.0 : 0.0;
    Results[i] = o;
}
)";
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        ShaderCompileOptions options;
        options.stage = RHIShaderStage::Compute;
        options.entryPoint = "CSMain";
        options.sourceCode = source.c_str();
        options.sourcePath = "SurfaceTransportNative.hlsl";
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
        shaderDesc.debugName = "SurfaceTransportNative";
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
        pipelineDesc.debugName = "SurfaceTransportNative";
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
        inputBuffer->Unmap();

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
        ASSERT_TRUE(descriptorSet);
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

        const void* readbackBytes = readback->Map();
        ASSERT_NE(readbackBytes, nullptr);
        std::vector<Output> outputs(elements);
        std::memcpy(outputs.data(), readbackBytes, outputs.size() * sizeof(Output));
        readback->Unmap();

        constexpr std::array<const char*, TermCount> terms{
            "diffuse", "specular", "coat", "sheen", "through", "total",
            "indirect", "transmission", "volume"};
        const auto check = [&](size_t point, Term term, size_t c, double expected)
        {
            const double allowed = (std::max)(3.0e-6, std::abs(expected) * 5.0e-5);
            EXPECT_NEAR(outputs[point][term][c], expected, allowed)
                << labels[point] << " / " << terms[term] << " / channel " << c;
        };

        // Check every output, including exact opposites, horizon directions
        // and degenerate tangent inputs. Stop at the first corrupt sample.
        for (size_t i = 0; i < outputs.size(); ++i)
        {
            const size_t index = i < points ? i : points + (i - points) / samples;
            const size_t sample = i < points ? 0 : (i - points) % samples;
            const auto& row = outputs[i];
            const float32 orientation = (i & 1u) ? -1.0f : 1.0f;
            if (std::abs(row[Diffuse][3] - orientation) > 2.0e-6f ||
                std::abs(row[Specular][3] - orientation) > 2.0e-6f ||
                !std::isfinite(row[Diffuse][3]) || !std::isfinite(row[Specular][3]) ||
                row[Coat][3] != 0.0f || row[Sheen][3] != 0.0f)
                FAIL() << "Transformed shading normal lost its sign or accepted an invalid direction at " << i;
            if (row[Through][3] != ((i & 3u) == 3u ? -1.0f : 1.0f))
                FAIL() << "Mirrored interpolated tangent sign tie was not deterministic at " << i;
            if (row[Volume][3] != 1.0f)
                FAIL() << "Surface extension bit values differ from the paired ABI";
            if (row[Total][3] != static_cast<float32>(i + 1) ||
                row[Indirect][3] != static_cast<float32>(index + 1))
                FAIL() << "Missing or aliased readback " << labels[index] << " / sample " << sample;
            if (i >= points && row[Transmission][3] != (static_cast<double>(sample / 64) + 0.5) / 64.0 - 1.0)
                FAIL() << "Unexpected equal-solid-angle ordinate " << labels[index] << " / sample " << sample;
            for (size_t c = 0; c < 3; ++c)
            {
                double sum = 0;
                for (size_t t = 0; t < TermCount; ++t)
                {
                    const double value = row[t][c];
                    if (!std::isfinite(value) || value < -1.0e-6 || (t >= Indirect && value > 1.00001))
                        FAIL() << labels[index] << " / " << terms[t] << " / sample " << sample
                               << " / channel " << c << " invalid response " << value;
                    if (t < Total)
                        sum += value;
                }
                if (std::abs(sum - row[Total][c]) > 3.0e-6 * (1.0 + sum))
                    FAIL() << labels[index] << " / sample " << sample << " / channel " << c
                           << " direct sum " << row[Total][c] << " versus components " << sum;
            }
        }

        // Closed-form limits only. At the 60-degree mirror pair H=N,
        // F=0.07 and the correlated Smith denominator reduces to sqrt(19)/8.
        constexpr std::array<double, 3> halfAbsorption{0.5, 0.7071067811865475, 1.0};
        constexpr std::array<double, 3> oneAbsorption{0.25, 0.5, 1.0};
        constexpr std::array<double, 3> doubleAbsorption{0.0625, 0.25, 1.0};
        for (size_t c = 0; c < 3; ++c)
        {
            SCOPED_TRACE("surface transport channel " + std::to_string(c));
            const double color = base.baseMetal[c];
            check(normalWhite, Diffuse, c, 0.96 / pi);
            check(normalWhite, Specular, c, 0.16 / pi);
            check(roughLimit, Specular, c, 0.01 / pi);
            check(dielectric, Diffuse, c, 0.96 * color / pi);
            check(dielectric, Specular, c, 0.16 / pi);
            check(dielectric, Indirect, c, 0.96 * color);
            for (Term t : {Coat, Sheen, Through, Transmission})
                check(dielectric, t, c, 0);
            check(conductor, Specular, c, 4.0 * color / pi);
            check(conductor, Diffuse, c, 0);
            check(conductor, Indirect, c, 0);
            check(highIor, Specular, c, 4.0 / (9.0 * pi));
            check(tinted, Specular, c, 0.16 * inputs[tinted].specularThickness[c] / pi);
            check(noSpecular, Specular, c, 0);
            check(mirror60, Specular, c, 2.24 / (pi * std::sqrt(19.0)));
            for (Term t : {Diffuse, Specular})
                check(angled, t, c, 0.5 * outputs[swapped][t][c]);
            check(opposite, Total, c, 0);
            check(horizon, Total, c, 0);

            check(alignedCoat, Coat, c, 0.16 / pi);
            check(coatOnly, Diffuse, c, 0);
            check(coatOnly, Specular, c, 0);
            EXPECT_GT(outputs[coatOnly][Coat][c], 1.0e-4f) << labels[coatOnly];
            check(backCoat, Coat, c, 0);
            check(backCoatView, Coat, c, 0);
            for (Term t : {Diffuse, Specular})
            {
                check(alignedCoat, t, c, 0.96 * 0.96 * outputs[dielectric][t][c]);
                check(tiltCoat, t, c, 0.93 * 0.93 * outputs[dielectric][t][c]);
            }
            check(tiltCoat, Indirect, c, 0.93 * 0.96 * color);
            check(isotropicFlag, Specular, c, outputs[isotropic][Specular][c]);
            check(rotatedAlong, Specular, c, outputs[across][Specular][c]);
            check(rotatedAcross, Specular, c, outputs[along][Specular][c]);
            EXPECT_GT(std::abs(outputs[along][Specular][c] - outputs[across][Specular][c]), 1.0e-4f)
                << "Authored tangent must distinguish the two axes";

            check(sheet, Transmission, c, 0.96);
            check(sheet, Indirect, c, 0);
            check(partial, Diffuse, c, 0.75 * 0.96 * color / pi);
            check(partial, Indirect, c, 0.75 * 0.96 * color);
            check(missingExit, Transmission, c, 0);
            check(invalidExit, Transmission, c, 0);
            check(halfPath, Volume, c, halfAbsorption[c]);
            check(onePath, Volume, c, oneAbsorption[c]);
            check(twoPaths, Volume, c, doubleAbsorption[c]);
            check(halfPath, Transmission, c, 0.96 * halfAbsorption[c]);
            check(onePath, Transmission, c, 0.96 * oneAbsorption[c]);
            check(twoPaths, Transmission, c, 0.96 * doubleAbsorption[c]);
            check(disabledVolume, Volume, c, 1);
            check(blackVolume, Volume, c, 0);
            check(zeroPower, Volume, c, 1);
            for (size_t index : {collinear, noGrain, noStrand, noHandedness})
            {
                check(index, Total, c, 0);
                check(index, Indirect, c, 0);
                check(index, Transmission, c, 0);
            }
            for (size_t index : {badColor, badDistance, badLength})
            {
                check(index, Volume, c, 0);
                check(index, Transmission, c, 0);
            }
            check(dryLeaf, Through, c, 0);
            check(noSlab, Through, c, 0);
            EXPECT_GT(outputs[backLeaf][Through][c], 1.0e-5f) << labels[backLeaf];
            EXPECT_GT(outputs[thinSkin][Through][c], outputs[thickSkin][Through][c] + 1.0e-5f)
                << "Longer travel through the same slab must attenuate backlighting";
        }
        EXPECT_GT(outputs[backLeaf][Through][0], outputs[backLeaf][Through][2] + 1.0e-4f)
            << "Leaf tint must reach the reverse hemisphere";

        // The direct lobes already contain |N.L|. Integrate uniformly in
        // solid angle, without multiplying by another cosine. Add the single
        // discrete transmission event once, outside the angular sum.
        using Integrals = std::array<std::array<double, 3>, TermCount>;
        std::vector<Integrals> integrals(inputs.size());
        const auto offset = [=](size_t index) { return points + (index - points) * samples; };
        constexpr double weight = 4.0 * pi / samples;
        const auto& capabilities = device.GetCapabilities();
        ::testing::Test::RecordProperty("Adapter", capabilities.adapterName);
        ::testing::Test::RecordProperty("Driver", capabilities.driverVersion);
        ::testing::Test::RecordProperty("AnalyticCases", std::to_string(points));
        ::testing::Test::RecordProperty("Furnaces", std::to_string(inputs.size() - points));
        ::testing::Test::RecordProperty("DirectionsPerFurnace", std::to_string(samples));
        ::testing::Test::RecordProperty("OutputRecords", std::to_string(outputs.size()));
        double maximumEnergy = 0.0;
        for (size_t index = points; index < inputs.size(); ++index)
        {
            SCOPED_TRACE(labels[index]);
            const auto first = offset(index);
            const auto prefix = "Furnace" + std::to_string(index - points);
            ::testing::Test::RecordProperty(prefix + "Case", labels[index]);
            auto& integral = integrals[index];
            for (size_t i = first; i < first + samples; ++i)
                for (size_t t = 0; t <= Total; ++t)
                    for (size_t c = 0; c < 3; ++c)
                        integral[t][c] += weight * outputs[i][t][c];

            for (size_t c = 0; c < 3; ++c)
            {
                const double discrete = (index == thinFurnace || index == glassFurnace)
                    ? outputs[first][Transmission][c] : 0.0;
                const double energy = integral[Total][c] + discrete;
                maximumEnergy = (std::max)(maximumEnergy, energy);
                ::testing::Test::RecordProperty(
                    prefix + "Energy" + std::to_string(c), std::to_string(energy));
                // Allow 1% for the finite uniform grid, including GGX peaks.
                EXPECT_LE(integral[Total][c] + discrete, 1.01)
                    << "White furnace channel " << c << ", reflected and backlit "
                    << integral[Total][c] << ", discrete " << discrete;
            }
        }
        for (size_t c = 0; c < 3; ++c)
        {
            SCOPED_TRACE("white furnace channel " + std::to_string(c));
            EXPECT_GE(integrals[whiteFurnace][Total][c], 0.93) << "White dielectric energy lost beyond reciprocal Fresnel reservation";
            // Unit Fresnel and alpha=1/4 give about 0.916 directional
            // hemispherical reflectance for single-scattering GGX at NoV=1.
            EXPECT_NEAR(integrals[metalFurnace][Specular][c], 0.916, 0.012);
            EXPECT_GT(integrals[clothFurnace][Sheen][c], 1.0e-6) << "Missing cloth lobe";
            for (size_t index : {clothFurnace, leafFurnace, skinFurnace})
                EXPECT_LT(integrals[index][Diffuse][c], integrals[whiteFurnace][Diffuse][c] - 1.0e-6)
                    << labels[index] << " must reserve base energy";
            EXPECT_GT(integrals[leafFurnace][Through][c], 1.0e-5);
            EXPECT_GT(integrals[skinFurnace][Through][c], 1.0e-5);
        }
        EXPECT_GT(integrals[hairFurnace][Total][0], 1.0e-4) << "Missing fiber scattering";
        EXPECT_NEAR(integrals[dyedFiber][Total][0], integrals[hairFurnace][Total][0], 1.0e-4);
        EXPECT_GT(integrals[dyedFiber][Total][0], integrals[dyedFiber][Total][1] + 1.0e-4);
        EXPECT_GT(integrals[dyedFiber][Total][1], integrals[dyedFiber][Total][2] + 1.0e-4);
        double fiberDifference = 0.0;
        for (size_t i = 0; i < samples; ++i)
            fiberDifference += weight * std::abs(outputs[offset(hairFurnace) + i][Total][0] -
                                                  outputs[offset(swappedFiber) + i][Total][0]);
        ::testing::Test::RecordProperty("PeakChannelEnergy", std::to_string(maximumEnergy));
        ::testing::Test::RecordProperty("SwappedFiberL1", std::to_string(fiberDifference));
        EXPECT_GT(fiberDifference, 1.0e-4) << "Longitudinal and azimuthal widths must affect angular scatter";
    }
} // namespace RVX::Test
