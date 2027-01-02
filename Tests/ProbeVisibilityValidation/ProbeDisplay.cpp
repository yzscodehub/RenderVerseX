#include "ProbeDisplay.h"

#include "Render/Context/RenderContext.h"
#include "ShaderCompiler/ShaderCompiler.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace RVX::Test
{
    namespace
    {
        constexpr uint32 RVX_PATCH_RECORD_STRIDE = 4 * sizeof(float32);
        constexpr uint64 RVX_PATCH_BYTES = 17 * 17 * RVX_PATCH_RECORD_STRIDE;

        struct DisplayData
        {
            RGBufferHandle resolved;
            RGTextureHandle target;
        };
    }

    void ProbeDisplay::Initialize(RenderContext& context)
    {
        ASSERT_FALSE(m_pipeline);
        auto* const device = context.GetDevice();
        auto* const swapChain = context.GetSwapChain();
        ASSERT_NE(device, nullptr);
        ASSERT_EQ(device->GetBackendType(), RHIBackendType::DX12);
        ASSERT_NE(swapChain, nullptr);
        m_format = swapChain->GetFormat();
        ASSERT_NE(m_format, RHIFormat::Unknown);

        const std::string path = (std::filesystem::path(RVX_SOURCE_DIR) /
                                  "Tests/ProbeVisibilityValidation/ProbeDisplay.hlsl").string();
        std::ifstream input(path, std::ios::binary);
        ASSERT_TRUE(input) << path;
        const std::string source{
            std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
        ASSERT_FALSE(source.empty());
        auto compiler = CreateShaderCompiler();
        ASSERT_TRUE(compiler);

        const auto compile = [&](RHIShaderStage stage, const char* entry, const char* profile) -> RHIShaderRef
        {
            ShaderCompileOptions options;
            options.stage = stage;
            options.entryPoint = entry;
            options.sourceCode = source.c_str();
            options.sourcePath = path.c_str();
            options.targetProfile = profile;
            options.targetBackend = RHIBackendType::DX12;
            const auto result = compiler->Compile(options);
            if (!result.success)
            {
                ADD_FAILURE() << entry << "\n" << result.errorMessage;
                return {};
            }

            RHIShaderDesc desc;
            desc.stage = stage;
            desc.entryPoint = entry;
            desc.bytecode = result.bytecode.data();
            desc.bytecodeSize = result.bytecode.size();
            return device->CreateShader(desc);
        };
        const auto vertex = compile(RHIShaderStage::Vertex, "ProbeDisplayVS", "vs_6_0");
        const auto pixel = compile(RHIShaderStage::Pixel, "ProbeDisplayPS", "ps_6_0");
        ASSERT_TRUE(vertex);
        ASSERT_TRUE(pixel);

        RHIDescriptorSetLayoutDesc descriptors;
        descriptors.AddBinding(0, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
        m_descriptorLayout = device->CreateDescriptorSetLayout(descriptors);
        ASSERT_TRUE(m_descriptorLayout);

        RHIPipelineLayoutDesc pipelineLayout;
        pipelineLayout.setLayouts = {m_descriptorLayout.Get()};
        m_pipelineLayout = device->CreatePipelineLayout(pipelineLayout);
        ASSERT_TRUE(m_pipelineLayout);

        RHIGraphicsPipelineDesc desc;
        desc.debugName = "ProbeDisplay";
        desc.vertexShader = vertex.Get();
        desc.pixelShader = pixel.Get();
        desc.pipelineLayout = m_pipelineLayout.Get();
        desc.rasterizerState = RHIRasterizerState::NoCull();
        desc.depthStencilState = RHIDepthStencilState::Disabled();
        desc.depthStencilFormat = RHIFormat::Unknown;
        desc.renderTargetFormats[0] = m_format;
        m_pipeline = device->CreateGraphicsPipeline(desc);
        ASSERT_TRUE(m_pipeline);
    }

    void ProbeDisplay::Record(RenderGraph& graph, RenderContext& context, RGBufferHandle resolved)
    {
        ASSERT_TRUE(m_pipeline);
        ASSERT_TRUE(m_pipelineLayout);
        ASSERT_TRUE(m_descriptorLayout);
        auto* const device = context.GetDevice();
        ASSERT_NE(device, nullptr);

        const auto* const desc = graph.GetBufferDesc(resolved);
        ASSERT_NE(desc, nullptr);
        ASSERT_EQ(desc->stride, RVX_PATCH_RECORD_STRIDE);
        ASSERT_GE(desc->size, RVX_PATCH_BYTES);

        RHITextureRef backBuffer(context.GetCurrentBackBuffer());
        RHITextureViewRef view(context.GetCurrentBackBufferView());
        ASSERT_TRUE(backBuffer);
        ASSERT_TRUE(view);
        ASSERT_EQ(view->GetTexture(), backBuffer.Get());
        ASSERT_EQ(view->GetFormat(), m_format);
        const auto width = backBuffer->GetWidth();
        const auto height = backBuffer->GetHeight();
        ASSERT_GT(width, 0U);
        ASSERT_GT(height, 0U);
        const auto target = graph.ImportTexture(backBuffer, RHIResourceState::Present);
        ASSERT_TRUE(target.IsValid());
        graph.SetExportState(target, RHIResourceState::Present);

        graph.AddPass<DisplayData>("ProbeDisplay", RenderGraphPassType::Graphics,
            [resolved, target](RenderGraphBuilder& builder, DisplayData& data)
            {
                data.resolved = builder.Read(resolved, RHIResourceState::ShaderResource, RHIShaderStage::Pixel);
                data.target = builder.Write(target, RHIResourceState::RenderTarget, RHIDiscardIntent::Discard);
            },
            [device, width, height, view, pipeline = m_pipeline, layout = m_pipelineLayout,
             descriptors = m_descriptorLayout](const DisplayData& data, RenderGraphPassContext& pass)
            {
                auto* const buffer = pass.GetBuffer(data.resolved);
                auto* const texture = pass.GetTexture(data.target);
                if (!buffer || !texture || texture != view->GetTexture())
                {
                    pass.MarkExecutionFailed("Probe display resource bindings are unavailable");
                    return;
                }

                RHIDescriptorSetDesc setDesc;
                setDesc.SetLayout(descriptors.Get()).BindBuffer(0, buffer, 0, RVX_PATCH_BYTES);
                const auto set = device->CreateDescriptorSet(setDesc);
                if (!set || !set->IsReadyForBinding(descriptors.Get()) ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(set)) ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(pipeline)) ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(layout)) ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(descriptors)) ||
                    !pass.RetainSubmissionResource(Ref<RefCounted>(view)))
                {
                    pass.MarkExecutionFailed("Probe display could not retain its draw resources");
                    return;
                }

                auto& commands = pass.Commands();
                RHIRenderPassDesc draw;
                draw.AddColorAttachment(view.Get(), RHILoadOp::Clear, RHIStoreOp::Store,
                    {0.0f, 0.0f, 0.0f, 1.0f});
                commands.BeginRenderPass(draw);
                commands.SetPipeline(pipeline.Get());
                commands.SetDescriptorSet(0, set.Get());
                commands.SetViewport({0.0f, 0.0f, static_cast<float32>(width), static_cast<float32>(height)});
                commands.SetScissor({0, 0, width, height});
                commands.Draw(3, 1, 0, 0);
                commands.EndRenderPass();
            });
    }
}
