#pragma once

#include "Common/GpuTestUtils.h"
#include "Common/RenderGraphValidationAccess.h"
#include "EngineDevelopmentComposition/EngineDevelopmentComposition.h"
#include "Render/Context/RenderContext.h"
#include "Render/PipelineCache.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <utility>

namespace RVX::Test
{
    inline void RunRenderGraphConstantRangesNative(RHIBackendType backend)
    {
        RenderContextConfig config;
        config.backendType = backend;
        config.enableValidation = true;
        config.allowSoftwareAdapter = NativeAllowsSoftwareAdapter();
        RenderContext context;
        ASSERT_TRUE(context.Initialize(config)) << ToString(backend);
        IRHIDevice* const device = context.GetDevice();
        ASSERT_NE(device, nullptr);
        ASSERT_EQ(device->GetBackendType(), backend);
        const auto& caps = device->GetCapabilities();
        ASSERT_TRUE(config.allowSoftwareAdapter || !IsSoftwareAdapterName(caps.adapterName));
        ASSERT_GT(caps.constantBufferRangeAlignment, 0u);

        const auto shaderDirectory =
            std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
            "Source/Runtime/Render/Shaders";
        auto provider = CreateDevelopmentShaderProgramProviderFactory(shaderDirectory)();
        ASSERT_NE(provider, nullptr);
        PipelineCache cache(*provider);
        ASSERT_TRUE(cache.Initialize(device, shaderDirectory.string())) << cache.GetLastError();
        RHIPipeline* const pipeline = cache.GetTransmissionDepthPyramidPipeline();
        RHIDescriptorSetLayout* const layout = cache.GetOpaqueSceneColorPyramidSetLayout();
        const RHISamplerRef sampler = cache.GetEnvironmentIBLSamplerRef();
        ASSERT_NE(pipeline, nullptr) << cache.GetLastError();
        ASSERT_NE(layout, nullptr);
        ASSERT_TRUE(sampler);
        const auto& bindings = layout->GetEntries();
        const auto constantsBinding = std::find_if(bindings.begin(), bindings.end(),
            [](const RHIBindingLayoutEntry& entry) { return entry.binding == 0; });
        ASSERT_NE(constantsBinding, bindings.end());
        ASSERT_EQ(constantsBinding->type, RHIBindingType::UniformBuffer);
        ASSERT_FALSE(constantsBinding->isDynamic);

        constexpr uint32 Width = 2;
        constexpr uint32 RowPitch = 256;
        constexpr float32 SourceDepth = 0.25f;
        using Constants = std::array<float32, 4>;
        ASSERT_GE(caps.maxConstantBufferRange, sizeof(Constants));

        RHIBufferDesc readbackDesc;
        readbackDesc.size = RowPitch;
        readbackDesc.usage = RHIBufferUsage::CopyDst;
        readbackDesc.memoryType = RHIMemoryType::Readback;
        readbackDesc.debugName = "RenderGraphConstantRangeReadback";
        const auto readback = device->CreateBuffer(readbackDesc);
        ASSERT_TRUE(readback);

        RenderGraph graph;
        RenderGraphValidationAccess::SetDevice(graph, device);
        auto sourceDesc = RHITextureDesc::RenderTarget(Width, 1, RHIFormat::R32_FLOAT);
        sourceDesc.debugName = "RenderGraphConstantRangeSource";
        sourceDesc.usage = sourceDesc.usage | RHITextureUsage::ShaderResource;
        const auto source = graph.CreateTexture(sourceDesc);
        auto targetDesc = RHITextureDesc::RenderTarget(Width, 1, RHIFormat::R32_FLOAT);
        targetDesc.debugName = "RenderGraphConstantRangeTarget";
        targetDesc.usage = targetDesc.usage | RHITextureUsage::CopySrc;
        const auto target = graph.CreateTexture(targetDesc);
        const auto destination = graph.ImportBuffer(readback, RHIResourceState::CopyDest);

        RHITextureViewDesc rtvDesc;
        rtvDesc.format = RHIFormat::R32_FLOAT;
        rtvDesc.type = RHITextureViewType::RenderTarget;
        RHITextureViewDesc srvDesc = rtvDesc;
        srvDesc.type = RHITextureViewType::ShaderResource;

        struct ClearData
        {
            RGTextureViewHandle source;
        };
        graph.AddPass<ClearData>("ClearConstantRangeSource", RenderGraphPassType::Graphics,
            [&](RenderGraphBuilder& builder, ClearData& data)
            {
                data.source = builder.Write(builder.CreateTextureView(source, rtvDesc),
                    MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel,
                        RHIDiscardIntent::Discard));
            },
            [](const ClearData& data, RenderGraphPassContext& pass)
            {
                auto* view = pass.GetTextureView(data.source);
                if (!view)
                {
                    pass.MarkExecutionFailed("Constant range source RTV unavailable");
                    return;
                }
                RHIRenderPassDesc clear;
                clear.AddColorAttachment(view, RHILoadOp::Clear, RHIStoreOp::Store,
                    {SourceDepth, 0.0f, 0.0f, 1.0f});
                pass.Commands().BeginRenderPass(clear);
                pass.Commands().EndRenderPass();
            });

        std::array<RGConstantRange, Width> ranges{};
        struct DrawData
        {
            RGTextureViewHandle source;
            RGTextureViewHandle target;
        };
        graph.AddPass<DrawData>("DrawConstantRanges", RenderGraphPassType::Graphics,
            [&](RenderGraphBuilder& builder, DrawData& data)
            {
                data.source = builder.Read(builder.CreateTextureView(source, srvDesc),
                    MakeRGAccessDesc(RHIResourceState::ShaderResource, RHIShaderStage::Pixel));
                data.target = builder.Write(builder.CreateTextureView(target, rtvDesc),
                    MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel,
                        RHIDiscardIntent::Discard));
            },
            [&](const DrawData& data, RenderGraphPassContext& pass)
            {
                auto* sourceView = pass.GetTextureView(data.source);
                auto* targetView = pass.GetTextureView(data.target);
                if (!sourceView || !targetView)
                {
                    pass.MarkExecutionFailed("Constant range draw views unavailable");
                    return;
                }

                std::array<RHIDescriptorSetRef, Width> sets;
                for (uint32 column = 0; column < Width; ++column)
                {
                    // Full-resolution copy with normal Z for the left pixel and reverse Z
                    // for the right pixel. Both draws sample the same cleared source.
                    const Constants values{1.0f, static_cast<float32>(column), 0.0f, 0.0f};
                    auto& range = ranges[column];
                    range = pass.UploadConstants(
                        *device, values.data(), sizeof(values), "RenderGraphConstantRangeProbe");
                    if (!range)
                    {
                        pass.MarkExecutionFailed("Constant range upload failed");
                        return;
                    }
                    RHIDescriptorSetDesc desc;
                    desc.layout = layout;
                    desc.BindBuffer(0, range.buffer, range.offset, range.size);
                    desc.BindTexture(1, sourceView);
                    desc.BindSampler(2, sampler.Get());
                    sets[column] = device->CreateDescriptorSet(desc);
                    if (!sets[column] || !sets[column]->IsReadyForBinding(layout) ||
                        !pass.RetainSubmissionResource(Ref<RefCounted>(sets[column])))
                    {
                        pass.MarkExecutionFailed("Constant range ordinary descriptor creation failed");
                        return;
                    }
                }

                auto& commands = pass.Commands();
                RHIRenderPassDesc draw;
                draw.AddColorAttachment(targetView, RHILoadOp::Clear, RHIStoreOp::Store,
                    {-1.0f, 0.0f, 0.0f, 1.0f});
                commands.BeginRenderPass(draw);
                commands.SetPipeline(pipeline);
                commands.SetViewport({0.0f, 0.0f, static_cast<float32>(Width), 1.0f, 0.0f, 1.0f});
                for (uint32 column = 0; column < Width; ++column)
                {
                    commands.SetScissor({static_cast<int32>(column), 0, 1, 1});
                    commands.SetDescriptorSet(0, sets[column].Get());
                    commands.Draw(3, 1, 0, 0);
                }
                commands.EndRenderPass();
            });

        struct CopyData
        {
            RGTextureHandle source;
            RGBufferHandle destination;
        };
        graph.AddPass<CopyData>("CopyConstantRangeReadback", RenderGraphPassType::Copy,
            [&](RenderGraphBuilder& builder, CopyData& data)
            {
                data.source = builder.Read(target, RHIResourceState::CopySource);
                data.destination = builder.Write(destination, RHIResourceState::CopyDest);
                builder.SetExportState(destination, RHIResourceState::CopyDest);
            },
            [](const CopyData& data, RenderGraphPassContext& pass)
            {
                auto* texture = pass.GetTexture(data.source);
                auto* buffer = pass.GetBuffer(data.destination);
                if (!texture || !buffer)
                {
                    pass.MarkExecutionFailed("Constant range readback resources unavailable");
                    return;
                }
                RHIBufferTextureCopyDesc copy;
                copy.bufferRowPitch = RowPitch;
                copy.bufferImageHeight = 1;
                copy.textureRegion = {0, 0, Width, 1};
                pass.Commands().CopyTextureToBuffer(texture, buffer, copy);
            });

        RenderGraphCompileOptions options;
        options.queuePolicy = RGQueuePolicy::GraphicsOnly;
        options.capabilities = caps;
        options.hasCapabilitySnapshot = true;
        RenderGraphValidationAccess::Compile(graph, options);
        ASSERT_TRUE(graph.GetCompileStats().compileValid);
        ASSERT_TRUE(context.BeginFrame());
        RenderGraphValidationAccess::Execute(graph, *context.GetGraphicsContext());
        for (const auto& range : ranges)
        {
            EXPECT_TRUE(static_cast<bool>(range));
            EXPECT_EQ(range.offset % caps.constantBufferRangeAlignment, 0u);
            EXPECT_EQ(range.size % caps.constantBufferRangeAlignment, 0u);
            EXPECT_GE(range.size, sizeof(Constants));
            EXPECT_LE(range.size, caps.maxConstantBufferRange);
        }
        EXPECT_EQ(ranges[0].buffer, ranges[1].buffer);
        EXPECT_LE(ranges[0].offset + ranges[0].size, ranges[1].offset);

        const bool adopted = context.AdoptRenderGraphExecution(
            RenderGraphValidationAccess::TakeExecution(graph));
        if (!adopted)
        {
            EXPECT_TRUE(context.AbortFrame());
        }
        ASSERT_TRUE(adopted);
        // The definition drops its recording ownership before any GPU submission.
        // The test only observes raw upload-range addresses and owns no upload buffer.
        RenderGraphValidationAccess::Reset(graph);
        const auto submitted = context.EndFrame();
        ASSERT_NE(submitted.value, 0u);
        ASSERT_TRUE(context.DrainForShutdown());
        const auto* pixels = static_cast<const float32*>(readback->Map());
        ASSERT_NE(pixels, nullptr);
        EXPECT_FLOAT_EQ(pixels[0], SourceDepth);
        EXPECT_FLOAT_EQ(pixels[1], 1.0f - SourceDepth);
        readback->Unmap();

        const auto diagnostics = device->GetNativeValidationDiagnostics();
        EXPECT_TRUE(diagnostics.available);
        EXPECT_TRUE(diagnostics.readComplete);
        EXPECT_EQ(diagnostics.errorCount, 0u);
        EXPECT_EQ(diagnostics.corruptionCount, 0u);
    }
}
