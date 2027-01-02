#pragma once

#include "Audit.h"
#include "ClipRepair.h"
#include "FastFit.h"
#include "ResolveShader.h"
#include "Timing.h"

#include "Common/VirtualGeometryNative.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace RVX::Test::Visibility
{
    namespace Native = RVX::Test::VirtualGeometryNative;

    inline constexpr uint32 RVX_WIDTH = 2560;
    inline constexpr uint32 RVX_HEIGHT = 1440;
    inline constexpr size_t RVX_PIXELS = size_t(RVX_WIDTH) * RVX_HEIGHT;

    enum class Interpolation : uint8
    {
        Analytic,
        Grid,
        Corrected
    };

    enum class TimingMode : uint8
    {
        Off,
        Full,
        Covered
    };

    enum class FitMode : uint8
    {
        Exhaustive,
        Estimated
    };

    // Only zero, the entire background word, can reuse the attachment clear.
    // Unknown high bits must still reach the normal decoder and be rejected.
    inline constexpr const char* RVX_COVERED_RESOLVE = R"(
        Attachments PSCovered(float4 position : SV_Position)
        {
            if (VisibilityIDs.Load(int3(uint2(position.xy), 0)) == 0u)
                discard;
            return PSResolve(position);
        }
    )";

    inline RHIShaderStage SourceStages(Stage stage, Interpolation policy)
    {
        if (stage == Stage::Resolve)
            return RHIShaderStage::Pixel;
        if (stage == Stage::Visibility && policy == Interpolation::Corrected)
            return RHIShaderStage::Vertex | RHIShaderStage::Pixel;
        return RHIShaderStage::Vertex;
    }

    struct Program
    {
        RHIDescriptorSetLayoutRef bindings;
        RHIPipelineLayoutRef layout;
        RHIPipelineRef pipeline;
    };

    // The reference attributes and the resolve never share a render target.
    // Resolve may read only the visibility ID and the immutable source streams.
    struct Target
    {
        RGTextureHandle texture;
        RHITextureRef allocation;
        RHIBufferRef readback;
        RHIFormat format = RHIFormat::Unknown;
        uint32 pixelBytes = 0;
    };

    inline constexpr std::array<RHIFormat, 4> RVX_ATTRIBUTES{
        RHIFormat::RG32_UINT, RHIFormat::RGBA32_FLOAT, RHIFormat::RGBA32_FLOAT, RHIFormat::RGBA32_FLOAT};

    struct Targets
    {
        std::array<Target, 4> reference;
        Target referenceDepth;
        Target visible;
        Target visibleDepth;
        std::array<Target, 4> resolved;
    };

    inline void MakeTarget(RenderGraph& graph, IRHIDevice& device, Target& target, RHIFormat format,
                           const char* name, bool persistent)
    {
        if (target.allocation)
        {
            ASSERT_TRUE(persistent && target.readback && target.format == format);
            target.texture = graph.ImportTexture(target.allocation, RHIResourceState::CopySource);
            ASSERT_TRUE(target.texture.IsValid());
            return;
        }
        const bool depth = format == RHIFormat::D32_FLOAT;
        auto desc = depth ? RHITextureDesc::DepthStencil(RVX_WIDTH, RVX_HEIGHT, format)
                          : RHITextureDesc::RenderTarget(RVX_WIDTH, RVX_HEIGHT, format);
        desc.usage = desc.usage | RHITextureUsage::CopySrc;
        if (format == RHIFormat::R32_UINT)
            desc.usage = desc.usage | RHITextureUsage::ShaderResource;
        desc.optimizedClearValue = depth ? RHIOptimizedClearValue::DepthStencil({1.0f, 0})
                                         : RHIOptimizedClearValue::Color({0, 0, 0, 0});
        desc.debugName = name;
        target.format = format;
        if (persistent)
        {
            target.allocation = device.CreateTexture(desc);
            ASSERT_TRUE(target.allocation);
            // No prior graph has initialized or exported this image.
            target.texture = graph.ImportTexture(target.allocation, RHIResourceState::Undefined);
        }
        else
            target.texture = graph.CreateTexture(desc);
        target.pixelBytes = format == RHIFormat::RGBA32_FLOAT ? 16u : format == RHIFormat::RG32_UINT ? 8u : 4u;
        target.readback = Native::Readback(device, RVX_PIXELS * target.pixelBytes, name);
        ASSERT_TRUE(target.texture.IsValid() && target.readback);
    }

    inline void MakeProgram(IRHIDevice& device, IShaderCompiler& compiler, Program& program, Stage stage,
                            Interpolation policy, TimingMode mode, FitMode fit, bool repair = false)
    {
        const bool full = stage == Stage::Resolve;
        const bool idsOnly = stage == Stage::Visibility;
        const auto* vsEntry = full ? "VSFullScreen" : idsOnly ? "VSVisibility" : "VSReference";
        const bool covered = full && mode == TimingMode::Covered;
        const auto* psEntry = repair ? "PSClipRepair" : covered ? "PSCovered" :
                              full ? "PSResolve" : idsOnly ? "PSVisibility" : "PSReference";
        const std::string shader = std::string(device.GetBackendType() == RHIBackendType::Vulkan
            ? "#define RVX_VB_Y_SIGN 1.0\n" : "#define RVX_VB_Y_SIGN -1.0\n") +
            (full && policy != Interpolation::Analytic ? "#define RVX_VB_SNAP 1\n" : "#define RVX_VB_SNAP 0\n") +
            (stage != Stage::Reference && policy == Interpolation::Corrected
                ? "#define RVX_VB_CORRECT 1\n" : "#define RVX_VB_CORRECT 0\n") + RVX_SOURCE +
            (covered ? RVX_COVERED_RESOLVE : "");
        const auto vs = Native::CompileShader(device, compiler, RHIShaderStage::Vertex, shader.c_str(),
                                               vsEntry, "vs_6_0", "VisibilityVertex.hlsl");
        // Do not recompile the vertex, forward reference or resolve shaders
        // with the trial code. Only specialize the triangle-ID pixel shader.
        std::string pixelSource = shader;
        if (repair)
        {
            ASSERT_EQ(stage, Stage::Reference);
            pixelSource += RVX_CLIP_REPAIR;
        }
        if (fit == FitMode::Estimated && idsOnly)
        {
            ASSERT_EQ(policy, Interpolation::Corrected);
            ASSERT_TRUE(TryInsertFastFit(pixelSource));
            ASSERT_NE(pixelSource, shader);
        }
        const auto ps = Native::CompileShader(device, compiler, RHIShaderStage::Pixel, pixelSource.c_str(),
                                               psEntry, "ps_6_0", "VisibilityPixel.hlsl");
        ASSERT_TRUE(vs && ps);
        RHIDescriptorSetLayoutDesc layout;
        for (uint32 slot = 0; slot < 3; ++slot)
            layout.AddBinding(slot, RHIBindingType::ShaderResourceBuffer, SourceStages(stage,policy));
        if (full || repair)
            layout.AddBinding(3, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
        program.bindings = device.CreateDescriptorSetLayout(layout);
        ASSERT_TRUE(program.bindings);
        RHIPipelineLayoutDesc pipelineLayout;
        pipelineLayout.setLayouts = {program.bindings.Get()};
        program.layout = device.CreatePipelineLayout(pipelineLayout);
        ASSERT_TRUE(program.layout);
        RHIGraphicsPipelineDesc desc;
        desc.vertexShader = vs.Get();
        desc.pixelShader = ps.Get();
        desc.pipelineLayout = program.layout.Get();
        desc.rasterizerState = RHIRasterizerState::NoCull();
        desc.depthStencilState = full || repair ? RHIDepthStencilState::Disabled() : RHIDepthStencilState::Default();
        desc.depthStencilFormat = full || repair ? RHIFormat::Unknown : RHIFormat::D32_FLOAT;
        desc.numRenderTargets = idsOnly ? 1u : 4u;
        if (idsOnly)
            desc.renderTargetFormats[0] = RHIFormat::R32_UINT;
        else
            std::copy(RVX_ATTRIBUTES.begin(), RVX_ATTRIBUTES.end(), desc.renderTargetFormats);
        desc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
        desc.debugName = psEntry;
        program.pipeline = device.CreateGraphicsPipeline(desc);
        ASSERT_TRUE(program.pipeline);
    }

    inline void AddRaster(RenderGraph& graph, IRHIDevice& device, Stage stage, const Program& program,
                          const std::array<RGBufferHandle, 3>& inputs, const Targets& targets, uint32 vertices,
                          Interpolation policy, Timing* timing, ClipRepair* repair = nullptr)
    {
        struct Raster
        {
            std::array<RGBufferHandle, 3> inputs{};
            std::array<RGTextureViewHandle, 4> colors{};
            RGTextureViewHandle depth;
            RGTextureViewHandle visibility;
            RGBufferHandle corners;
        };
        const bool full = stage == Stage::Resolve;
        const bool idsOnly = stage == Stage::Visibility;
        const uint32 count = idsOnly ? 1u : 4u;
        const char* name = repair ? "RepairClippedAttributes" :
                           full ? "ResolveAttributes" : idsOnly ? "RasterVisibility" : "ForwardAttributes";
        RGBufferHandle corners;
        if (repair)
        {
            corners = graph.ImportBuffer(repair->indices, RHIResourceState::IndexBuffer);
            ASSERT_TRUE(corners.IsValid());
        }
        graph.AddPass<Raster>(name, RenderGraphPassType::Graphics,
            [&, repair, corners, count, full, idsOnly, timing, stage, policy](RenderGraphBuilder& builder, Raster& data)
            {
                // The graph may otherwise interleave the independent forward
                // pass between visibility and resolve. Order the trials by
                // preparing the previous path's first attachment for readback.
                // Neither shader receives this additional graph dependency.
                if (timing && !full && timing->VisibilityFirst() != idsOnly)
                {
                    const auto predecessor = idsOnly ? targets.reference[0].texture : targets.resolved[0].texture;
                    builder.Read(predecessor, RHIResourceState::CopySource);
                }
                for (uint32 i = 0; i < inputs.size(); ++i)
                    data.inputs[i] = builder.Read(inputs[i], RHIResourceState::ShaderResource,
                                                  SourceStages(stage,policy));
                if (repair)
                    data.corners = builder.Read(corners, RHIResourceState::IndexBuffer);
                for (uint32 i = 0; i < count; ++i)
                {
                    const auto& target = idsOnly ? targets.visible :
                                         (full || repair) ? targets.resolved[i] : targets.reference[i];
                    RHITextureViewDesc rtv;
                    rtv.format = target.format;
                    rtv.type = RHITextureViewType::RenderTarget;
                    const auto view = builder.CreateTextureView(target.texture, rtv);
                    const auto access = MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel,
                        repair ? RHIDiscardIntent::Preserve : RHIDiscardIntent::Discard);
                    data.colors[i] = repair ? builder.ReadWrite(view, access) : builder.Write(view, access);
                }
                if (full || repair)
                {
                    RHITextureViewDesc srv;
                    srv.type = RHITextureViewType::ShaderResource;
                    srv.format = RHIFormat::R32_UINT;
                    data.visibility = builder.Read(builder.CreateTextureView(targets.visible.texture, srv),
                        MakeRGAccessDesc(RHIResourceState::ShaderResource, RHIShaderStage::Pixel));
                }
                else
                {
                    RHITextureViewDesc dsv;
                    dsv.format = RHIFormat::D32_FLOAT;
                    dsv.type = RHITextureViewType::DepthStencil;
                    dsv.subresourceRange.aspect = RHITextureAspect::Depth;
                    const auto z = idsOnly ? targets.visibleDepth.texture : targets.referenceDepth.texture;
                    data.depth = builder.Write(builder.CreateTextureView(z, dsv),
                        MakeRGAccessDesc(RHIResourceState::DepthWrite, RHIShaderStage::Pixel, RHIDiscardIntent::Discard));
                }
            },
            [&device, &program, full, count, vertices, timing, stage, repair](const Raster& data, RenderGraphPassContext& pass)
            {
                RHIDescriptorSetDesc bindings;
                bindings.SetLayout(program.bindings.Get());
                for (uint32 i = 0; i < data.inputs.size(); ++i)
                {
                    auto* buffer = pass.GetBuffer(data.inputs[i]);
                    if (!buffer)
                    {
                        pass.MarkExecutionFailed("Missing visibility source stream");
                        return;
                    }
                    bindings.BindBuffer(i, buffer);
                }
                RHIRenderPassDesc raster;
                for (uint32 i = 0; i < count; ++i)
                {
                    auto* view = pass.GetTextureView(data.colors[i]);
                    if (!view)
                    {
                        pass.MarkExecutionFailed("Missing visibility color attachment");
                        return;
                    }
                    raster.AddColorAttachment(view, repair ? RHILoadOp::Load : RHILoadOp::Clear,
                                              RHIStoreOp::Store, {0, 0, 0, 0});
                }
                auto* special = pass.GetTextureView(full || repair ? data.visibility : data.depth);
                if (!special)
                {
                    pass.MarkExecutionFailed("Missing triangle ID or depth attachment");
                    return;
                }
                if (full || repair)
                    bindings.BindTexture(3, special);
                else
                    raster.SetDepthStencil(special, RHILoadOp::Clear, RHIStoreOp::Store, 1.0f);
                if (repair && (pass.GetBuffer(data.corners) != repair->indices.Get() ||
                               !pass.RetainSubmissionResource(Ref<RefCounted>(repair->indices))))
                {
                    pass.MarkExecutionFailed("Unavailable clip repair indices");
                    return;
                }
                auto set = device.CreateDescriptorSet(bindings);
                if (!set || !set->IsReadyForBinding(program.bindings.Get()) ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(program.bindings)) ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(program.layout)) ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(program.pipeline)) ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(set)))
                {
                    pass.MarkExecutionFailed("Invalid visibility bindings");
                    return;
                }
                raster.SetRenderArea(0, 0, RVX_WIDTH, RVX_HEIGHT);
                auto& commands = pass.Commands();
                if (timing && !timing->Mark(pass, stage, false))
                    return;
                commands.BeginRenderPass(raster);
                commands.SetViewport({0.0f, 0.0f, float32(RVX_WIDTH), float32(RVX_HEIGHT), 0.0f, 1.0f});
                commands.SetScissor({0, 0, RVX_WIDTH, RVX_HEIGHT});
                commands.SetPipeline(program.pipeline.Get());
                commands.SetDescriptorSet(0, set.Get());
                if (repair)
                {
                    commands.SetIndexBuffer(repair->indices.Get(), RHIFormat::R32_UINT);
                    commands.DrawIndexed(repair->indexCount, 1, 0, 0, 0);
                    ++repair->recordedDraws;
                }
                else
                    commands.Draw(full ? 3u : vertices, 1, 0, 0);
                commands.EndRenderPass();
                if (timing)
                    timing->Mark(pass, stage, true);
            });
    }

    inline void CopyAttachments(RenderGraph& graph, const Targets& targets, Timing* timing, bool full)
    {
        const std::array<const Target*, 11> all{
            &targets.reference[0], &targets.reference[1], &targets.reference[2], &targets.reference[3],
            &targets.referenceDepth, &targets.visible, &targets.visibleDepth,
            &targets.resolved[0], &targets.resolved[1], &targets.resolved[2], &targets.resolved[3]};
        struct Copy
        {
            RGTextureHandle source;
            RGBufferHandle destination;
            uint32 bytes;
            bool depth;
        };
        struct Batch
        {
            std::array<Copy, 11> items{};
            RGBufferHandle timestamps;
        };
        Batch batch{};
        if (timing)
            batch.timestamps = graph.ImportBuffer(timing->Results(), RHIResourceState::CopyDest);
        for (size_t i = 0; i < all.size(); ++i)
        {
            batch.items[i] = {all[i]->texture, graph.ImportBuffer(all[i]->readback, RHIResourceState::CopyDest),
                              all[i]->pixelBytes, all[i]->format == RHIFormat::D32_FLOAT};
        }
        graph.AddPass<Batch>("ReadVisibilityData", RenderGraphPassType::Copy,
            [&](RenderGraphBuilder& builder, Batch& data)
            {
                data = batch;
                if (timing)
                {
                    data.timestamps = builder.Write(data.timestamps, RHIResourceState::CopyDest);
                    builder.SetExportState(data.timestamps, RHIResourceState::CopyDest);
                }
                for (auto& item : data.items)
                {
                    item.source = builder.Read(item.source, RHIResourceState::CopySource);
                    if (timing)
                        builder.SetExportState(item.source, RHIResourceState::CopySource);
                    item.destination = builder.Write(item.destination, RHIResourceState::CopyDest);
                    builder.SetExportState(item.destination, RHIResourceState::CopyDest);
                }
            },
            [timing, full](const Batch& data, RenderGraphPassContext& pass)
            {
                if (timing && !timing->Resolve(pass, data.timestamps))
                    return;
                for (const auto& item : data.items)
                {
                    auto* src = pass.GetTexture(item.source);
                    auto* dst = pass.GetBuffer(item.destination);
                    if (!src || !dst)
                    {
                        pass.MarkExecutionFailed("Incomplete visibility readback");
                        return;
                    }
                    RHIBufferTextureCopyDesc copy;
                    copy.bufferRowPitch = RVX_WIDTH * item.bytes;
                    const bool whole = full || item.depth;
                    copy.bufferImageHeight = whole ? RVX_HEIGHT : 1u;
                    copy.textureRegion = {0, 0, whole ? RVX_WIDTH : 1u, whole ? RVX_HEIGHT : 1u};
                    pass.Commands().CopyTextureToBuffer(src, dst, copy);
                }
            });
    }

    inline void ReadSurface(const std::array<Target, 4>& targets, SurfaceData& data)
    {
        data.ids.resize(RVX_PIXELS);
        data.normalU.resize(RVX_PIXELS);
        data.velocityV.resize(RVX_PIXELS);
        data.gradients.resize(RVX_PIXELS);
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(targets[0].readback, data.ids));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(targets[1].readback, data.normalU));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(targets[2].readback, data.velocityV));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(targets[3].readback, data.gradients));
    }

    inline void Validate(const RHINativeValidationDiagnostics& d)
    {
        EXPECT_TRUE(d.available && d.enabled && d.readComplete);
        EXPECT_EQ(d.warningCount, 0u);
        EXPECT_EQ(d.errorCount, 0u);
        EXPECT_EQ(d.corruptionCount, 0u);
    }

    inline void Record(RenderContext& context, const Native::Workload& work, const std::filesystem::path& output,
                       Interpolation policy, TimingMode mode, FitMode fit, ClipRepair* repair)
    {
        const bool timed = mode != TimingMode::Off;
        struct Vertex
        {
            Native::Position position;
            Native::SurfaceVertex surface;
        };
        static_assert(sizeof(Vertex) == 36 && offsetof(Vertex, surface) == 12);
        ASSERT_EQ(work.surfaces.size(), work.positions.size());
        ASSERT_TRUE(Native::ValidSurfaceTriangles(work.original, work.surfaces));
        ASSERT_FALSE(work.original.empty());
        if (policy == Interpolation::Corrected)
            ASSERT_LE(work.original.size()/3, 0x003fffffu);
        ASSERT_LE(work.original.size(), (std::numeric_limits<uint32>::max)());
        std::vector<Vertex> vertices(work.positions.size());
        for (size_t i = 0; i < vertices.size(); ++i)
            vertices[i] = {work.positions[i], work.surfaces[i]};
        std::array<float, 32> camera{};
        std::copy(work.clipRows.begin(), work.clipRows.end(), camera.begin());
        std::copy(work.previousClipRows.begin(), work.previousClipRows.end(), camera.begin()+16);

        auto& device = *context.GetDevice();
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);
        const auto usage = timed ? RHIBufferUsage::CopySrc :
                                   RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
        std::array<RHIBufferRef, 3> streams{
            Native::Upload(device, camera.data(), sizeof(camera), 16u, usage, "VisibilityCamera"),
            Native::Upload(device, vertices.data(), vertices.size()*sizeof(Vertex), 4u, usage, "VisibilityVertices"),
            Native::Upload(device, work.original.data(), work.original.size()*sizeof(uint32), 4u, usage, "VisibilityIndices")};
        Targets targets;
        Timing timings;
        if (timed)
        {
            ASSERT_EQ(policy, Interpolation::Corrected);
            ASSERT_NO_FATAL_FAILURE(UploadResidentStreams(context, streams));
            ASSERT_NO_FATAL_FAILURE(timings.Initialize(device));
        }
        std::array<Program, 3> programs;
        for (Stage stage : {Stage::Reference, Stage::Visibility, Stage::Resolve})
        {
            auto& program = programs[static_cast<size_t>(stage)];
            ASSERT_NO_FATAL_FAILURE(MakeProgram(device, *compiler, program, stage, policy, mode, fit));
        }
        Program repairProgram;
        if (repair)
        {
            const auto corners = ClipCorners(work);
            repair->indexCount = static_cast<uint32>(corners.size());
            if (!corners.empty())
            {
                repair->indices = Native::Upload(device, corners.data(), corners.size()*sizeof(uint32), sizeof(uint32),
                                                 RHIBufferUsage::Index, "VisibilityClipCorners");
                ASSERT_TRUE(repair->indices);
                ASSERT_NO_FATAL_FAILURE(MakeProgram(device, *compiler, repairProgram, Stage::Reference,
                                                    policy, mode, fit, true));
            }
        }
        const bool patch = repair && repair->indexCount != 0;
        const uint32 frames = timed ? Timing::RVX_FRAMES : 1u;
        for (uint32 tick = 1; tick <= frames; ++tick)
        {
            SCOPED_TRACE(tick);
            if (timed)
                ASSERT_NO_FATAL_FAILURE(timings.Begin(tick));
            RenderGraph graph;
            RenderGraphValidationAccess::SetDevice(graph, &device);
            std::array<RGBufferHandle, 3> inputs{};
            for (size_t i = 0; i < streams.size(); ++i)
            {
                ASSERT_TRUE(streams[i]);
                inputs[i] = graph.ImportBuffer(streams[i], RHIResourceState::ShaderResource);
            }
            for (size_t i = 0; i < RVX_ATTRIBUTES.size(); ++i)
            {
                ASSERT_NO_FATAL_FAILURE(MakeTarget(graph, device, targets.reference[i], RVX_ATTRIBUTES[i], "Direct", timed));
                ASSERT_NO_FATAL_FAILURE(MakeTarget(graph, device, targets.resolved[i], RVX_ATTRIBUTES[i], "Resolved", timed));
            }
            ASSERT_NO_FATAL_FAILURE(MakeTarget(graph, device, targets.visible, RHIFormat::R32_UINT, "TriangleID", timed));
            ASSERT_NO_FATAL_FAILURE(MakeTarget(graph, device, targets.referenceDepth, RHIFormat::D32_FLOAT, "DirectZ", timed));
            ASSERT_NO_FATAL_FAILURE(MakeTarget(graph, device, targets.visibleDepth, RHIFormat::D32_FLOAT, "VisibilityZ", timed));
            const bool first = timed && timings.VisibilityFirst();
            const auto add = [&](Stage stage) {
                AddRaster(graph, device, stage, programs[static_cast<size_t>(stage)], inputs, targets,
                          static_cast<uint32>(work.original.size()), policy, timed ? &timings : nullptr);
            };
            if (!first)
                add(Stage::Reference);
            add(Stage::Visibility);
            add(Stage::Resolve);
            if (first)
                add(Stage::Reference);
            if (patch)
            {
                ASSERT_NO_FATAL_FAILURE(AddRaster(graph, device, Stage::Reference, repairProgram, inputs, targets,
                                                  repair->indexCount, policy, nullptr, repair));
            }
            CopyAttachments(graph, targets, timed ? &timings : nullptr, tick == frames);
            RenderGraphCompileOptions options;
            options.queuePolicy = RGQueuePolicy::GraphicsOnly;
            options.capabilities = device.GetCapabilities();
            options.hasCapabilitySnapshot = true;
            RenderGraphValidationAccess::Compile(graph, options);
            ASSERT_TRUE(graph.GetCompileStats().compileValid);
            ASSERT_TRUE(context.BeginFrame());
            RenderGraphValidationAccess::Execute(graph, *context.GetGraphicsContext());
            if (graph.GetRecordedPassCount() != (patch ? 5u : 4u) ||
                !graph.DidPassSucceed(first ? 2 : 0, "ForwardAttributes") ||
                !graph.DidPassSucceed(first ? 0 : 1, "RasterVisibility") ||
                !graph.DidPassSucceed(first ? 1 : 2, "ResolveAttributes") ||
                (patch && (!graph.DidPassSucceed(3, "RepairClippedAttributes") || repair->recordedDraws != 1)) ||
                !graph.DidPassSucceed(patch ? 4 : 3, "ReadVisibilityData"))
            {
                for (const auto& pass : graph.GetPassOutcomes())
                    std::cerr << pass.name << " culled=" << pass.culled << " executed=" << pass.executedLastRun
                              << " success=" << pass.semanticExecutionSucceededLastRun
                              << " " << pass.semanticExecutionDiagnostic << '\n';
                EXPECT_TRUE(context.AbortFrame());
                RenderGraphValidationAccess::Reset(graph);
                FAIL() << "Missing visibility pass or resource";
            }
            const bool adopted = context.AdoptRenderGraphExecution(RenderGraphValidationAccess::TakeExecution(graph));
            if (!adopted)
                EXPECT_TRUE(context.AbortFrame());
            ASSERT_TRUE(adopted);
            RenderGraphValidationAccess::Reset(graph);
            const auto done = context.EndFrame();
            ASSERT_EQ(done.domain, GPUQueueDomain::Graphics);
            ASSERT_GT(done.value, 0u);
            ASSERT_EQ(context.Present(), RHIPresentResult::NotPresented);
            ASSERT_TRUE(context.DrainForShutdown());
            if (timed)
                ASSERT_NO_FATAL_FAILURE(timings.Collect(done.value));
        }
        Validate(device.GetNativeValidationDiagnostics());
        SurfaceData reference, resolved;
        std::vector<uint32> ids(RVX_PIXELS);
        std::vector<float> directDepth(RVX_PIXELS), visibleDepth(RVX_PIXELS);
        ASSERT_NO_FATAL_FAILURE(ReadSurface(targets.reference, reference));
        ASSERT_NO_FATAL_FAILURE(ReadSurface(targets.resolved, resolved));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(targets.visible.readback, ids));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(targets.referenceDepth.readback, directDepth));
        ASSERT_NO_FATAL_FAILURE(Native::ReadBytes(targets.visibleDepth.readback, visibleDepth));
        ASSERT_TRUE(std::filesystem::create_directory(output));
        if (policy == Interpolation::Corrected)
        {
            const auto packedHash = AuditDetail::Digest(ids);
            std::vector<uint16> codes(work.original.size()/3+1, 0xffffu);
            size_t corrected = 0, uncertain = 0, clipped = 0, varied = 0;
            std::array<size_t, 4> bad{};
            for (size_t i = 0; i < ids.size(); ++i)
            {
                auto& word = ids[i];
                const uint32 code = word>>22;
                word &= 0x003fffffu;
                if (word == 0)
                {
                    if (code != 0)
                        FAIL() << "Nonempty background correction";
                    continue;
                }
                if (word >= codes.size() || code > 730u)
                    FAIL() << "Out-of-layout visibility word";
                corrected += code > 0 && code < 729;
                uncertain += code == 729;
                clipped += code == 730;
                const auto errors = AuditDetail::Difference(reference, resolved, i);
                for (size_t metric = 0; metric < errors.size(); ++metric)
                {
                    if (!std::isfinite(errors[metric]) || errors[metric] > AuditDetail::Limits[metric])
                    {
                        ++bad[code == 0 ? 0u : code < 729 ? 1u : code == 729 ? 2u : 3u];
                        break;
                    }
                }
                if (codes[word] == 0xffffu)
                    codes[word] = static_cast<uint16>(code);
                else if (codes[word] != code && codes[word] != 0xfffeu)
                {
                    codes[word] = 0xfffeu;
                    ++varied;
                }
            }
            Audit(work, reference, resolved, ids, directDepth, visibleDepth, output);
            std::ofstream file(output/"grid.json");
            file << "{\"packed\":\"" << packedHash << "\",\"corrected\":" << corrected
                 << ",\"uncertain\":" << uncertain << ",\"clipped\":" << clipped
                 << ",\"nonuniformTriangles\":" << varied << ",\"badByCode\":[" << bad[0]
                 << ',' << bad[1] << ',' << bad[2] << ',' << bad[3] << "]}\n";
            file.close();
            ASSERT_TRUE(file);
            if (timed)
                ASSERT_NO_FATAL_FAILURE(timings.Save(output/"timing.csv"));
            return;
        }
        Audit(work, reference, resolved, ids, directDepth, visibleDepth, output);
    }

    inline void Run(RHIBackendType backend, const Native::Workload& work, const std::filesystem::path& output,
                    Interpolation policy, TimingMode mode, FitMode fit, bool repair = false)
    {
        ASSERT_TRUE(!repair || (policy == Interpolation::Corrected && mode == TimingMode::Off &&
                                 fit == FitMode::Exhaustive));
        RenderContext context;
        RenderContextConfig config;
        config.backendType = backend;
        config.enableValidation = true;
        config.allowSoftwareAdapter = false;
        ASSERT_TRUE(context.Initialize(config));
        ASSERT_NE(context.GetDevice(), nullptr);
        ASSERT_EQ(context.GetDevice()->GetBackendType(), backend);
        ASSERT_FALSE(IsSoftwareAdapterName(context.GetDevice()->GetCapabilities().adapterName));
        ClipRepair repairData;
        ASSERT_NO_FATAL_FAILURE(Record(context, work, output, policy, mode, fit, repair ? &repairData : nullptr));
        repairData.indices.Reset();
        context.Shutdown();
        Validate(context.GetShutdownNativeValidationDiagnostics());
        const auto* label = policy == Interpolation::Corrected ? "corrected" :
                            policy == Interpolation::Grid ? "grid256" : "analytic";
        std::cout << "RVX_VISIBILITY_SETUP " << label << '\n';
        if (policy == Interpolation::Corrected)
            std::cout << "RVX_VISIBILITY_FIT " << (fit == FitMode::Estimated ? "estimated" : "exhaustive") << '\n';
        if (mode != TimingMode::Off)
            std::cout << "RVX_VISIBILITY_BACKGROUND " << (mode == TimingMode::Covered ? "discard" : "write") << '\n';
        if (repair)
            std::cout << "RVX_VISIBILITY_REPAIR " << repairData.indexCount/3 << ' ' << repairData.recordedDraws << '\n';
        if (!::testing::Test::HasFailure())
            std::cout << "RVX_VISIBILITY_DONE " << RVX_WIDTH << ' ' << RVX_HEIGHT << ' '
                      << work.original.size()/3 << '\n';
    }
}
