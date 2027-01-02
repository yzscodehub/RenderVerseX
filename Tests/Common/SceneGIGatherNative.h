#pragma once

#include "SceneGIFallbackNative.h"
#include "RHI/RHI.h"
#include "Render/Material/MaterialGPUData.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace RVX::Test::SceneGIGather
{
    constexpr uint32 Width = 27, Height = 27, TilesX = 4, TilesY = 4, Pitch = 256;
    constexpr uint32 AtlasHeight = Height + (4 * TilesX * TilesY + Width - 1) / Width;
    using Half4 = std::array<uint16, 4>;
    using Row = std::array<uint32, 4>;
    using Plan = std::array<Row, TilesX * TilesY>;
    using Counters = std::array<uint32, 48>;
    using Image = std::array<Half4, Width * Height>;

    struct Parameters
    {
        std::array<float32, 16> inverseVP{};
        std::array<float32, 4> eye{};
        Row extent{Width, Height, 4, 17};
        std::array<float32, 4> jitter{};
        std::array<float32, 16> previousVP{};
        Row flags{};
        std::array<uint32, 16> padding{};
    };
    static_assert(sizeof(Parameters) == 256 && offsetof(Parameters, eye) == 64 &&
        offsetof(Parameters, extent) == 80 && offsetof(Parameters, jitter) == 96 &&
        offsetof(Parameters, previousVP) == 112 && offsetof(Parameters, flags) == 176);

    // A and B are distinct opaque planes. Every other populated tile falls
    // back: both checkerboards have only singleton four-connected regions.
    //    A        mask       sky        edge with one hole
    //    motion   bad index  B          edge
    //    depth    stale row  material   edge
    //    edge     edge       edge       corner
    struct Fixture
    {
        Parameters params;
        std::array<MaterialGPUConstants, 5> materials{};
        Image response{}, expected{};
        std::array<float32, Width * Height> depth{};
        std::array<std::array<uint8, 4>, Width * Height> normal{};
        std::array<uint32, Width * Height> material{}, velocity{};
        std::array<Half4, Width * AtlasHeight> atlas{};
        Plan expectedPlan{};

        explicit Fixture(bool reverse)
        {
            // Inverse of clip=(x/s,y/s,a*z+b,z) in column-major storage.
            // The wall at z=10 is at depth .75 or .25, facing the origin.
            const float32 s = 0.00675f, a = reverse ? -.25f : 1.25f, b = reverse ? 5.f : -5.f;
            params.inverseVP = {s,0,0,0, 0,s,0,0, 0,0,0,1/b, 0,0,1,-a/b};
            for (uint32 i = 1; i < materials.size(); ++i) materials[i].materialTableIndex = i;
            materials[2].alphaMode = uint32(MaterialGPUAlphaMode::Mask);
            materials[2].blendMode = uint32(MaterialGPUBlendMode::Masked);
            materials[4].materialTableIndex = 3; // Resident row, wrong identity.
            normal.fill({255, 255, 128, 0});
            // Unwritten fallback pixels, inactive probes and terminal padding
            // hold a bright, apparently valid sample that must never leak.
            atlas.fill(reverse ? Half4{0x5400, 0x5000, 0x4c00, 0x3c00} :
                                 Half4{0x4800, 0x4c00, 0x5000, 0x3c00});
            constexpr Half4 planeA{0x3000, 0x3400, 0x3800, 0x3c00};
            constexpr Half4 planeB{0x3c00, 0x3800, 0x3400, 0x3c00};
            for (uint32 k = 0; k < 4; ++k)
            {
                // Tile 6 occupies offsets 24..27, straddling the atlas row.
                auto& first = atlas[Width * Height + k];
                auto& second = atlas[Width * Height + 24 + k];
                first = planeA;
                second = planeB;
                first[3] = 0x7bff; // Environment miss
                second[3] = 0x4000; // First hit at two metres
            }
            for (auto& tile : expectedPlan) tile[3] = 0xffffffffu;
            for (uint32 y = 0; y < Height; ++y)
            for (uint32 x = 0; x < Width; ++x)
            {
                const auto i = x + Width * y, tile = x / 8 + TilesX * (y / 8);
                if (tile == 2 || (x == 26 && y == 4))
                {
                    depth[i] = reverse ? 0.f : 1.f;
                    continue;
                }
                response[i] = {0x3800, 0x3800, 0x3800, 0x3c00};
                depth[i] = reverse ? .25f : .75f;
                material[i] = 1;
                if (tile == 1) material[i] = 2;
                if (tile == 4) velocity[i] = 0x3800; // RG16F (0.5,0)
                if (tile == 5) material[i] = 5;
                if (tile == 6) material[i] = 3;
                if (tile == 8 && ((x + y) & 1u)) depth[i] = .5f;
                if (tile == 9) material[i] = 4;
                if (tile == 10 && ((x + y) & 1u)) material[i] = 3;
                auto& entry = expectedPlan[tile];
                entry[2] += 1u << 13; // R
                if (tile == 0 || tile == 6)
                {
                    entry[2] += 1u << 6; // G
                    entry[3] = material[i];
                    expected[i] = tile == 0 ? planeA : planeB;
                }
                else
                {
                    const auto lane = x % 8 + 8 * (y % 8);
                    entry[lane / 32] |= 1u << (lane % 32);
                    // Unique, exactly representable fallback values.
                    expected[i] = atlas[i] = {uint16(0x3400 + i), uint16(0x3000 + x),
                                              uint16(0x3800 + y), 0x3c00};
                }
            }
        }
    };

    struct Program
    {
        RHIShaderRef shader;
        RHIDescriptorSetLayoutRef bindings;
        RHIPipelineLayoutRef layout;
        RHIPipelineRef pipeline;

        void Initialize(IRHIDevice& device, const std::filesystem::path& directory, bool plan, bool adaptive = false)
        {
            const auto path = directory / "RayTracing" /
                (adaptive ? "SceneGIAdaptivePlan8.hlsl" : plan ? "SceneGIProbePlan8.hlsl" : "SceneGIProbeGather8.hlsl");
            std::ifstream file(path);
            ASSERT_TRUE(file.is_open()) << path;
            const std::string source{std::istreambuf_iterator<char>(file), {}};
            RHIDescriptorSetLayoutDesc set;
            constexpr auto stage = RHIShaderStage::Compute;
            for (uint32 i = 0; i < 6; ++i)
                set.AddBinding(i, plan && i == 5 ? RHIBindingType::ShaderResourceBuffer :
                    RHIBindingType::SampledTexture, stage);
            set.AddBinding(6, RHIBindingType::UniformBuffer, stage);
            set.AddBinding(7, RHIBindingType::StorageTexture, stage);
            set.AddBinding(8, RHIBindingType::StorageBuffer, stage);
            if (adaptive)
            {
                set.AddBinding(9, RHIBindingType::SampledTexture, stage);
                set.AddBinding(10, RHIBindingType::StorageTexture, stage);
            }
            Compile(device, path.string(), source, set);
        }

        void Compile(IRHIDevice& device, const std::string& name, const std::string& source,
                     const RHIDescriptorSetLayoutDesc& set)
        {
            auto compiler = CreateShaderCompiler();
            ASSERT_TRUE(compiler);
            ShaderCompileOptions options;
            options.stage = RHIShaderStage::Compute;
            options.targetBackend = device.GetBackendType();
            options.targetProfile = "cs_6_0";
            options.sourcePath = name.c_str();
            options.sourceCode = source.c_str();
            options.entryPoint = "CSMain";
            const auto compiled = compiler->Compile(options);
            ASSERT_TRUE(compiled.success) << name << " " << compiled.errorMessage;
            RHIShaderDesc desc;
            desc.stage = options.stage;
            desc.entryPoint = options.entryPoint;
            desc.bytecode = compiled.bytecode.data();
            desc.bytecodeSize = compiled.bytecode.size();
            shader = device.CreateShader(desc);
            ASSERT_TRUE(shader);
            bindings = device.CreateDescriptorSetLayout(set);
            ASSERT_TRUE(bindings);
            RHIPipelineLayoutDesc layoutDesc;
            layoutDesc.setLayouts = {bindings.Get()};
            layout = device.CreatePipelineLayout(layoutDesc);
            ASSERT_TRUE(layout);
            RHIComputePipelineDesc pipe;
            pipe.pipelineLayout = layout.Get();
            pipe.computeShader = shader.Get();
            pipeline = device.CreateComputePipeline(pipe);
            ASSERT_TRUE(pipeline);
        }
    };
    struct Texture
    {
        RHITextureRef image;
        RHITextureViewRef srv, uav;
        RHIBufferRef upload;

        void Create(IRHIDevice& device, RHICommandContext& commands, RHIFormat format,
                    uint32 width, uint32 height, const void* source = nullptr, uint32 stride = 0)
        {
            auto usage = RHITextureUsage::ShaderResource | (source ? RHITextureUsage::CopyDst :
                RHITextureUsage::UnorderedAccess | RHITextureUsage::CopySrc);
            if (format == RHIFormat::D32_FLOAT) usage = usage | RHITextureUsage::DepthStencil;
            image = device.CreateTexture(RHITextureDesc::Texture2D(width, height, format, usage));
            ASSERT_TRUE(image);
            RHITextureViewDesc view;
            view.format = format;
            view.type = RHITextureViewType::ShaderResource;
            if (format == RHIFormat::D32_FLOAT) view.subresourceRange.aspect = RHITextureAspect::Depth;
            srv = device.CreateTextureView(image.Get(), view);
            ASSERT_TRUE(srv);
            if (!source)
            {
                view.type = RHITextureViewType::UnorderedAccess;
                uav = device.CreateTextureView(image.Get(), view);
                ASSERT_TRUE(uav);
                commands.TextureBarrier(image.Get(), RHIResourceState::Undefined, RHIResourceState::UnorderedAccess);
                return;
            }
            const auto bytes = width * stride;
            ASSERT_GT(bytes, 0u);
            ASSERT_LE(bytes, Pitch);
            RHIBufferDesc desc;
            desc.size = Pitch * height;
            desc.memoryType = RHIMemoryType::Upload;
            desc.usage = RHIBufferUsage::CopySrc;
            upload = device.CreateBuffer(desc);
            ASSERT_TRUE(upload);
            auto* dst = static_cast<uint8*>(upload->Map());
            ASSERT_TRUE(dst);
            for (uint32 y = 0; y < height; ++y)
                std::memcpy(dst + y * Pitch, static_cast<const uint8*>(source) + y * bytes, bytes);
            ASSERT_TRUE(upload->CommitMappedWrite());
            RHIBufferTextureCopyDesc copy;
            copy.bufferRowPitch = Pitch;
            copy.textureRegion = {0, 0, width, height};
            commands.TextureBarrier(image.Get(), RHIResourceState::Undefined, RHIResourceState::CopyDest);
            commands.CopyBufferToTexture(upload.Get(), image.Get(), copy);
            commands.TextureBarrier(image.Get(), RHIResourceState::CopyDest, RHIResourceState::ShaderResource);
        }
    };

    struct Result
    {
        Counters planned{}, resolved{};
        Plan plan{};
        Image image{};
    };

    constexpr uint32 GuideWidth = (Width + 1) / 2, GuideHeight = (Height + 1) / 2;
    using Guide = std::array<Row, GuideWidth * GuideHeight>;
    using AdaptiveCounters = std::array<uint32, 80 + 8 * TilesX * TilesY>;
    struct AdaptiveFrame
    {
        Guide previous{}, current{};
        Plan extra{};
        AdaptiveCounters counters{};
        bool capture = true;
    };

    inline void Dispatch(IRHIDevice& device, const Program& plan, const Program& gather,
                         const Fixture& fixture, Result& result, const Plan* damaged = nullptr,
                         AdaptiveFrame* adaptive = nullptr)
    {
        auto commands = device.CreateCommandContext(RHICommandQueueType::Graphics);
        auto fence = device.CreateFence(0);
        ASSERT_TRUE(commands && fence);
        commands->Begin();
        Texture response, depth, normal, material, velocity, atlas, tiles, resolved, overridePlan;
        ASSERT_NO_FATAL_FAILURE(response.Create(device, *commands, RHIFormat::RGBA16_FLOAT,
            Width, Height, fixture.response.data(), sizeof(Half4)));
        ASSERT_NO_FATAL_FAILURE(depth.Create(device, *commands, RHIFormat::D32_FLOAT,
            Width, Height, fixture.depth.data(), 4));
        ASSERT_NO_FATAL_FAILURE(normal.Create(device, *commands, RHIFormat::RGBA8_UNORM,
            Width, Height, fixture.normal.data(), 4));
        ASSERT_NO_FATAL_FAILURE(material.Create(device, *commands, RHIFormat::R32_UINT,
            Width, Height, fixture.material.data(), 4));
        ASSERT_NO_FATAL_FAILURE(velocity.Create(device, *commands, RHIFormat::RG16_FLOAT,
            Width, Height, fixture.velocity.data(), 4));
        ASSERT_NO_FATAL_FAILURE(atlas.Create(device, *commands, RHIFormat::RGBA16_FLOAT,
            Width, AtlasHeight, fixture.atlas.data(), sizeof(Half4)));
        Texture previous, current;
        if (adaptive)
        {
            ASSERT_NO_FATAL_FAILURE(previous.Create(device, *commands, RHIFormat::RGBA32_UINT,
                GuideWidth, GuideHeight, adaptive->previous.data(), sizeof(Row)));
            ASSERT_NO_FATAL_FAILURE(current.Create(device, *commands, RHIFormat::RGBA32_UINT, GuideWidth, GuideHeight));
        }
        ASSERT_NO_FATAL_FAILURE(tiles.Create(device, *commands, RHIFormat::RGBA32_UINT, TilesX, adaptive ? 2 * TilesY : TilesY));
        ASSERT_NO_FATAL_FAILURE(resolved.Create(device, *commands, RHIFormat::RGBA16_FLOAT, Width, Height));
        if (damaged)
        {
            ASSERT_NO_FATAL_FAILURE(overridePlan.Create(device, *commands, RHIFormat::RGBA32_UINT,
                TilesX, TilesY, damaged->data(), sizeof(Row)));
        }

        RHIBufferRef params, table, zero;
        const auto upload = [&](RHIBufferRef& buffer, RHIBufferUsage usage, const void* data,
                                uint64 bytes, uint32 stride = 0)
        {
            RHIBufferDesc desc;
            desc.size = bytes;
            desc.stride = stride;
            desc.memoryType = RHIMemoryType::Upload;
            desc.usage = usage;
            buffer = device.CreateBuffer(desc);
            ASSERT_TRUE(buffer);
            auto* mapped = buffer->Map();
            ASSERT_TRUE(mapped);
            std::memcpy(mapped, data, static_cast<size_t>(bytes));
            ASSERT_TRUE(buffer->CommitMappedWrite());
        };
        const AdaptiveCounters clear{};
        const auto counterBytes = adaptive ? (adaptive->capture ? sizeof(clear) : 320u) : sizeof(Counters);
        ASSERT_NO_FATAL_FAILURE(upload(params, RHIBufferUsage::Constant, &fixture.params, sizeof(Parameters)));
        ASSERT_NO_FATAL_FAILURE(upload(table, RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource,
            fixture.materials.data(), sizeof(fixture.materials), sizeof(MaterialGPUConstants)));
        ASSERT_NO_FATAL_FAILURE(upload(zero, RHIBufferUsage::CopySrc, clear.data(), counterBytes));

        RHIBufferDesc counterDesc;
        counterDesc.size = counterBytes;
        counterDesc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopyDst | RHIBufferUsage::CopySrc;
        auto counters = device.CreateBuffer(counterDesc);
        ASSERT_TRUE(counters);
        // Two diagnostic snapshots precede the 512-byte aligned texture copies.
        constexpr auto align = [](uint64 bytes) { return (bytes + 511u) & ~uint64{511}; };
        const auto planOffset = align(counterBytes * 2);
        const auto imageOffset = align(planOffset + tiles.image->GetHeight() * Pitch);
        const auto guideOffset = align(imageOffset + Height * Pitch);
        static_assert(sizeof(Counters) == 192 && Width * sizeof(Half4) <= Pitch && GuideWidth * sizeof(Row) <= Pitch);
        RHIBufferDesc read;
        read.size = adaptive ? guideOffset + GuideHeight * Pitch : imageOffset + Height * Pitch;
        read.memoryType = RHIMemoryType::Readback;
        read.usage = RHIBufferUsage::CopyDst;
        auto readback = device.CreateBuffer(read);
        ASSERT_TRUE(readback);
        commands->BufferBarrier(counters.Get(), RHIResourceState::Common, RHIResourceState::CopyDest);
        commands->CopyBuffer(zero.Get(), counters.Get(), 0, 0, counterBytes);
        std::array<RHIDescriptorSetRef, 2> sets;
        for (uint32 i = 0; i < sets.size(); ++i)
        {
            const bool planning = i == 0;
            const auto& program = planning ? plan : gather;
            const auto& dst = planning ? tiles : resolved;
            RHIDescriptorSetDesc set;
            set.SetLayout(program.bindings.Get())
                .BindTexture(0, planning ? response.srv.Get() : atlas.srv.Get())
                .BindTexture(1, depth.srv.Get()).BindTexture(2, normal.srv.Get())
                .BindTexture(3, material.srv.Get()).BindTexture(4, planning ? velocity.srv.Get() : response.srv.Get());
            if (planning) set.BindBuffer(5, table.Get());
            else set.BindTexture(5, damaged ? overridePlan.srv.Get() : tiles.srv.Get());
            set.BindBuffer(6, params.Get(), 0, sizeof(Parameters)).BindTexture(7, dst.uav.Get())
                .BindBuffer(8, counters.Get());
            if (planning && adaptive) set.BindTexture(9, previous.srv.Get()).BindTexture(10, current.uav.Get());
            sets[i] = device.CreateDescriptorSet(set);
            ASSERT_TRUE(sets[i] && sets[i]->IsReadyForBinding(program.bindings.Get()));
            commands->BufferBarrier(counters.Get(), planning ? RHIResourceState::CopyDest :
                RHIResourceState::CopySource, RHIResourceState::UnorderedAccess);
            commands->SetPipeline(program.pipeline.Get());
            commands->SetDescriptorSet(0, sets[i].Get());
            commands->Dispatch(TilesX, TilesY, 1);
            commands->BufferBarrier(counters.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
            commands->CopyBuffer(counters.Get(), readback.Get(), 0, i * counterBytes, counterBytes);
            RHIBufferTextureCopyDesc copy;
            copy.bufferOffset = planning ? planOffset : imageOffset;
            copy.bufferRowPitch = Pitch;
            copy.textureRegion = {0, 0, dst.image->GetWidth(), dst.image->GetHeight()};
            commands->TextureBarrier(dst.image.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
            commands->CopyTextureToBuffer(dst.image.Get(), readback.Get(), copy);
            if (planning)
                commands->TextureBarrier(tiles.image.Get(), RHIResourceState::CopySource, RHIResourceState::ShaderResource);
        }
        if (adaptive)
        {
            RHIBufferTextureCopyDesc copy;
            copy.bufferOffset = guideOffset;
            copy.bufferRowPitch = Pitch;
            copy.textureRegion = {0, 0, GuideWidth, GuideHeight};
            commands->TextureBarrier(current.image.Get(), RHIResourceState::UnorderedAccess, RHIResourceState::CopySource);
            commands->CopyTextureToBuffer(current.image.Get(), readback.Get(), copy);
        }
        commands->End();
        const auto submitted = device.SubmitCommandContext(commands.Get(), fence.Get());
        ASSERT_NE(submitted, 0u);
        device.WaitForFence(fence.Get(), submitted);
        ASSERT_GE(fence->GetCompletedValue(), submitted);
        ASSERT_EQ(device.QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
        const auto* data = static_cast<const uint8*>(readback->Map());
        ASSERT_TRUE(data);
        std::memcpy(result.planned.data(), data, sizeof(Counters));
        std::memcpy(result.resolved.data(), data + counterBytes, sizeof(Counters));
        if (adaptive)
        {
            std::memcpy(adaptive->counters.data(), data, counterBytes);
            for (uint32 y = 0; y < TilesY; ++y)
                std::memcpy(adaptive->extra.data() + TilesX * y, data + planOffset + Pitch * (y + TilesY), TilesX * sizeof(Row));
            for (uint32 y = 0; y < GuideHeight; ++y)
                std::memcpy(adaptive->current.data() + GuideWidth * y, data + guideOffset + Pitch * y, GuideWidth * sizeof(Row));
        }
        for (uint32 y = 0; y < TilesY; ++y)
            std::memcpy(result.plan.data() + TilesX * y, data + planOffset + Pitch * y, TilesX * sizeof(Row));
        for (uint32 y = 0; y < Height; ++y)
            std::memcpy(result.image.data() + Width * y, data + imageOffset + Pitch * y, Width * sizeof(Half4));
        readback->Unmap();
    }

    inline void Verify(const Fixture& fixture, const Result& result, bool damaged)
    {
        // 729 - 64 sky pixels - one hole = 664 receivers. Two whole
        // 8x8 tiles share probes, leaving 536 independently traced pixels.
        Counters counters{};
        counters[40] = 536;
        counters[45] = 2;
        counters[46] = 664;
        ASSERT_EQ(result.planned, counters);
        for (uint32 t = 0; t < result.plan.size(); ++t)
        {
            SCOPED_TRACE(t);
            const auto& entry = result.plan[t];
            const auto& expected = fixture.expectedPlan[t];
            ASSERT_EQ(entry[0], expected[0]);
            ASSERT_EQ(entry[1], expected[1]);
            ASSERT_EQ(entry[2] & 0xfffc0u, expected[2]); // G and R
            ASSERT_NE(entry[2] & 0x80000000u, 0u);
            ASSERT_EQ(entry[3], expected[3]);
            if (entry[3] == 0xffffffffu) EXPECT_EQ(entry[2] & 63u, 0u);
        }
        if (damaged)
        {
            EXPECT_GT(result.resolved[47], 0u);
            EXPECT_EQ(result.resolved[4], 0u); // No material error on a corrupt tile plan.
            EXPECT_EQ(result.resolved[11] >> 28u, 1u);
            const uint32 pixel = result.resolved[11] & 0x0fffffffu;
            ASSERT_LT(pixel, Width * Height);
            const uint32 tile = (pixel % Width) / 8u + TilesX * ((pixel / Width) / 8u);
            EXPECT_TRUE(tile == 0u || tile == 3u);
            EXPECT_NE(fixture.response[pixel][3], 0u);
        }
        else
        {
            counters[41] = 128;
            counters[42] = 536;
            EXPECT_EQ(result.resolved, counters);
        }
        for (uint32 i = 0; i < result.image.size(); ++i)
        {
            const auto x = i % Width, y = i / Width, tile = x / 8 + TilesX * (y / 8);
            if (damaged && (tile == 0 || tile == 3) && fixture.response[i][3] != 0)
            {
                ASSERT_EQ(result.image[i][3], 0xbc00u) << "Damaged plan at " << x << "," << y;
                continue;
            }
            // All colours are exactly representable in binary16. This checks
            // every native pixel, including zeroes under a damaged sky tile.
            ASSERT_EQ(result.image[i], fixture.expected[i]) << "Pixel " << x << "," << y;
        }
    }

    inline void VerifyEdges(IRHIDevice& device, const Program& plan, const Program& gather)
    {
        // Exactly two active, coplanar slot-1 probes. Each has four identical
        // samples at distance 2 m, far beyond the entire patch. With a bridge
        // all weights are positive, so every mixture must lie strictly in (0,1).
        enum Edge : uint32
        {
            Horizontal, Vertical, OneBridge, SkyGap, Staggered, DepthBand, MovingBand, Diagonal, Transmission
        };
        struct Case
        {
            Edge edge;
            uint32 darkSupport, brightSupport;
            bool darkBorrows, brightBorrows;
        };
        constexpr Case cases[] = {
            {Horizontal, 64, 64, true, true}, {Vertical, 64, 64, true, true},
            {OneBridge, 57, 64, true, true}, {SkyGap, 56, 64, false, false},
            {Staggered, 60, 60, false, false}, {DepthBand, 56, 64, false, false},
            {MovingBand, 56, 64, false, false},
            {Diagonal, 64, 64, false, false}, {Transmission, 64, 64, false, true}
        };
        constexpr Half4 dark{0, 0, 0, 0x3c00}, bright{0x3c00, 0x3c00, 0x3c00, 0x3c00};
        constexpr Half4 fallback{0x3400, 0x3800, 0x3000, 0x3c00};
        for (auto [edge, darkSupport, brightSupport, darkBorrows, brightBorrows] : cases)
        {
            SCOPED_TRACE(uint32(edge));
            const uint32 other = edge == Vertical ? TilesX : edge == Diagonal ? TilesX + 1 : 1;
            const bool band = edge == DepthBand || edge == MovingBand;
            Fixture fixture(false);
            fixture.response.fill({});
            fixture.material.fill(0);
            fixture.depth.fill(1.f);
            fixture.velocity.fill(0);
            fixture.atlas.fill({0x4800, 0x4800, 0x4800, 0x3c00});
            for (uint32 k = 0; k < 4; ++k)
            {
                fixture.atlas[Width * Height + k] = {0, 0, 0, 0x4000};
                // A transmission remains a valid local sample. Only the
                // neighbouring dark tile must exclude these four directions.
                fixture.atlas[Width * Height + 4 * other + k] =
                    {0x3c00, 0x3c00, 0x3c00, uint16(edge == Transmission ? 0xc000 : 0x4000)};
            }
            for (uint32 i = 0; i < fixture.response.size(); ++i)
            {
                const auto x = i % Width, y = i / Width, tile = x / 8 + TilesX * (y / 8);
                if (tile != 0 && tile != other) continue;
                if (edge == SkyGap && x == 7) continue;
                if (edge == OneBridge && x == 7 && y != 7) continue;
                // Both tiles reach the edge, but at disjoint offsets.
                if (edge == Staggered && ((x == 7 && y < 4) || (x == 8 && y >= 4))) continue;
                fixture.response[i] = bright;
                fixture.material[i] = 1;
                fixture.depth[i] = .75f;
                if (band && x == 7)
                {
                    // In the motion case only the fallback mask separates
                    // otherwise compatible, coplanar receiving surfaces.
                    if (edge == DepthBand) fixture.depth[i] = .5f; // Foreground at z=20/3
                    else fixture.velocity[i] = 0x3800;
                    fixture.atlas[i] = fallback;
                }
            }
            Result result;
            ASSERT_NO_FATAL_FAILURE(Dispatch(device, plan, gather, fixture, result));
            const uint32 direct = band ? 8u : 0u;
            Counters counts{};
            counts[40] = direct;
            counts[45] = 2;
            counts[46] = darkSupport + brightSupport + direct;
            ASSERT_EQ(result.planned, counts);
            counts[41] = darkSupport + brightSupport;
            counts[42] = direct;
            ASSERT_EQ(result.resolved, counts);
            ASSERT_EQ(result.plan[0][3], 1u);
            ASSERT_EQ(result.plan[other][3], 1u);
            ASSERT_EQ((result.plan[0][2] >> 6) & 127u, darkSupport);
            ASSERT_EQ((result.plan[other][2] >> 6) & 127u, brightSupport);
            for (uint32 word = 0; word < 2; ++word)
                ASSERT_EQ(result.plan[0][word], direct ? 0x80808080u : 0u);
            for (uint32 i = 0; i < result.image.size(); ++i)
            {
                SCOPED_TRACE(i);
                const auto& pixel = result.image[i];
                const bool onDark = i % Width < 8 && i / Width < 8;
                if (!fixture.response[i][3]) ASSERT_EQ(pixel, Half4{});
                else if (band && i % Width == 7) ASSERT_EQ(pixel, fallback);
                else if (onDark ? darkBorrows : brightBorrows)
                {
                    // Positive binary16 encodings are monotonically ordered.
                    ASSERT_GT(pixel[0], 0u);
                    ASSERT_LT(pixel[0], 0x3c00u);
                    ASSERT_EQ(pixel[1], pixel[0]);
                    ASSERT_EQ(pixel[2], pixel[0]);
                    ASSERT_EQ(pixel[3], 0x3c00u);
                }
                else ASSERT_EQ(pixel, onDark ? dark : bright);
            }
        }
    }

    inline void VerifyMaskedInterior(IRHIDevice& device, const Program& plan, const Program& gather)
    {
        // A complete centre tile plus 8 receivers outside each face. Only
        // the centre has four neighbours. For seed 17 its four candidates
        // (7,5), (3,5), (7,1), (3,1) all survive the defect at local (3,3).
        enum Variant : uint32
        {
            Filled, CameraPan, ScreenCorner, MissingBorder, Hole, WrongSlot, Motion,
            DepthBreak, NormalBreak, NoBase, WrongAlpha, WrongBlend, Toon, Gloss, Transmitting
        };
        struct Case { Variant variant; uint32 receivers, supported; };
        constexpr Case cases[] = {
            {Filled, 96, 64}, {CameraPan, 96, 64}, {ScreenCorner, 64, 36}, {MissingBorder, 95, 63},
            {Hole, 95, 59}, {WrongSlot, 96, 59}, {Motion, 96, 59}, {DepthBreak, 96, 59},
            {NormalBreak, 96, 59}, {NoBase, 96, 0}, {WrongAlpha, 96, 0}, {WrongBlend, 96, 0},
            {Toon, 96, 0}, {Gloss, 96, 0}, {Transmitting, 96, 0}
        };
        constexpr Half4 shared{0x3400, 0x3800, 0x3000, 0x3c00};
        for (const auto [variant, receivers, supported] : cases)
        {
            SCOPED_TRACE(uint32(variant));
            Fixture fixture(false);
            fixture.response.fill({});
            fixture.expected.fill({});
            fixture.material.fill(0);
            fixture.depth.fill(1.f);
            fixture.velocity.fill(0);
            fixture.atlas.fill({0x4800, 0x4800, 0x4800, 0x3c00});
            auto& m = fixture.materials[2]; // Mask + Masked, standard metallic roughness
            m.textureFlags = uint32(MaterialTextureFlags::HasNormal);
            if (variant != NoBase) m.textureFlags |= uint32(MaterialTextureFlags::HasBaseColor);
            if (variant == WrongAlpha) m.alphaMode = uint32(MaterialGPUAlphaMode::Opaque);
            if (variant == WrongBlend) m.blendMode = uint32(MaterialGPUBlendMode::Opaque);
            if (variant == Toon) m.shadingModel = uint32(MaterialGPUShadingModel::ToonLit);
            if (variant == Gloss) m.workflow = uint32(MaterialGPUWorkflow::SpecularGlossiness);
            if (variant == Transmitting) m.thinTransmissionParams.x = .5f;
            const bool pan = variant == CameraPan || variant == Motion;
            if (pan)
            {
                // Previous clip.x is shifted by -0.125*w. The measured
                // +0.125 NDC velocity is 1.6875 pixels of camera motion.
                const float32 f = 1.f / fixture.params.inverseVP[0];
                fixture.params.previousVP = {f,0,0,0, 0,f,0,0, -.125f,0,1.25f,1, 0,0,-5,0};
                fixture.params.flags[0] = 1;
            }
            const bool corner = variant == ScreenCorner;
            const uint32 target = corner ? 0 : TilesX + 1;
            if (supported)
                for (uint32 k = 0; k < 4; ++k) fixture.atlas[Width * Height + 4 * target + k] = shared;
            Plan fallback{};
            for (uint32 i = 0; i < fixture.response.size(); ++i)
            {
                const uint32 x = i % Width, y = i / Width;
                const bool inX = x >= 8 && x < 16, inY = y >= 8 && y < 16;
                const bool halo = (inX && (y == 7 || y == 16)) || (inY && (x == 7 || x == 16));
                if (corner ? (x >= 8 || y >= 8) : (!(inX && inY) && !halo)) continue;
                if (variant == MissingBorder && x == 7 && y == 11) continue;
                const bool center = x == 11 && y == 11;
                fixture.material[i] = center && variant == WrongSlot ? 1 : 2;
                fixture.velocity[i] = pan && !(center && variant == Motion) ? 0x3000 : 0;
                // Both discontinuities pass the looser opaque patch bounds.
                // The depth shift is 20 mm and the normal dot is about .935.
                fixture.depth[i] = center && variant == DepthBreak ? .751f : .75f;
                if (center && variant == NormalBreak) fixture.normal[i] = {0, 220, 128, 0};
                // Remove only the response so geometry cannot hide a missing
                // coverage check. MissingBorder instead has no surface at all.
                if (center && variant == Hole) continue;
                fixture.response[i] = {0x3800, 0x3800, 0x3800, 0x3c00};

                bool interior = corner ? (x > 0 && x < 7 && y > 0 && y < 7) : (inX && inY);
                if (variant == MissingBorder && x == 8 && y == 11) interior = false;
                const bool cross = (x == 11 && y >= 10 && y <= 12) || (y == 11 && x >= 10 && x <= 12);
                if (variant >= Hole && variant <= NormalBreak && cross) interior = false;
                if (supported && interior)
                    fixture.expected[i] = shared;
                else
                {
                    const auto lane = x % 8 + 8 * (y % 8);
                    fallback[x / 8 + TilesX * (y / 8)][lane / 32] |= 1u << (lane % 32);
                    fixture.expected[i] = fixture.atlas[i] = {uint16(0x3000 + i), 0x3400, 0x3800, 0x3c00};
                }
            }
            Result result;
            ASSERT_NO_FATAL_FAILURE(Dispatch(device, plan, gather, fixture, result));
            Counters counts{};
            counts[40] = receivers - supported;
            counts[45] = supported ? 1 : 0;
            counts[46] = receivers;
            ASSERT_EQ(result.planned, counts);
            counts[41] = supported;
            counts[42] = receivers - supported;
            ASSERT_EQ(result.resolved, counts);
            for (uint32 t = 0; t < result.plan.size(); ++t)
            {
                SCOPED_TRACE(t);
                const uint32 support = t == target ? supported : 0;
                ASSERT_EQ(result.plan[t][0], fallback[t][0]);
                ASSERT_EQ(result.plan[t][1], fallback[t][1]);
                ASSERT_EQ((result.plan[t][2] >> 6) & 127u, support);
                ASSERT_EQ(result.plan[t][3], support ? 2u : 0xffffffffu);
            }
            for (uint32 i = 0; i < result.image.size(); ++i)
                ASSERT_EQ(result.image[i], fixture.expected[i]) << "Pixel " << i % Width << "," << i / Width;
        }
    }

    inline void Run(IRHIDevice& device, const std::filesystem::path& directory)
    {
        ASSERT_NO_FATAL_FAILURE(ValidateSceneGIFallbackNative(device, directory));
        Program plan, gather;
        ASSERT_NO_FATAL_FAILURE(plan.Initialize(device, directory, true));
        ASSERT_NO_FATAL_FAILURE(gather.Initialize(device, directory, false));
        for (bool reverse : {false, true})
        {
            SCOPED_TRACE(reverse ? "reverse Z" : "standard Z");
            const Fixture fixture(reverse);
            Result good;
            ASSERT_NO_FATAL_FAILURE(Dispatch(device, plan, gather, fixture, good));
            ASSERT_NO_FATAL_FAILURE(Verify(fixture, good, false));
            // Corrupt a checksum bit while retaining the format marker, masks
            // and counts from the GPU. Cover a shared tile, sky and a clipped tile.
            Plan bad = good.plan;
            for (auto tile : {0, 2, 3}) bad[tile][2] ^= 1u << 20;
            Result rejected;
            ASSERT_NO_FATAL_FAILURE(Dispatch(device, plan, gather, fixture, rejected, &bad));
            ASSERT_NO_FATAL_FAILURE(Verify(fixture, rejected, true));
        }
        ASSERT_NO_FATAL_FAILURE(VerifyEdges(device, plan, gather));
        ASSERT_NO_FATAL_FAILURE(VerifyMaskedInterior(device, plan, gather));
    }
} // namespace RVX::Test::SceneGIGather

namespace RVX::Test
{
    // This fixture covers the two production compute stages. Its atlas is
    // deterministic input and provides no evidence about physical trace work.
    inline void ValidateSceneGIGatherNative(IRHIDevice& device, const std::filesystem::path& directory)
    {
        ASSERT_FALSE(directory.empty());
        ::testing::Test::RecordProperty("Adapter", device.GetCapabilities().adapterName);
        ::testing::Test::RecordProperty("Driver", device.GetCapabilities().driverVersion);
        SceneGIGather::Run(device, directory);
        device.WaitIdle();
        const auto validation = device.GetNativeValidationDiagnostics();
        ASSERT_TRUE(validation.available && validation.enabled && validation.readComplete);
        EXPECT_EQ(validation.errorCount, 0u);
        EXPECT_EQ(validation.warningCount, 0u);
        EXPECT_EQ(validation.corruptionCount, 0u);
    }
} // namespace RVX::Test
