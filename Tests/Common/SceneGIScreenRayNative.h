#pragma once

#include "RHI/RHI.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

namespace RVX::Test
{
    // Exercise the production screen proposal only. A miss asks the caller
    // for its original hardware ray. No TLAS or secondary shading runs here.
    inline void DispatchSceneGIScreenRayNative(IRHIDevice& device, const std::filesystem::path& directory)
    {
        enum Case : uint32
        {
            Plane, Tilted, Leftward, Grazing, Self, Offscreen, Background, Backface,
            Seam, DepthStep, NoResponse, NormalStep, Ineligible, WrongSlot, OutOfRange, NoRow, Count
        };
        constexpr uint32 width = 31, height = 2 * Count * 3, pitch = 256;
        using Bytes = std::array<uint8, 4>;
        using Row = std::array<uint32, 4>;
        std::array<float32, width * height> depth{};
        std::array<Bytes, width * height> normal{}, response{};
        std::array<uint32, width * height> identity{};
        // Three rows per case leave a full four-neighbour patch around the
        // target. Depth at z=10 is 1.25 - 5/10, or its reverse.
        for (uint32 y = 0; y < height; ++y)
        {
            const auto test = y / 3 % Count;
            const bool reverse = y >= height / 2;
            for (uint32 x = 0; x < width; ++x)
            {
                const auto i = y * width + x;
                const bool upper = y % 3 == 0 && x == width / 2;
                depth[i] = reverse ? 0.25f : 0.75f;
                if (test == Background && x == 13) depth[i] = reverse ? 0.f : 1.f;
                if (test == DepthStep && upper) depth[i] = 0.5f;
                normal[i] = {255, 255, 0, 255}; // Octahedral -Z
                if (test == Tilted) normal[i] = {0, 240, 0, 255};
                if (test == Grazing) normal[i] = {0, 208, 0, 255};
                if (test == Backface || (test == NormalStep && upper)) normal[i] = {128, 128, 0, 255};
                response[i] = {128, 128, 128, 255};
                if (test == NoResponse && x == width / 2 && y % 3 == 1) response[i][3] = 0;
                identity[i] = 2;
                if (test == Seam && upper) identity[i] = 1;
                if (test == Ineligible) identity[i] = 3;
                if (test == WrongSlot) identity[i] = 4;
                if (test == OutOfRange) identity[i] = 6;
                if (test == NoRow) identity[i] = 5;
            }
        }

        const auto header = directory / "RayTracing" / "SceneGIScreenRay.hlsli";
        ASSERT_TRUE(std::filesystem::is_regular_file(header));
        const std::string source = R"(
Texture2D<float> GIDepth : register(t0);
Texture2D<float4> GINormal : register(t1);
Texture2D<float4> GIReceiverResponse : register(t2);
Texture2D<uint> GIScreenIdentity : register(t3);
StructuredBuffer<uint4> GIScreenSlots : register(t4);
struct Observation { uint4 identity; float4 normalT; float4 positionHit; uint4 stamp; };
RWStructuredBuffer<Observation> Results : register(u5);
static uint4 GIExtentSamplesSeed;
static float4x4 GIScreenViewProjection, GIInverseViewProjection;
static const float4 GICameraAndDistance = float4(0, 0, 0, 20);
static const float4 GIEnvironmentAndBias = float4(1, 0, 0.001, 0);
)" + std::string("#include \"") + header.generic_string() + "\"\n" + R"(
[numthreads(1,1,1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    uint w, h;
    GIDepth.GetDimensions(w, h);
    GIExtentSamplesSeed = uint4(w, h, 1, 0);
    const uint index = id.x + id.y * (h / 6);
    const float a = id.y ? -0.25 : 1.25;
    const float b = id.y ? 5.0 : -5.0;
    // clip = (fx*x, fy*y, a*z+b, z). The wall spans 8 mm per pixel.
    GIScreenViewProjection = float4x4(2500.0/w,0,0,0, 0,2500.0/h,0,0, 0,0,a,b, 0,0,1,0);
    GIInverseViewProjection = float4x4(w/2500.0,0,0,0, 0,h/2500.0,0,0, 0,0,0,1, 0,0,1/b,-a/b);
    precise float y = (0.5*h - (3*index + 1.5)) * 0.008;
    float3 origin = float3(-0.030, y, 9.960);
    float3 direction = float3(0.6, 0, 0.8);
    if (id.x == TILTED) origin.x += 0.002;
    if (id.x == LEFTWARD) { origin.x = 0.030; direction.x = -0.6; }
    if (id.x == SELF_HIT) origin = float3(-0.012, y, 9.984);
    if (id.x == OFFSCREEN) origin.x = 0.106;
    if (id.x == GRAZING)
    {
        // Across the target cell z goes from 9.9984 to 9.99872. A tilted
        // shading plane intersects the ray here, but the actual wall does not.
        origin = float3(-0.036, y, 9.99712);
        direction = normalize(float3(1, 0, 0.04));
    }
    RVXScreenHit hit;
    const bool accepted = RVXTraceScreenFirst(origin, direction, hit);
    Observation result;
    result.identity = uint4(hit.pixel, hit.slot, hit.materialRow);
    result.normalT = float4(hit.normal, hit.t);
    result.positionHit = float4(hit.position, accepted ? 1.0 : 0.0);
    result.stamp = uint4(index + 1, GIScreenSlots[0].xw, GIScreenSlots[1].z);
    Results[index] = result;
}
)";
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        ShaderCompileOptions options;
        options.stage = RHIShaderStage::Compute;
        options.targetBackend = device.GetBackendType();
        options.sourcePath = "SceneGIScreenRayNative.hlsl";
        options.sourceCode = source.c_str();
        options.targetProfile = "cs_6_0";
        options.entryPoint = "CSMain";
        options.defines = {{"TILTED", std::to_string(Tilted)}, {"LEFTWARD", std::to_string(Leftward)},
            {"SELF_HIT", std::to_string(Self)}, {"OFFSCREEN", std::to_string(Offscreen)},
            {"GRAZING", std::to_string(Grazing)}};
        const auto compiled = compiler->Compile(options);
        ASSERT_TRUE(compiled.success) << compiled.errorMessage;
        RHIShaderDesc shaderDesc;
        shaderDesc.stage = options.stage;
        shaderDesc.entryPoint = options.entryPoint;
        shaderDesc.bytecode = compiled.bytecode.data();
        shaderDesc.bytecodeSize = compiled.bytecode.size();
        auto shader = device.CreateShader(shaderDesc);
        ASSERT_TRUE(shader);
        RHIDescriptorSetLayoutDesc bindings;
        for (uint32 i = 0; i < 4; ++i)
            bindings.AddBinding(i, RHIBindingType::SampledTexture, options.stage);
        bindings.AddBinding(4, RHIBindingType::ShaderResourceBuffer, options.stage);
        bindings.AddBinding(5, RHIBindingType::StorageBuffer, options.stage);
        auto setLayout = device.CreateDescriptorSetLayout(bindings);
        ASSERT_TRUE(setLayout);
        RHIPipelineLayoutDesc layoutDesc;
        layoutDesc.setLayouts = {setLayout.Get()};
        auto layout = device.CreatePipelineLayout(layoutDesc);
        ASSERT_TRUE(layout);
        RHIComputePipelineDesc pipelineDesc;
        pipelineDesc.pipelineLayout = layout.Get();
        pipelineDesc.computeShader = shader.Get();
        auto pipeline = device.CreateComputePipeline(pipelineDesc);
        ASSERT_TRUE(pipeline);

        auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
        auto fence = device.CreateFence(0);
        ASSERT_TRUE(commands && fence);
        commands->Begin();
        struct Input
        {
            RHIFormat format;
            const void* data;
            RHITextureRef texture{};
            RHITextureViewRef srv{};
            RHIBufferRef upload{};
        };
        Input inputs[] = {{RHIFormat::D32_FLOAT, depth.data()}, {RHIFormat::RGBA8_UNORM, normal.data()},
            {RHIFormat::RGBA8_UNORM, response.data()}, {RHIFormat::R32_UINT, identity.data()}};
        static_assert(width * 4 <= pitch);
        RHIDescriptorSetDesc set;
        set.SetLayout(setLayout.Get());
        for (uint32 i = 0; i < 4; ++i)
        {
            auto& src = inputs[i];
            auto usage = RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst;
            if (i == 0) usage = usage | RHITextureUsage::DepthStencil;
            src.texture = device.CreateTexture(RHITextureDesc::Texture2D(width, height, src.format, usage));
            ASSERT_TRUE(src.texture);
            RHITextureViewDesc view;
            view.type = RHITextureViewType::ShaderResource;
            view.format = src.format;
            if (i == 0) view.subresourceRange.aspect = RHITextureAspect::Depth;
            src.srv = device.CreateTextureView(src.texture.Get(), view);
            ASSERT_TRUE(src.srv);
            set.BindTexture(i, src.srv.Get());
            RHIBufferDesc upload;
            upload.size = pitch * height;
            upload.usage = RHIBufferUsage::CopySrc;
            upload.memoryType = RHIMemoryType::Upload;
            src.upload = device.CreateBuffer(upload);
            ASSERT_TRUE(src.upload);
            auto* data = static_cast<uint8*>(src.upload->Map());
            ASSERT_TRUE(data);
            for (uint32 y = 0; y < height; ++y)
                std::memcpy(data + y * pitch, static_cast<const uint8*>(src.data) + y * width * 4, width * 4);
            ASSERT_TRUE(src.upload->CommitMappedWrite());
            RHIBufferTextureCopyDesc copy;
            copy.bufferRowPitch = pitch;
            copy.textureRegion = {0, 0, width, height};
            commands->TextureBarrier(src.texture.Get(), RHIResourceState::Undefined, RHIResourceState::CopyDest);
            commands->CopyBufferToTexture(src.upload.Get(), src.texture.Get(), copy);
            commands->TextureBarrier(src.texture.Get(), RHIResourceState::CopyDest, RHIResourceState::ShaderResource);
        }

        struct Observation
        {
            Row identity;
            std::array<float32, 4> normalT, positionHit;
            Row stamp;
        };
        static_assert(sizeof(Observation) == 64);
        // Each table is tested with all rays under both depth conventions.
        // The only possible hits run from x=-.030, -.028, +.030 to
        // x=0, +.002, 0 respectively, with z increasing from 9.96 to 10.
        constexpr uint32 plane = 1u << Plane, tilted = 1u << Tilted, left = 1u << Leftward;
        constexpr uint32 all = plane | tilted | left;
        constexpr Row enabled{0x53434e32u, 2, 0, 6};
        const auto point = [](float32 x, float32 y, float32 z)
        {
            return Row{std::bit_cast<uint32>(x), std::bit_cast<uint32>(y), std::bit_cast<uint32>(z), 0};
        };
        // The ray is parallel to the Y faces. Match the exact binary32
        // ordinate of Plane in each half of the image for boundary contact.
        constexpr float32 y0 = (height * 0.5f - 1.5f) * 0.008f;
        constexpr float32 y1 = -1.5f * 0.008f;
        const Row nearMin = point(-.04f, -1, 9.975f), nearMax = point(.04f, 1, 9.985f);
        const Row farMin = point(-.04f, -1, 10.01f), farMax = point(.04f, 1, 10.03f);
        const auto boxes = [&](uint32 count, bool obstructLast)
        {
            std::vector<Row> rows;
            for (uint32 i = 0; i < count; ++i)
            {
                const bool obstruct = obstructLast && i + 1 == count;
                rows.push_back(obstruct ? nearMin : farMin);
                rows.push_back(obstruct ? nearMax : farMax);
            }
            return rows;
        };
        struct Scenario
        {
            const char* name;
            uint32 hitMask;
            Row header;
            std::vector<Row> bounds{};
        };
        const Scenario scenarios[] = {
            {"opaque", all, enabled},
            {"scene blocked", 0, {enabled[0], 2, 1, 6}},
            {"no eligible slots", 0, {enabled[0], 0, 0, 6}},
            {"unknown version", 0, {0x53434e31u, 2, 0, 6}},
            {"short slot table", 0, {enabled[0], 2, 0, 8}},
            {"in front", 0, enabled, {nearMin, nearMax}},
            {"behind wall", all, enabled, {farMin, farMax}},
            {"behind origin", all, enabled, {point(-.06f, -1, 9.93f), point(.06f, 1, 9.95f)}},
            {"parallel outside", all, enabled, {point(-.04f, .5f, 9.975f), point(.04f, 1, 9.985f)}},
            {"parallel on face", tilted | left, enabled, {
                point(-.04f, y0, 9.975f), point(.04f, y0 + .01f, 9.985f),
                point(-.04f, y1, 9.975f), point(.04f, y1 + .01f, 9.985f)}},
            {"origin inside", tilted | left, enabled, {point(-.031f, -1, 9.95f), point(-.029f, 1, 9.97f)}},
            {"touch only at t=0", tilted | left, enabled, {point(-.04f, -1, 9.95f), point(-.030f, 1, 9.97f)}},
            {"negative X crossing", plane | tilted, enabled, {point(.01f, -1, 9.975f), point(.02f, 1, 9.985f)}},
            // X overlaps the start of the segment, Z only the far end.
            {"disjoint intervals", all, enabled, {point(-.029f, -1, 9.995f), point(-.024f, 1, 9.999f)}},
            {"truncated box", 0, enabled, {farMin}},
            {"inverted bounds", 0, enabled, {farMax, farMin}},
            {"nonfinite bounds", 0, enabled, {point(std::numeric_limits<float32>::quiet_NaN(), -1, 10.01f), farMax}},
            {"at capacity", all, enabled, boxes(256, false)},
            {"last box blocks", 0, enabled, boxes(256, true)},
            {"over capacity", 0, enabled, boxes(257, false)}
        };
        constexpr auto passCount = std::size(scenarios);
        using Results = std::array<Observation, 2 * Count>;
        std::array<Results, passCount> observed{};
        RHIBufferDesc out;
        out.size = sizeof(Results);
        out.stride = sizeof(Observation);
        out.usage = RHIBufferUsage::Structured | RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopySrc;
        auto output = device.CreateBuffer(out);
        RHIBufferDesc read;
        read.size = sizeof(observed);
        read.usage = RHIBufferUsage::CopyDst;
        read.memoryType = RHIMemoryType::Readback;
        auto readback = device.CreateBuffer(read);
        ASSERT_TRUE(output && readback);
        set.BindBuffer(5, output.Get());
        std::array<RHIBufferRef, passCount> tables;
        std::array<RHIDescriptorSetRef, passCount> sets;
        commands->SetPipeline(pipeline.Get());
        for (uint32 i = 0; i < sets.size(); ++i)
        {
            const auto& scenario = scenarios[i];
            SCOPED_TRACE(scenario.name);
            // A distinct slot 1 generation detects a stale descriptor or copy
            // even when consecutive scenarios share identical header fields.
            std::vector<Row> slots = {scenario.header, {9, 1, i + 1, 1}, {37, 2, 7, 1},
                {37, 3, 7, 0}, {37, 2, 7, 1}, {0xffffffffu, 5, 7, 1}};
            slots.insert(slots.end(), scenario.bounds.begin(), scenario.bounds.end());
            RHIBufferDesc table;
            table.size = slots.size() * sizeof(Row);
            table.stride = sizeof(Row);
            table.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
            table.memoryType = RHIMemoryType::Upload;
            tables[i] = device.CreateBuffer(table);
            ASSERT_TRUE(tables[i]);
            auto* mapped = tables[i]->Map();
            ASSERT_TRUE(mapped);
            std::memcpy(mapped, slots.data(), slots.size() * sizeof(Row));
            ASSERT_TRUE(tables[i]->CommitMappedWrite());
            auto pass = set;
            pass.BindBuffer(4, tables[i].Get());
            sets[i] = device.CreateDescriptorSet(pass);
            ASSERT_TRUE(sets[i] && sets[i]->IsReadyForBinding(setLayout.Get()));
            commands->BufferBarrier(output.Get(), i ? RHIResourceState::CopySource : RHIResourceState::Common,
                                    RHIResourceState::UnorderedAccess);
            commands->SetDescriptorSet(0, sets[i].Get());
            commands->Dispatch(Count, 2, 1);
            commands->BufferBarrier(output.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
            commands->CopyBuffer(output.Get(), readback.Get(), 0, i * sizeof(Results), sizeof(Results));
        }
        commands->End();
        const auto submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
        ASSERT_NE(submitted, 0u);
        device.WaitForFence(fence.Get(), submitted);
        ASSERT_GE(fence->GetCompletedValue(), submitted);
        ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
        const auto* data = readback->Map();
        ASSERT_TRUE(data);
        std::memcpy(observed.data(), data, sizeof(observed));
        readback->Unmap();
        ::testing::Test::RecordProperty("Adapter", device.GetCapabilities().adapterName);
        ::testing::Test::RecordProperty("Driver", device.GetCapabilities().driverVersion);
        for (uint32 pass = 0; pass < observed.size(); ++pass)
        {
            const auto& scenario = scenarios[pass];
            SCOPED_TRACE(scenario.name);
            for (uint32 i = 0; i < observed[pass].size(); ++i)
            {
                SCOPED_TRACE(i);
                const auto& sample = observed[pass][i];
                const auto test = i % Count;
                const Row stamp{i + 1, scenario.header[0], scenario.header[3], pass + 1};
                ASSERT_EQ(sample.stamp, stamp);
                const bool hit = (scenario.hitMask & (1u << test)) != 0;
                EXPECT_EQ(sample.positionHit[3], hit ? 1.f : 0.f);
                if (!hit) continue;
                // (10 - 9.96) / 0.8 = 0.05. Oct bytes (0,240) unfold
                // to normalize(-2,0,-15), independent of the geometric -Z.
                constexpr float32 tolerance = 1.e-5f;
                const Row expected{width / 2, i * 3 + 1, 2, 37};
                EXPECT_EQ(sample.identity, expected);
                EXPECT_NEAR(sample.normalT[0], test == Tilted ? -2.f / std::sqrt(229.f) : 0.f, tolerance);
                EXPECT_NEAR(sample.normalT[1], 0.f, tolerance);
                EXPECT_NEAR(sample.normalT[2], test == Tilted ? -15.f / std::sqrt(229.f) : -1.f, tolerance);
                EXPECT_NEAR(sample.normalT[3], 0.05f, tolerance);
                EXPECT_NEAR(sample.positionHit[0], test == Tilted ? 0.002f : 0.f, tolerance);
                EXPECT_NEAR(sample.positionHit[1], (height * 0.5f - i * 3 - 1.5f) * 0.008f, tolerance);
                EXPECT_NEAR(sample.positionHit[2], 10.f, tolerance);
            }
        }
    }

    inline void ValidateSceneGIScreenRayNative(IRHIDevice& device, const std::filesystem::path& directory)
    {
        ASSERT_FALSE(directory.empty());
        DispatchSceneGIScreenRayNative(device, directory);
        device.WaitIdle();
        const auto validation = device.GetNativeValidationDiagnostics();
        ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
        EXPECT_EQ(validation.errorCount, 0u);
        EXPECT_EQ(validation.warningCount, 0u);
        EXPECT_EQ(validation.corruptionCount, 0u);
    }
} // namespace RVX::Test
