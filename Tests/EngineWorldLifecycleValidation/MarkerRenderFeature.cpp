#include "MarkerRenderFeature.h"

#include "Common/MarkerModule.h"
#include "RHI/RHIDevice.h"
#include "Render/Features/IRenderFeature.h"
#include "Render/Features/RenderFeatureServices.h"
#include "ShaderContracts/ShaderProgramProvider.h"

#include <utility>
#include <vector>

namespace RVX::Test
{
namespace
{
    struct Constants
    {
        Mat4 worldViewProjection{1.0f};
        Vec4 color{1.0f};
    };
    /** Constant buffers come in steps of 256 bytes. */
    constexpr uint64 ConstantsSize = 256;
    static_assert(sizeof(Constants) <= ConstantsSize);

    class MarkerRenderFeature final : public IRenderFeature
    {
    public:
        explicit MarkerRenderFeature(const RenderFeatureServices& services)
            : m_id(services.id), m_device(services.device)
        {
            CreatePipeline(services);
        }

        RenderFeatureDescriptor Describe() const override
        {
            RenderFeatureDescriptor descriptor;
            descriptor.featureId = m_id;
            descriptor.name = "Marker";
            descriptor.phase = RenderFeaturePhase::Translucency;
            descriptor.consumedResources = {
                {PreTranslucencyOutputs::ResourceId, PreTranslucencyOutputs::SchemaVersion}};
            descriptor.optionalRecipes = ToMask(RenderPipelineRecipe::ForwardStandard) |
                ToMask(RenderPipelineRecipe::DeferredQuality) | ToMask(RenderPipelineRecipe::HybridRayTracing);
            descriptor.fallbackPolicy = RenderFeatureFallbackPolicy::Skip;
            return descriptor;
        }

        void Prepare(const RenderFeatureContext& context) override
        {
            m_draws.clear();
            const Mat4& viewProjection = context.viewFamily->views[context.recordingViewOrdinal].viewProjectionMatrix;
            for (const RenderChannelItem<MarkerBox>& item : context.channels.Get<MarkerBox>())
            {
                m_draws.push_back(
                    {.worldViewProjection = viewProjection * item.value.world, .color = item.value.color});
            }
        }

        RenderFeatureReadiness ResolveReadiness() const override
        {
            RenderFeatureReadiness readiness;
            readiness.compiled = true;
            readiness.hardwareSupported = true;
            readiness.implementationSupported = true;
            readiness.pipelineReady = static_cast<bool>(m_pipeline);
            readiness.inputsReady = !m_draws.empty();
            readiness.diagnostic = m_pipeline ? "" : "The marker pipeline is missing";
            return readiness;
        }

        void AddPasses(RenderFeatureGraphBuilder& builder, RenderGraphBlackboard& blackboard) override
        {
            const PreTranslucencyOutputs* scene = blackboard.Require<PreTranslucencyOutputs>(m_id, Describe());
            if (scene == nullptr)
            {
                return;
            }
            struct PassData
            {
                RGTextureViewHandle color;
                RGTextureViewHandle depth;
            };
            static_cast<void>(builder.AddPass<PassData>(
                "Marker", RenderGraphPassType::Graphics,
                [scene = *scene, pipeline = m_pipeline](RenderGraphBuilder& graph, PassData& data)
                {
                    static_cast<void>(graph.RetainSubmissionResource(Ref<RefCounted>(pipeline.Get())));
                    data.color =
                        graph.ReadWrite(graph.CreateTextureView(scene.hdrSceneColor,
                                                                {.format = RHIFormat::RGBA16_FLOAT,
                                                                 .dimension = RHITextureDimension::Texture2D,
                                                                 .type = RHITextureViewType::RenderTarget}),
                                        MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel));
                    RHITextureViewDesc depth{.format = RHIFormat::D32_FLOAT,
                                             .dimension = RHITextureDimension::Texture2D,
                                             .type = RHITextureViewType::DepthStencil};
                    depth.subresourceRange.aspect = RHITextureAspect::Depth;
                    data.depth = graph.Read(graph.CreateTextureView(scene.deviceDepth, depth),
                                            MakeRGAccessDesc(RHIResourceState::DepthRead, RHIShaderStage::Pixel));
                },
                [draws = m_draws, &device = m_device, setLayout = m_setLayout, pipeline = m_pipeline,
                 extent = scene->hdrSceneColorMetadata.extent](const PassData& data, RenderGraphPassContext& context)
                {
                    RHIRenderPassDesc pass;
                    pass.AddColorAttachment(context.GetTextureView(data.color), RHILoadOp::Load, RHIStoreOp::Store);
                    pass.SetDepthStencil(context.GetTextureView(data.depth), RHILoadOp::Load, RHIStoreOp::Store, 1.0f,
                                         0);
                    pass.depthStencilAttachment.readOnly = true;
                    pass.SetRenderArea(0, 0, extent.width, extent.height);
                    RHICommandContext& commands = context.Commands();
                    commands.BeginRenderPass(pass);
                    commands.SetViewport({0.0f, 0.0f, static_cast<float32>(extent.width),
                                          static_cast<float32>(extent.height), 0.0f, 1.0f});
                    commands.SetScissor({0, 0, extent.width, extent.height});
                    commands.SetPipeline(pipeline.Get());
                    for (const Constants& constants : draws)
                    {
                        RHIBufferRef buffer = device.CreateBuffer({.size = ConstantsSize,
                                                                   .usage = RHIBufferUsage::Constant,
                                                                   .memoryType = RHIMemoryType::Upload});
                        RHIDescriptorSetDesc setDesc{.layout = setLayout.Get()};
                        setDesc.BindBuffer(0, buffer.Get());
                        RHIDescriptorSetRef set = device.CreateDescriptorSet(setDesc);
                        if (!set || !buffer->Upload(&constants, 1) ||
                            !context.RetainSubmissionResource(Ref<RefCounted>(buffer.Get())) ||
                            !context.RetainSubmissionResource(Ref<RefCounted>(set.Get())))
                        {
                            break;
                        }
                        commands.SetDescriptorSet(0, set.Get());
                        commands.Draw(36, 1, 0, 0);
                    }
                    commands.EndRenderPass();
                }));
        }

        RenderFeatureExecutionReceipt CollectReceipt() const override { return {.featureId = m_id}; }

    private:
        void CreatePipeline(const RenderFeatureServices& services)
        {
            const auto load = [&services](RHIShaderStage stage, const char* entryPoint)
            {
                return services.shaderPrograms
                    .Load(services.device,
                          {.logicalAssetId = "Tests/EngineWorldLifecycleValidation/Marker.hlsl",
                           .stage = stage,
                           .entryPoint = entryPoint,
                           .backend = services.device.GetBackendType()})
                    .shader;
            };
            m_vertexShader = load(RHIShaderStage::Vertex, "VSMain");
            m_pixelShader = load(RHIShaderStage::Pixel, "PSMain");
            RHIDescriptorSetLayoutDesc setLayout;
            setLayout.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Vertex | RHIShaderStage::Pixel);
            m_setLayout = services.device.CreateDescriptorSetLayout(setLayout);
            m_layout = services.device.CreatePipelineLayout({.setLayouts = {m_setLayout.Get()}});
            if (!m_vertexShader || !m_pixelShader || !m_layout)
            {
                return;
            }
            RHIGraphicsPipelineDesc desc;
            desc.vertexShader = m_vertexShader.Get();
            desc.pixelShader = m_pixelShader.Get();
            desc.pipelineLayout = m_layout.Get();
            desc.rasterizerState = RHIRasterizerState::NoCull();
            desc.depthStencilState = RHIDepthStencilState::ReadOnly();
            desc.depthStencilState.depthCompareOp =
                services.reverseZ ? RHICompareOp::GreaterEqual : RHICompareOp::LessEqual;
            desc.numRenderTargets = 1;
            desc.renderTargetFormats[0] = RHIFormat::RGBA16_FLOAT;
            desc.depthStencilFormat = RHIFormat::D32_FLOAT;
            m_pipeline = services.device.CreateGraphicsPipeline(desc);
        }

        RenderFeatureId m_id;
        IRHIDevice& m_device;
        std::vector<Constants> m_draws;
        RHIShaderRef m_vertexShader;
        RHIShaderRef m_pixelShader;
        RHIDescriptorSetLayoutRef m_setLayout;
        RHIPipelineLayoutRef m_layout;
        RHIPipelineRef m_pipeline;
    };
} // namespace

std::unique_ptr<IRenderFeature> CreateMarkerRenderFeature(const RenderFeatureServices& services)
{
    return std::make_unique<MarkerRenderFeature>(services);
}
} // namespace RVX::Test
