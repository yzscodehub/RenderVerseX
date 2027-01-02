#pragma once

#include "Geometry.h"

#include "Common/RenderGraphValidationAccess.h"
#include "Common/VirtualGeometryNative.h"
#include "Core/Hash/SHA256.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace RVX::Test::Proxy16
{
    namespace RasterDetail
    {
        constexpr uint32 RVX_WIDTH = 2560;
        constexpr uint32 RVX_HEIGHT = 1440;
        constexpr size_t RVX_PIXELS = size_t(RVX_WIDTH) * RVX_HEIGHT;
        using Motion = std::array<float, 2>;
        static_assert(sizeof(Position) == 12 && sizeof(Motion) == 8 && sizeof(float) == 4);

        // The index buffer addresses block-local vertices. Each instance binds
        // three affine rows followed by the two four-row camera projections.
        constexpr const char* RVX_SHADER = R"(
            StructuredBuffer<float4> Rows : register(t0);
            struct Varyings
            {
                float4 position : SV_Position;
                float4 currentClip : TEXCOORD0;
                float4 clipDelta : TEXCOORD1;
            };
            Varyings VSMain(float3 position : POSITION)
            {
                float4 p = float4(position, 1.0);
                float4 world = float4(dot(Rows[0], p), dot(Rows[1], p), dot(Rows[2], p), 1.0);
                Varyings o;
                o.position = o.currentClip = float4(dot(Rows[3], world), dot(Rows[4], world),
                                                    dot(Rows[5], world), dot(Rows[6], world));
                o.clipDelta = float4(dot(Rows[3]-Rows[7], world), dot(Rows[4]-Rows[8], world),
                                     dot(Rows[5]-Rows[9], world), dot(Rows[6]-Rows[10], world));
                return o;
            }
            float2 PSMain(Varyings input) : SV_Target0
            {
                float previousW = input.currentClip.w - input.clipDelta.w;
                if (previousW > 1.e-5 && input.currentClip.w > 1.e-5)
                    return (input.clipDelta.xy - input.currentClip.xy *
                            (input.clipDelta.w / input.currentClip.w)) / previousW;
                return 0.0;
            }
        )";

        struct VertexStreams
        {
            RGBufferHandle vertices, elements;
        };

        struct RasterData
        {
            std::vector<VertexStreams> blocks;
            std::vector<RGBufferHandle> transforms;
            RGTextureViewHandle color, depth;
        };

        struct Draw
        {
            uint32 instance = 0;
            uint32 mesh = 0;
            uint32 part = 0;
            uint32 indexCount = 0;
        };

        struct Outputs
        {
            RGTextureHandle depth, motion;
            RGBufferHandle depthCopy, motionCopy;
        };

        inline void ReadbackPass(RenderGraph& graph, const Outputs& resources)
        {
            graph.AddPass<Outputs>("ReadProxyRaster", RenderGraphPassType::Copy,
                [resources](RenderGraphBuilder& builder, Outputs& data)
                {
                    data.depth = builder.Read(resources.depth, RHIResourceState::CopySource);
                    data.motion = builder.Read(resources.motion, RHIResourceState::CopySource);
                    data.depthCopy = builder.Write(resources.depthCopy, RHIResourceState::CopyDest);
                    data.motionCopy = builder.Write(resources.motionCopy, RHIResourceState::CopyDest);
                    builder.SetExportState(data.depthCopy, RHIResourceState::CopyDest);
                    builder.SetExportState(data.motionCopy, RHIResourceState::CopyDest);
                },
                [](const Outputs& data, RenderGraphPassContext& pass)
                {
                    auto* depth = pass.GetTexture(data.depth);
                    auto* motion = pass.GetTexture(data.motion);
                    auto* dstZ = pass.GetBuffer(data.depthCopy);
                    auto* dstMotion = pass.GetBuffer(data.motionCopy);
                    if (!depth || !motion || !dstZ || !dstMotion)
                    {
                        pass.MarkExecutionFailed("Missing proxy depth or motion readback");
                        return;
                    }
                    RHIBufferTextureCopyDesc copy;
                    copy.textureRegion = {0, 0, RVX_WIDTH, RVX_HEIGHT};
                    copy.bufferImageHeight = RVX_HEIGHT;
                    copy.bufferRowPitch = RVX_WIDTH * 4;
                    pass.Commands().CopyTextureToBuffer(depth, dstZ, copy);
                    copy.bufferRowPitch = RVX_WIDTH * 8;
                    pass.Commands().CopyTextureToBuffer(motion, dstMotion, copy);
                });
        }

        template<typename T>
        std::string Save(const std::filesystem::path& path, const std::vector<T>& data)
        {
            const auto bytes = data.size() * sizeof(T);
            if (std::filesystem::exists(path))
                throw std::runtime_error("Existing proxy raster output");
            std::ofstream file;
            file.exceptions(std::ios::badbit | std::ios::failbit);
            file.open(path, std::ios::binary);
            file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(bytes));
            file.close();
            return Hash::FormatSHA256Digest(Hash::ComputeSHA256(data.data(), bytes));
        }
    }

    inline void Raster(RenderContext& context, const Geometry& geometry, const std::filesystem::path& output)
    {
        using namespace RasterDetail;
        ASSERT_NE(context.GetDevice(), nullptr);
        auto& device = *context.GetDevice();
        ASSERT_TRUE(std::filesystem::is_directory(output));
        ASSERT_FALSE(std::filesystem::exists(output/"raster.json"));
        ASSERT_EQ(geometry.instances.size(), 24u);
        ASSERT_FALSE(geometry.blocks.empty());
        const auto format = geometry.narrow ? RHIFormat::R16_UINT : RHIFormat::R32_UINT;
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        const auto vs = VirtualGeometryNative::CompileShader(device, *compiler, RHIShaderStage::Vertex,
            RVX_SHADER, "VSMain", "vs_6_0", "ProxyRaster.hlsl");
        const auto ps = VirtualGeometryNative::CompileShader(device, *compiler, RHIShaderStage::Pixel,
            RVX_SHADER, "PSMain", "ps_6_0", "ProxyRaster.hlsl");
        ASSERT_TRUE(vs && ps);
        RHIDescriptorSetLayoutDesc setDesc;
        setDesc.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex);
        const auto bindings = device.CreateDescriptorSetLayout(setDesc);
        ASSERT_TRUE(bindings);
        RHIPipelineLayoutDesc layoutDesc;
        layoutDesc.setLayouts = {bindings.Get()};
        const auto layout = device.CreatePipelineLayout(layoutDesc);
        ASSERT_TRUE(layout);
        RHIGraphicsPipelineDesc desc;
        desc.vertexShader = vs.Get();
        desc.pixelShader = ps.Get();
        desc.pipelineLayout = layout.Get();
        desc.inputLayout.AddElement("POSITION", RHIFormat::RGB32_FLOAT);
        desc.rasterizerState = RHIRasterizerState::NoCull();
        desc.depthStencilState = RHIDepthStencilState::Default();
        desc.numRenderTargets = 1;
        desc.renderTargetFormats[0] = RHIFormat::RG32_FLOAT;
        desc.depthStencilFormat = RHIFormat::D32_FLOAT;
        desc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
        desc.debugName = "ProxyIndexedDepthMotion";
        const auto pipeline = device.CreateGraphicsPipeline(desc);
        ASSERT_TRUE(pipeline);

        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, &device);
        std::vector<VertexStreams> sources;
        size_t expectedDraws = 0;
        uint64 expectedTriangles = 0;
        for (const auto& block : geometry.blocks)
        {
            ASSERT_TRUE(block.mesh == 211 || block.mesh == 212);
            ASSERT_TRUE(block.vertices && block.elements && !block.positions.empty() && !block.indices.empty());
            ASSERT_EQ(block.indices.size()%3, 0u);
            ASSERT_LE(block.indices.size(), (std::numeric_limits<uint32>::max)());
            ASSERT_EQ(block.vertices->GetStride(), sizeof(Position));
            ASSERT_EQ(block.vertices->GetMemoryType(), RHIMemoryType::Default);
            ASSERT_EQ(block.elements->GetMemoryType(), RHIMemoryType::Default);
            ASSERT_GE(block.vertices->GetSize(), block.positions.size()*sizeof(Position));
            ASSERT_GE(block.elements->GetSize(), block.indices.size()*(geometry.narrow ? 2u : 4u));
            const auto vb = graph.ImportBuffer(block.vertices, RHIResourceState::Common);
            const auto ib = graph.ImportBuffer(block.elements, RHIResourceState::Common);
            ASSERT_TRUE(vb.IsValid() && ib.IsValid());
            sources.push_back({vb,ib});
        }

        std::vector<RHIBufferRef> transforms;
        std::vector<RHIDescriptorSetRef> sets;
        std::vector<RGBufferHandle> handles;
        uint32 wall = 0;
        for (const auto& instance : geometry.instances)
        {
            ASSERT_TRUE(instance.meshIndex == 211 || instance.meshIndex == 212);
            wall += instance.meshIndex == 211;
            const size_t before = expectedDraws;
            for (const auto& block : geometry.blocks)
            {
                if (block.mesh == instance.meshIndex)
                {
                    ++expectedDraws;
                    expectedTriangles += block.indices.size()/3;
                }
            }
            ASSERT_GT(expectedDraws, before);
            std::array<float, 44> rows{};
            std::copy(instance.transform.begin(), instance.transform.end(), rows.begin());
            std::copy(geometry.current.begin(), geometry.current.end(), rows.begin()+12);
            std::copy(geometry.previous.begin(), geometry.previous.end(), rows.begin()+28);
            auto buffer = VirtualGeometryNative::Upload(device, rows.data(), sizeof(rows), 16,
                RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource, "ProxyTransform");
            ASSERT_TRUE(buffer);
            const auto handle = graph.ImportBuffer(buffer, RHIResourceState::ShaderResource);
            ASSERT_TRUE(handle.IsValid());
            RHIDescriptorSetDesc set;
            set.SetLayout(bindings.Get()).BindBuffer(0, buffer.Get());
            auto descriptor = device.CreateDescriptorSet(set);
            ASSERT_TRUE(descriptor && descriptor->IsReadyForBinding(bindings.Get()));
            handles.push_back(handle);
            sets.push_back(std::move(descriptor));
            transforms.push_back(std::move(buffer));
        }
        ASSERT_EQ(wall, 9u);
        auto z = RHITextureDesc::DepthStencil(RVX_WIDTH, RVX_HEIGHT, RHIFormat::D32_FLOAT);
        z.usage = z.usage | RHITextureUsage::CopySrc;
        z.optimizedClearValue = RHIOptimizedClearValue::DepthStencil({1.0f,0});
        z.debugName = "ProxyDepth";
        auto color = RHITextureDesc::RenderTarget(RVX_WIDTH, RVX_HEIGHT, RHIFormat::RG32_FLOAT);
        color.usage = color.usage | RHITextureUsage::CopySrc;
        color.optimizedClearValue = RHIOptimizedClearValue::Color({0,0,0,0});
        color.debugName = "ProxyMotion";
        const auto depthCopy = VirtualGeometryNative::Readback(device, RVX_PIXELS*4, "ProxyDepthReadback");
        const auto motionCopy = VirtualGeometryNative::Readback(device, RVX_PIXELS*8, "ProxyMotionReadback");
        ASSERT_TRUE(depthCopy && motionCopy);
        Outputs outputs{graph.CreateTexture(z), graph.CreateTexture(color),
                        graph.ImportBuffer(depthCopy, RHIResourceState::CopyDest),
                        graph.ImportBuffer(motionCopy, RHIResourceState::CopyDest)};
        ASSERT_TRUE(outputs.depth.IsValid() && outputs.motion.IsValid() &&
                    outputs.depthCopy.IsValid() && outputs.motionCopy.IsValid());
        std::vector<Draw> draws;
        draws.reserve(expectedDraws);
        graph.AddPass<RasterData>("DrawProxyIndexed", RenderGraphPassType::Graphics,
            [&](RenderGraphBuilder& builder, RasterData& data)
            {
                for (const auto& block : sources)
                {
                    data.blocks.push_back({builder.Read(block.vertices, RHIResourceState::VertexBuffer),
                                           builder.Read(block.elements, RHIResourceState::IndexBuffer)});
                    builder.SetExportState(block.vertices, RHIResourceState::Common);
                    builder.SetExportState(block.elements, RHIResourceState::Common);
                }
                for (const auto& handle : handles)
                    data.transforms.push_back(builder.Read(handle, RHIResourceState::ShaderResource, RHIShaderStage::Vertex));
                RHITextureViewDesc dsv;
                dsv.type = RHITextureViewType::DepthStencil;
                dsv.format = RHIFormat::D32_FLOAT;
                dsv.subresourceRange.aspect = RHITextureAspect::Depth;
                data.depth = builder.Write(builder.CreateTextureView(outputs.depth,dsv),
                    MakeRGAccessDesc(RHIResourceState::DepthWrite, RHIShaderStage::Pixel, RHIDiscardIntent::Discard));
                RHITextureViewDesc rtv;
                rtv.type = RHITextureViewType::RenderTarget;
                rtv.format = RHIFormat::RG32_FLOAT;
                data.color = builder.Write(builder.CreateTextureView(outputs.motion,rtv),
                    MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel, RHIDiscardIntent::Discard));
            },
            [&](const RasterData& data, RenderGraphPassContext& pass)
            {
                auto* rtv = pass.GetTextureView(data.color);
                auto* dsv = pass.GetTextureView(data.depth);
                if (!rtv || !dsv || data.transforms.size() != transforms.size() || data.blocks.size() != sources.size() ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(bindings)) ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(layout)) ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(pipeline)))
                {
                    pass.MarkExecutionFailed("Missing proxy raster attachment or pipeline");
                    return;
                }
                for (size_t i = 0; i < transforms.size(); ++i)
                {
                    if (pass.GetBuffer(data.transforms[i]) != transforms[i].Get() ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(sets[i])) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(transforms[i])))
                    {
                        pass.MarkExecutionFailed("Unbound proxy transform");
                        return;
                    }
                }
                for (size_t i = 0; i < sources.size(); ++i)
                {
                    const auto& block = geometry.blocks[i];
                    if (pass.GetBuffer(data.blocks[i].vertices) != block.vertices.Get() ||
                        pass.GetBuffer(data.blocks[i].elements) != block.elements.Get() ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(block.vertices)) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(block.elements)))
                    {
                        pass.MarkExecutionFailed("Unbound proxy vertex or index stream");
                        return;
                    }
                }
                RHIRenderPassDesc render;
                render.AddColorAttachment(rtv, RHILoadOp::Clear, RHIStoreOp::Store, {0,0,0,0});
                render.SetDepthStencil(dsv, RHILoadOp::Clear, RHIStoreOp::Store, 1.0f);
                render.SetRenderArea(0,0,RVX_WIDTH,RVX_HEIGHT);
                auto& commands = pass.Commands();
                commands.BeginRenderPass(render);
                commands.SetViewport({0.0f,0.0f,float32(RVX_WIDTH),float32(RVX_HEIGHT),0.0f,1.0f});
                commands.SetScissor({0,0,RVX_WIDTH,RVX_HEIGHT});
                commands.SetPipeline(pipeline.Get());
                for (uint32 i = 0; i < geometry.instances.size(); ++i)
                {
                    const auto mesh = geometry.instances[i].meshIndex;
                    commands.SetDescriptorSet(0,sets[i].Get());
                    for (const auto& block : geometry.blocks)
                    {
                        if (block.mesh != mesh)
                            continue;
                        const auto count = static_cast<uint32>(block.indices.size());
                        commands.SetVertexBuffer(0,block.vertices.Get());
                        commands.SetIndexBuffer(block.elements.Get(),format);
                        commands.DrawIndexed(count,1,0,0,0);
                        draws.push_back({i,mesh,block.part,count});
                    }
                }
                commands.EndRenderPass();
            });
        ReadbackPass(graph, outputs);
        RenderGraphCompileOptions options;
        options.queuePolicy = RGQueuePolicy::GraphicsOnly;
        options.capabilities = device.GetCapabilities();
        options.hasCapabilitySnapshot = true;
        RenderGraphValidationAccess::Compile(graph, options);
        ASSERT_TRUE(graph.GetCompileStats().compileValid);
        ASSERT_TRUE(context.BeginFrame());
        RenderGraphValidationAccess::Execute(graph, *context.GetGraphicsContext());
        if (graph.GetRecordedPassCount() != 2 || !graph.DidPassSucceed(0,"DrawProxyIndexed") ||
            !graph.DidPassSucceed(1,"ReadProxyRaster") || draws.size() != expectedDraws)
        {
            EXPECT_TRUE(context.AbortFrame());
            RenderGraphValidationAccess::Reset(graph);
            FAIL() << "Incomplete indexed proxy graph or draw stream";
        }
        const bool adopted = context.AdoptRenderGraphExecution(RenderGraphValidationAccess::TakeExecution(graph));
        if (!adopted)
            EXPECT_TRUE(context.AbortFrame());
        RenderGraphValidationAccess::Reset(graph);
        ASSERT_TRUE(adopted);
        const auto done = context.EndFrame();
        ASSERT_EQ(done.domain, GPUQueueDomain::Graphics);
        ASSERT_GT(done.value, 0u);
        ASSERT_EQ(context.Present(), RHIPresentResult::NotPresented);
        ASSERT_TRUE(context.DrainForShutdown());
        std::vector<float> depth(RVX_PIXELS);
        std::vector<Motion> motion(RVX_PIXELS);
        ASSERT_NO_FATAL_FAILURE(VirtualGeometryNative::ReadBytes(depthCopy, depth));
        ASSERT_NO_FATAL_FAILURE(VirtualGeometryNative::ReadBytes(motionCopy, motion));
        const auto& diagnostics = device.GetNativeValidationDiagnostics();
        ASSERT_TRUE(diagnostics.available && diagnostics.enabled && diagnostics.readComplete);
        ASSERT_EQ(diagnostics.warningCount, 0u);
        ASSERT_EQ(diagnostics.errorCount, 0u);
        ASSERT_EQ(diagnostics.corruptionCount, 0u);
        uint64 triangles = 0;
        for (const auto& draw : draws)
            triangles += draw.indexCount / 3;
        ASSERT_EQ(triangles, expectedTriangles);
        size_t covered = 0, moving = 0;
        for (size_t i = 0; i < RVX_PIXELS; ++i)
        {
            const bool active = motion[i][0] != 0.0f || motion[i][1] != 0.0f;
            if (!(depth[i] >= 0.0f && depth[i] <= 1.0f) || !std::isfinite(motion[i][0]) ||
                !std::isfinite(motion[i][1]) || (depth[i] == 1.0f && active))
                FAIL() << "Invalid proxy depth or velocity at pixel " << i;
            covered += depth[i] < 1.0f;
            moving += active;
        }
        ASSERT_GT(covered, 0u);
        ASSERT_LT(covered, RVX_PIXELS);
        const auto depthHash = Save(output/"depth.d32",depth);
        const auto motionHash = Save(output/"motion.bin",motion);
        std::ofstream out;
        out.exceptions(std::ios::badbit | std::ios::failbit);
        out.open(output/"raster.json", std::ios::binary);
        out.imbue(std::locale::classic());
        out << "{\"schema\":\"RVX.Proxy16.Raster.v1\",\"backend\":\""
            << (device.GetBackendType() == RHIBackendType::DX12 ? "dx12" : "vulkan")
            << "\",\"adapter\":" << std::quoted(device.GetCapabilities().adapterName)
            << ",\"width\":" << RVX_WIDTH << ",\"height\":" << RVX_HEIGHT
            << ",\"depthFormat\":\"D32_FLOAT\",\"motionFormat\":\"RG32_FLOAT\",\"indexType\":\""
            << (geometry.narrow ? "R16_UINT" : "R32_UINT") << "\",\"draws\":" << draws.size()
            << ",\"triangles\":" << triangles << ",\"blocks\":" << geometry.blocks.size()
            << ",\"instances\":" << geometry.instances.size() << ",\"covered\":" << covered
            << ",\"motionPixels\":" << moving << ",\"completion\":" << done.value
            << ",\"depthSha256\":\"" << depthHash << "\",\"motionSha256\":\"" << motionHash
            << "\",\"nativeWarningErrorCorruptionCount\":0,\"drawRecords\":[";
        for (size_t i = 0; i < draws.size(); ++i)
        {
            const auto& draw = draws[i];
            out << (i ? "," : "") << "{\"instance\":" << draw.instance << ",\"mesh\":" << draw.mesh
                << ",\"part\":" << draw.part << ",\"indexCount\":" << draw.indexCount << '}';
        }
        out << "]}\n";
        out.close();
    }
}
