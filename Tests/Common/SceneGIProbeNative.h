#pragma once

#include "Core/MathTypes.h"
#include "RHI/RHI.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace RVX::Test::SceneGIProbe
{
    using Pixel = std::array<float32, 4>;
    using Image = std::vector<Pixel>;

    struct Schedule
    {
        uint32 phase, selfTrace;
    };

    inline Schedule ReferenceSchedule(uint32 tile, uint32 seed)
    {
        uint32 h = tile ^ ((seed / 64u) * 0x9e3779b9u);
        h = (h ^ (h >> 16)) * 0x7feb352du;
        h = (h ^ (h >> 15)) * 0x846ca68bu;
        h ^= h >> 16;
        const uint32 slot = (seed % 8) ^ ((seed / 8) % 8);
        return {(slot ^ h) % 4, (slot ^ (h / 256)) % 8};
    }

    // Test-only incident field between the production classifier and the two
    // production filters. No traversal or ray-generation code runs here.
    inline constexpr const char* SampleField = R"(
[numthreads(8,8,1)]
void CSSampleField(uint3 id : SV_DispatchThreadID)
{
    const uint2 p = id.xy;
    const uint2 extent = ExtentAndStep.xy;
    if (any(p >= extent)) return;
    if (ExtentAndStep.w == 16u)
    {
        // Four independent 64-frame windows in one 16x16 dispatch.
        const uint test = p.y / 4u;
        const uint2 size = test < 2u ? uint2(2560,1440) : uint2(15,11);
        const uint2 cell = test < 2u ? uint2(306,180) :
                           test == 2u ? uint2(1,1) : uint2(3,2);
        const uint start = test == 0u ? 0u : test == 1u ? 1024u : test == 2u ? 0xffffffc0u : 64u;
        const uint tick = start + p.x + 16u * (p.y % 4u);
        const uint2 schedule = RVXSceneGIProbeSchedule(cell, size, tick);
        const uint2 source = RVXSceneGIProbeAnchor(cell, schedule.x);
        const uint allowed = RVXSceneGIProbeAllowed(cell, size, source, tick);
        Output[p] = float4(allowed & 255u, allowed >> 8u, schedule.x, schedule.y);
        return;
    }
    const uint seed = ExtentAndStep.z;
    const uint2 tile = p >> 2u;
    const float4 plan = Irradiance.Load(int3(tile, 0));
    uint mask;
    uint2 anchor;
    bool valid = RVXDecodeSceneGIProbePlan(plan, tile, extent, seed, mask, anchor);

    // Corrupt a different field on each row. Poison the output if the
    // production decoder accepts it or leaks bits to a fallback writer.
    float4 bad = plan;
    switch (p.y % 6u)
    {
        case 0: bad.x += 0.5; break;
        case 1: bad.y = 256.0; break;
        case 2: bad.z = float((uint(plan.z) + 1u) & 3u); break;
        case 3: bad.w += 1.0; break;
        case 4: bad.xy = 255.0; break;
        default: bad.x = asfloat(0x7fc00000u); break;
    }
    uint rejectedMask;
    uint2 unused;
    const bool accepted = RVXDecodeSceneGIProbePlan(bad, tile, extent, seed, rejectedMask, unused);
    if (!valid || accepted || rejectedMask != 0u)
    {
        Output[p] = float4(0, 0, 0, -9);
        return;
    }
    const bool sharedSample = (mask & RVXSceneGIProbeBit(p)) != 0u;
    const uint2 q = sharedSample ? anchor : p;
    float4 sampleValue = float4(q.x + 1u, q.y + 1u, ((q.x ^ q.y) & 1u) ? 8 : 1,
                                sharedSample ? 0.5 : 1.0);
    if (seed >= 1024u)
    {
        if (all(p == uint2(1,1))) sampleValue.a = 0.5; // Isolated material, no valid neighbour.
        if (all(p == uint2(2,2))) sampleValue = 0.0;
        if (all(p == uint2(2,1))) sampleValue.a = 0.25; // Malformed private tag.
    }
    Output[p] = sampleValue;
}
)";

    struct Fixture
    {
        uint32 width, height, seed;
        Image response, normal;
        std::vector<float32> depth;
        std::vector<uint32> material;

        Fixture(uint32 w, uint32 h, uint32 s)
            : width(w), height(h), seed(s), response(w*h, Pixel{0.25f, 0.5f, 1, 1}),
              normal(w*h, Pixel{0.5f, 0.5f, 0, 0}), depth(w*h, 0.5f), material(w*h, 7)
        {
            if (s < 1024u) return;
            // Flat patches are tiny in world space. Across the cuts either
            // the integer identity differs, the depth jumps by 0.25, or
            // the normal rotates 45 degrees. One cut crosses the group halo.
            for (uint32 y = 0; y < h; ++y)
            for (uint32 x = 0; x < w; ++x)
            {
                const auto i = x + y*w;
                if (x >= 8) material[i] = 0x80000007u;
                if (x >= 11) normal[i][0] = 0.75f;
                if (y >= 7) depth[i] = 0.75f;
            }
            material[1+w] = 42;
            response[2+2*w][3] = 0;
        }

        bool SamePatch(uint32 a, uint32 b) const
        {
            return material[a] == material[b] && normal[a] == normal[b] && depth[a] == depth[b];
        }

        bool Supported(uint32 i) const
        {
            if (!response[i][3] || i % width == 0 || i % width == width-1 ||
                i < width || i >= width*(height-1)) return false;
            for (uint32 j : {i-1, i+1, i-width, i+width})
                if (!response[j][3] || !SamePatch(i, j)) return false;
            return true;
        }

        // Both fixtures have a 4 by 3 plan.
        void ReferencePlan(Image& plan, Image& incident) const
        {
            for (uint32 t = 0; t < 12; ++t)
            {
                const auto [phase, selfTrace] = ReferenceSchedule(t, seed);
                const uint32 left = 4*(t%4), top = 4*(t/4);
                const uint32 ax = left + 1 + phase%2, ay = top + 1 + phase/2;
                const uint32 anchor = ax + ay*width;
                const bool full = left+4 <= width && top+4 <= height;
                uint32 mask = 0;
                for (uint32 y = top; y < (std::min)(top+4, height); ++y)
                for (uint32 x = left; x < (std::min)(left+4, width); ++x)
                {
                    const uint32 i = x + y*width, lane = x-left + 4*(y-top);
                    const bool borrow = full && i != anchor && lane%8 != selfTrace &&
                        Supported(i) && Supported(anchor) && SamePatch(i, anchor);
                    if (borrow) mask |= 1u << lane;
                    const uint32 u = borrow ? ax : x, v = borrow ? ay : y;
                    incident[i] = {float32(u+1), float32(v+1), (u+v)%2 ? 8.f : 1.f, borrow ? 0.5f : 1.f};
                }
                plan[t] = {float32(mask%256), float32(mask/256), float32(phase), float32(1024 + seed%1024)};
            }
            if (seed >= 1024u)
            {
                incident[1+width][3] = 0.5f;
                incident[2+2*width] = {};
                incident[2+width][3] = 0.25f;
            }
        }

        // Within each constant patch the bilateral kernel reduces to a
        // separable Gaussian. Across depth cuts the weight is below 4e-15.
        Image Filter(const Image& input, int32 step) const
        {
            constexpr double kernel[] = {0.3678794411714423, 0.7788007830714049, 1,
                                         0.7788007830714049, 0.3678794411714423};
            Image output = input;
            for (uint32 i = 0; i < input.size(); ++i)
            {
                const float32 tag = input[i][3];
                if (tag <= 0) continue;
                if (tag == 0.25f)
                {
                    output[i] = {0, 0, 0, -1};
                    continue;
                }
                std::array<double, 3> sum{};
                double total = 0;
                for (int32 dy = -2; dy <= 2; ++dy)
                for (int32 dx = -2; dx <= 2; ++dx)
                {
                    const int32 x = int32(i%width) + dx*step, y = int32(i/width) + dy*step;
                    if (x < 0 || y < 0 || x >= int32(width) || y >= int32(height)) continue;
                    const uint32 j = uint32(x) + uint32(y)*width;
                    if (input[j][3] != 1 || !SamePatch(i, j)) continue;
                    const double weight = kernel[dx+2]*kernel[dy+2];
                    total += weight;
                    for (uint32 c = 0; c < 3; ++c) sum[c] += input[j][c]*weight;
                }
                if (total > 0)
                    for (uint32 c = 0; c < 3; ++c) output[i][c] = float32(sum[c]/total);
                output[i][3] = 1;
            }
            return output;
        }
    };

    struct Parameters
    {
        Pixel projection{-1, 0, 0, -1}; // LinearDepth(p) == Depth[p]
        std::array<uint32, 4> extent{};
        std::array<float32, 16> inverseVP{0.01f,0,0,0, 0,0.01f,0,0, 0,0,1,0, 0,0,0,1};
        Pixel eye{0, 0, 10.5f, 1};
        std::array<uint32, 36> padding{};
    };
    static_assert(sizeof(Parameters) == 256 && offsetof(Parameters, inverseVP) == 32 &&
                  offsetof(Parameters, eye) == 96);

    struct Programs
    {
        RHIDescriptorSetLayoutRef bindings;
        RHIPipelineLayoutRef layout;
        std::array<RHIShaderRef, 2> shaders;
        std::array<RHIPipelineRef, 2> pipelines;

        void Initialize(IRHIDevice& device, const std::filesystem::path& directory)
        {
            const auto path = directory / "RayTracing" / "DiffuseGISpatial.hlsl";
            const auto name = path.string();
            std::ifstream file(path);
            ASSERT_TRUE(file.is_open()) << name;
            const std::string production{std::istreambuf_iterator<char>(file), {}};
            const std::string sampled = production + SampleField;
            auto compiler = CreateShaderCompiler();
            ASSERT_TRUE(compiler);
            RHIDescriptorSetLayoutDesc desc;
            for (uint32 i = 0; i < 6; ++i)
                desc.AddBinding(i, i == 3 ? RHIBindingType::StorageTexture :
                    i == 4 ? RHIBindingType::UniformBuffer : RHIBindingType::SampledTexture,
                    RHIShaderStage::Compute);
            bindings = device.CreateDescriptorSetLayout(desc);
            ASSERT_TRUE(bindings);
            RHIPipelineLayoutDesc pipelineLayout;
            pipelineLayout.setLayouts = {bindings.Get()};
            layout = device.CreatePipelineLayout(pipelineLayout);
            ASSERT_TRUE(layout);
            for (uint32 i = 0; i < pipelines.size(); ++i)
            {
                ShaderCompileOptions options;
                options.stage = RHIShaderStage::Compute;
                options.sourcePath = name.c_str();
                options.sourceCode = i ? sampled.c_str() : production.c_str();
                options.entryPoint = i ? "CSSampleField" : "CSMain";
                options.targetProfile = "cs_6_0";
                options.targetBackend = device.GetBackendType();
                const auto result = compiler->Compile(options);
                ASSERT_TRUE(result.success) << result.errorMessage;
                RHIShaderDesc shader;
                shader.stage = options.stage;
                shader.bytecode = result.bytecode.data();
                shader.bytecodeSize = result.bytecode.size();
                shader.entryPoint = options.entryPoint;
                shaders[i] = device.CreateShader(shader);
                ASSERT_TRUE(shaders[i]);
                RHIComputePipelineDesc pipeline;
                pipeline.pipelineLayout = layout.Get();
                pipeline.computeShader = shaders[i].Get();
                pipelines[i] = device.CreateComputePipeline(pipeline);
                ASSERT_TRUE(pipelines[i]);
            }
        }
    };

    inline void CheckSchedule(const Image& observed)
    {
        // Seed low bits become high direction bits after reversebits. With
        // the old schedule an anchor saw only two of the eight octants, and
        // each periodic self-trace class saw just one.
        struct Window { uint32 width, height, x, y, first; };
        constexpr Window windows[] = {
            {2560, 1440, 306, 180, 0}, {2560, 1440, 306, 180, 1024},
            {15, 11, 1, 1, 0xffffffc0u}, {15, 11, 3, 2, 64}
        };
        ASSERT_EQ(observed.size(), 64*std::size(windows));
        for (uint32 test = 0; test < std::size(windows); ++test)
        {
            SCOPED_TRACE(test);
            const auto [w, h, x, y, start] = windows[test];
            const uint32 tile = x + ((w+3)/4)*y;
            const bool full = (x+1)*4 <= w && (y+1)*4 <= h;
            std::array<uint32, 4> phaseBits{}, oldPhaseBits{};
            std::array<uint32, 8> selfBits{}, oldSelfBits{};
            for (uint32 block = 0; block < 64; block += 8)
            {
                std::array<uint32, 4> phases{};
                std::array<uint32, 8> slots{};
                for (uint32 k = 0; k < 8; ++k)
                {
                    const uint32 seed = start + block + k;
                    const auto [phase, selfTrace] = ReferenceSchedule(tile, seed);
                    const uint32 anchor = 5 + phase%2 + 4*(phase/2);
                    uint32 mask = 0;
                    if (full)
                        for (uint32 lane = 0; lane < 16; ++lane)
                            if (lane != anchor && lane%8 != selfTrace) mask |= 1u << lane;
                    const Pixel expected{float32(mask%256), float32(mask/256), float32(phase), float32(selfTrace)};
                    const auto& sample = observed[test*64 + block + k];
                    ASSERT_EQ(sample, expected) << "Seed " << seed;
                    ++phases[uint32(sample[2])];
                    ++slots[uint32(sample[3])];
                    phaseBits[uint32(sample[2])] |= 1u << k;
                    selfBits[uint32(sample[3])] |= 1u << k;
                    oldPhaseBits[(seed ^ ReferenceSchedule(tile, 0).phase) % 4] |= 1u << k;
                    oldSelfBits[seed%8] |= 1u << k;
                }
                for (auto count : phases) ASSERT_EQ(count, 2u) << "Block " << block;
                for (auto count : slots) ASSERT_EQ(count, 1u) << "Block " << block;
            }
            for (auto bits : oldPhaseBits) ASSERT_EQ(std::popcount(bits), 2);
            for (auto bits : oldSelfBits) ASSERT_EQ(std::popcount(bits), 1);
            for (auto bits : phaseBits) ASSERT_EQ(bits, 255u);
            for (auto bits : selfBits) ASSERT_EQ(bits, 255u);
            const auto prefix = "ScheduleSeed" + std::to_string(start);
            ::testing::Test::RecordProperty(prefix + "PhaseStrata", std::popcount(phaseBits[0]));
            ::testing::Test::RecordProperty(prefix + "SelfStrata", std::popcount(selfBits[0]));
        }
    }

    // A nonzero repeat count runs only the production classifier on the
    // plane sweep. All repeats use the same SRVs, constants and pipeline.
    inline void Dispatch(IRHIDevice& device, const Programs& programs, const Fixture& fixture,
                         std::vector<Image>& images, uint32 planRepeats = 0)
    {
        constexpr uint32 pitch = 256;
        const uint32 w = fixture.width, h = fixture.height;
        ASSERT_LE(w*sizeof(Pixel), pitch);
        auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
        auto fence = device.CreateFence(0);
        ASSERT_TRUE(commands && fence);
        commands->Begin();
        struct Source
        {
            RHIFormat format;
            const void* data;
            size_t stride;
            RHITextureRef texture;
            RHITextureViewRef srv;
            RHIBufferRef upload;
        };
        Source sources[] = {
            {RHIFormat::RGBA32_FLOAT, fixture.response.data(), sizeof(Pixel), {}, {}, {}},
            {RHIFormat::R32_FLOAT, fixture.depth.data(), sizeof(float32), {}, {}, {}},
            {RHIFormat::RGBA32_FLOAT, fixture.normal.data(), sizeof(Pixel), {}, {}, {}},
            {RHIFormat::R32_UINT, fixture.material.data(), sizeof(uint32), {}, {}, {}}
        };
        using PackedNormal = std::array<uint8, 4>;
        using PackedResponse = std::array<uint16, 4>;
        std::vector<PackedNormal> normals;
        std::vector<PackedResponse> responses;
        if (planRepeats)
        {
            normals.assign(w*h, PackedNormal{128, 128, 0, 255});
            responses.assign(w*h, PackedResponse{0x3400, 0x3800, 0x3c00, 0x3c00});
            sources[0] = {RHIFormat::RGBA16_FLOAT, responses.data(), sizeof(PackedResponse), {}, {}, {}};
            sources[1].format = RHIFormat::D32_FLOAT;
            sources[2] = {RHIFormat::RGBA8_UNORM, normals.data(), sizeof(PackedNormal), {}, {}, {}};
        }
        for (auto& src : sources)
        {
            auto usage = RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst;
            if (src.format == RHIFormat::D32_FLOAT) usage = usage | RHITextureUsage::DepthStencil;
            src.texture = device.CreateTexture(RHITextureDesc::Texture2D(w, h, src.format, usage));
            ASSERT_TRUE(src.texture);
            RHITextureViewDesc view;
            view.format = src.format;
            view.type = RHITextureViewType::ShaderResource;
            if (src.format == RHIFormat::D32_FLOAT) view.subresourceRange.aspect = RHITextureAspect::Depth;
            src.srv = device.CreateTextureView(src.texture.Get(), view);
            ASSERT_TRUE(src.srv);
            RHIBufferDesc desc;
            desc.size = pitch*h;
            desc.usage = RHIBufferUsage::CopySrc;
            desc.memoryType = RHIMemoryType::Upload;
            src.upload = device.CreateBuffer(desc);
            ASSERT_TRUE(src.upload);
            auto* bytes = static_cast<uint8*>(src.upload->Map());
            ASSERT_TRUE(bytes);
            for (uint32 y = 0; y < h; ++y)
                std::memcpy(bytes + y*pitch, static_cast<const uint8*>(src.data) + y*w*src.stride, w*src.stride);
            ASSERT_TRUE(src.upload->CommitMappedWrite());
            RHIBufferTextureCopyDesc copy;
            copy.bufferRowPitch = pitch;
            copy.textureRegion = {0, 0, w, h};
            commands->TextureBarrier(src.texture.Get(), RHIResourceState::Undefined, RHIResourceState::CopyDest);
            commands->CopyBufferToTexture(src.upload.Get(), src.texture.Get(), copy);
            commands->TextureBarrier(src.texture.Get(), RHIResourceState::CopyDest, RHIResourceState::ShaderResource);
        }

        struct Pass
        {
            RHITextureRef texture;
            RHITextureViewRef uav, srv;
            RHIBufferRef constants, readback;
            RHIDescriptorSetRef set;
        };
        // Reuse the test entry point and descriptors for a single extra
        // dispatch of the production scheduling helpers on the first run.
        std::vector<Pass> passes(planRepeats ? planRepeats : fixture.seed == 0 ? 5u : 4u);
        images.resize(passes.size());
        for (uint32 i = 0; i < passes.size(); ++i)
        {
            auto& pass = passes[i];
            const bool plan = planRepeats || i == 0;
            const bool schedule = !planRepeats && i == 4;
            const uint32 width = plan ? (w+3)/4 : schedule ? 16 : w;
            const uint32 height = plan ? (h+3)/4 : schedule ? 16 : h;
            images[i].resize(width*height);
            pass.texture = device.CreateTexture(RHITextureDesc::Texture2D(width, height,
                RHIFormat::RGBA16_FLOAT, RHITextureUsage::UnorderedAccess |
                RHITextureUsage::ShaderResource | RHITextureUsage::CopySrc));
            ASSERT_TRUE(pass.texture);
            RHITextureViewDesc view;
            view.format = RHIFormat::RGBA16_FLOAT;
            view.type = RHITextureViewType::UnorderedAccess;
            pass.uav = device.CreateTextureView(pass.texture.Get(), view);
            view.type = RHITextureViewType::ShaderResource;
            pass.srv = device.CreateTextureView(pass.texture.Get(), view);
            ASSERT_TRUE(pass.uav && pass.srv);
            Parameters params;
            params.extent = {w, h, fixture.seed, 4u};
            if (planRepeats) params.inverseVP[0] = params.inverseVP[5] = 1.e-7f;
            else if (schedule) params.extent = {width, height, 0, 16};
            else if (i >= 2) params.extent = {w, h, i-1, 8u};
            if (planRepeats && i > 0)
                pass.constants = passes[0].constants;
            else
            {
                RHIBufferDesc desc;
                desc.size = sizeof(params);
                desc.usage = RHIBufferUsage::Constant;
                desc.memoryType = RHIMemoryType::Upload;
                pass.constants = device.CreateBuffer(desc);
                ASSERT_TRUE(pass.constants);
                auto* mapped = pass.constants->Map();
                ASSERT_TRUE(mapped);
                std::memcpy(mapped, &params, sizeof(params));
                ASSERT_TRUE(pass.constants->CommitMappedWrite());
            }
            RHIDescriptorSetDesc set;
            set.SetLayout(programs.bindings.Get())
                .BindTexture(0, plan ? sources[0].srv.Get() : passes[i-1].srv.Get())
                .BindTexture(1, sources[1].srv.Get()).BindTexture(2, sources[2].srv.Get())
                .BindTexture(3, pass.uav.Get()).BindBuffer(4, pass.constants.Get(), 0, sizeof(params))
                .BindTexture(5, sources[3].srv.Get());
            pass.set = device.CreateDescriptorSet(set);
            ASSERT_TRUE(pass.set && pass.set->IsReadyForBinding(programs.bindings.Get()));
            commands->TextureBarrier(pass.texture.Get(), RHIResourceState::Undefined, RHIResourceState::UnorderedAccess);
            commands->SetPipeline(programs.pipelines[!plan && (i == 1 || schedule) ? 1 : 0].Get());
            commands->SetDescriptorSet(0, pass.set.Get());
            commands->Dispatch((params.extent[0]+7)/8, (params.extent[1]+7)/8, 1);

            RHIBufferDesc read;
            read.size = pitch*height;
            read.memoryType = RHIMemoryType::Readback;
            read.usage = RHIBufferUsage::CopyDst;
            pass.readback = device.CreateBuffer(read);
            ASSERT_TRUE(pass.readback);
            RHIBufferTextureCopyDesc copy;
            copy.bufferRowPitch = pitch;
            copy.textureRegion = {0, 0, width, height};
            commands->TextureBarrier(pass.texture.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
            commands->CopyTextureToBuffer(pass.texture.Get(), pass.readback.Get(), copy);
            commands->TextureBarrier(pass.texture.Get(), RHIResourceState::CopySource, RHIResourceState::ShaderResource);
        }
        commands->End();
        const auto submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
        ASSERT_NE(submitted, 0u);
        device.WaitForFence(fence.Get(), submitted);
        ASSERT_GE(fence->GetCompletedValue(), submitted);
        ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);

        for (uint32 i = 0; i < passes.size(); ++i)
        {
            const uint32 width = passes[i].texture->GetWidth();
            const auto* bytes = static_cast<const uint8*>(passes[i].readback->Map());
            ASSERT_TRUE(bytes);
            auto& observed = images[i];
            for (uint32 j = 0; j < observed.size(); ++j)
            {
                uint32 halves[2];
                std::memcpy(halves, bytes + j/width*pitch + j%width*sizeof(halves), sizeof(halves));
                const auto rg = glm::unpackHalf2x16(halves[0]);
                const auto ba = glm::unpackHalf2x16(halves[1]);
                observed[j] = {rg.x, rg.y, ba.x, ba.y};
            }
            passes[i].readback->Unmap();
        }
    }

    inline void CheckPlaneThreshold(IRHIDevice& device, const Programs& programs)
    {
        // The plane is ten world units from the eye. Oct bytes (128,128)
        // decode to normalize(1,1,253). Moving one receiver away from the
        // eye keeps the minimum distance at ten, so the limiting plane
        // residual is 0.006. The tiny in-plane offsets contribute < 1 D32 ULP.
        constexpr int32 offsets[] = {
            -4096, -1024, -128, -16, -4, -3, -2, -1, 0, 1, 2, 3, 4, 16, 128, 1024, 4096
        };
        constexpr uint32 repeats = 8;
        constexpr uint32 rows = uint32(std::size(offsets)) + 2;
        constexpr uint32 columns = 4;
        const auto boundary = float32(0.5 - 0.006 * std::sqrt(1.0 + 2.0/(253.0*253.0)));
        const auto centerBits = std::bit_cast<int32>(boundary);
        Fixture fixture{4*columns, 4*rows, 900};
        std::array<uint32, std::size(offsets)> lanes{};
        for (uint32 i = 0; i < lanes.size(); ++i)
        {
            // One interior cell per row. Either top corner is distinct
            // from its anchor, and at least one is eligible for sharing.
            const uint32 tile = 1 + (i+1)*columns;
            lanes[i] = ReferenceSchedule(tile, fixture.seed).selfTrace == 0 ? 3u : 0u;
            const auto pixel = 4 + lanes[i] + 4*(i+1)*fixture.width;
            fixture.depth[pixel] = std::bit_cast<float32>(centerBits + offsets[i]);
        }
        std::vector<Image> plans;
        ASSERT_NO_FATAL_FAILURE(Dispatch(device, programs, fixture, plans, repeats));
        ASSERT_EQ(plans.size(), repeats);
        ASSERT_EQ(plans[0].size(), columns*rows);
        for (uint32 tile = 0; tile < plans[0].size(); ++tile)
        {
            SCOPED_TRACE(tile);
            const auto& value = plans[0][tile];
            ASSERT_EQ(value[2], float32(ReferenceSchedule(tile, fixture.seed).phase));
            ASSERT_EQ(value[3], float32(1024+fixture.seed));
            for (uint32 c = 0; c < 2; ++c)
            {
                ASSERT_GE(value[c], 0.f);
                ASSERT_LE(value[c], 255.f);
                ASSERT_EQ(value[c], std::floor(value[c]));
            }
            for (uint32 repeat = 1; repeat < repeats; ++repeat)
                ASSERT_EQ(plans[repeat][tile], value) << "Dispatch " << repeat;
        }
        std::string decisions;
        for (uint32 i = 0; i < lanes.size(); ++i)
        {
            const auto& plan = plans[0][1 + (i+1)*columns];
            const bool shared = (uint32(plan[0]) & (1u << lanes[i])) != 0;
            decisions += shared ? '1' : '0';
            // Record the transition without prescribing a backend-specific
            // rounding result. Only the widely separated controls are fixed.
            if (std::abs(offsets[i]) >= 1024)
                EXPECT_EQ(shared, offsets[i] > 0) << "D32 ULP offset " << offsets[i];
        }
        ::testing::Test::RecordProperty("PlaneSweepCenterBits", std::to_string(centerBits));
        ::testing::Test::RecordProperty("PlaneSweepSharedBits", decisions);
        ::testing::Test::RecordProperty("PlaneSweepDispatches", std::to_string(repeats));
    }

    inline void Run(IRHIDevice& device, const Programs& programs, const Fixture& fixture)
    {
        SCOPED_TRACE(fixture.seed);
        const uint32 w = fixture.width, h = fixture.height;
        ASSERT_EQ((w+3)/4, 4u);
        ASSERT_EQ((h+3)/4, 3u);
        std::vector<Image> images;
        ASSERT_NO_FATAL_FAILURE(Dispatch(device, programs, fixture, images));
        std::array<Image, 4> expected;
        expected[0].resize(12);
        expected[1].resize(w*h);
        fixture.ReferencePlan(expected[0], expected[1]);
        expected[2] = fixture.Filter(expected[1], 1);
        expected[3] = fixture.Filter(expected[2], 2);
        const auto prefix = "Seed" + std::to_string(fixture.seed);
        for (uint32 i = 0; i < images.size(); ++i)
        {
            SCOPED_TRACE(i);
            const auto& observed = images[i];
            if (i == 4)
            {
                ASSERT_NO_FATAL_FAILURE(CheckSchedule(observed));
                continue;
            }
            const uint32 width = i ? w : 4;
            ASSERT_EQ(observed.size(), expected[i].size());
            uint32 sharedCount = 0;
            float32 maxError = 0;
            for (uint32 j = 0; j < observed.size(); ++j)
            {
                if (i == 0)
                {
                    ASSERT_EQ(observed[j], expected[i][j]) << "Plan tile " << j;
                    const auto mask = uint32(observed[j][0]) + 256u*uint32(observed[j][1]);
                    sharedCount += uint32(std::popcount(mask));
                    continue;
                }
                for (uint32 c = 0; c < 4; ++c)
                {
                    const auto ref = expected[i][j][c];
                    // Exact packed fields, incident samples and tags. Allow
                    // one binary16 rounding unit for each spatial store.
                    const auto tolerance = i == 1 || c == 3 ? 0.f : ref*0.00101f*float32(i-1);
                    const auto error = std::abs(observed[j][c]-ref);
                    ASSERT_LE(error, tolerance) << "Pixel " << j%width << "," << j/width
                        << " channel " << c << " observed " << observed[j][c] << " expected " << ref;
                    maxError = (std::max)(maxError, error);
                }
            }
            if (i == 0)
            {
                ::testing::Test::RecordProperty(prefix + "Shared", std::to_string(sharedCount));
                ::testing::Test::RecordProperty(prefix + "Pixels", std::to_string(w*h));
                if (fixture.seed < 1024u) EXPECT_GT(sharedCount, w*h/2);
            }
            if (i >= 2)
                ::testing::Test::RecordProperty(prefix + "Step" + std::to_string(i-1) + "MaxAbsError",
                    std::to_string(maxError));
        }
    }
} // namespace RVX::Test::SceneGIProbe

namespace RVX::Test
{
    inline void ValidateSceneGIProbeNative(IRHIDevice& device, const std::filesystem::path& shaderDirectory)
    {
        ::testing::Test::RecordProperty("Adapter", device.GetCapabilities().adapterName);
        ::testing::Test::RecordProperty("Driver", device.GetCapabilities().driverVersion);
        SceneGIProbe::Programs programs;
        ASSERT_NO_FATAL_FAILURE(programs.Initialize(device, shaderDirectory));
        for (uint32 seed = 0; seed < 8; ++seed)
        {
            ASSERT_NO_FATAL_FAILURE(SceneGIProbe::Run(device, programs, {16, 12, seed}));
        }
        ASSERT_NO_FATAL_FAILURE(SceneGIProbe::Run(device, programs, {16, 12, 1024}));
        ASSERT_NO_FATAL_FAILURE(SceneGIProbe::Run(device, programs, {15, 11, 2047}));
        ASSERT_NO_FATAL_FAILURE(SceneGIProbe::CheckPlaneThreshold(device, programs));
    }
} // namespace RVX::Test
