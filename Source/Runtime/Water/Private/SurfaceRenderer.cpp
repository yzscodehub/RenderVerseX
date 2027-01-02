#include "SurfaceRenderer.h"

#include "RHI/RHIDevice.h"
#include "Render/Features/SceneInputs.h"
#include "Render/PipelineCache.h"
#include "Render/Renderer/ViewData.h"
#include "ShaderContracts/ShaderProgramProvider.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace RVX::Water
{
namespace
{
    [[nodiscard]] bool Upload(RHIBuffer& buffer, std::span<const std::byte> bytes)
    {
        RHIMappedWriteAccess access = buffer.MapWriteRange(0, bytes.size());
        if (!access.IsValid())
        {
            return false;
        }
        std::memcpy(access.GetData(), bytes.data(), bytes.size());
        return buffer.CommitMappedWriteRange(std::move(access)).IsPublished();
    }
} // namespace

struct SurfaceRenderer::PassData
{
    RGTextureViewHandle color;
    RGTextureViewHandle reactiveMask;
    RGTextureViewHandle depth;
    SceneInputs inputs;
    std::shared_ptr<const ViewData> view;
    RHIBufferRef constants;
    std::vector<Item> items;
};

SurfaceRenderer::SurfaceRenderer(const RenderFeatureServices& services, Desc desc)
    : m_id(services.id),
      m_device(services.device),
      m_pipelineCache(services.pipelineCache),
      m_reverseZ(services.reverseZ),
      m_desc(std::move(desc))
{
    m_problem = CreatePipeline(services.shaderPrograms);
}

RenderFeatureDescriptor SurfaceRenderer::Describe() const
{
    RenderFeatureDescriptor descriptor;
    descriptor.featureId = m_id;
    descriptor.name = m_desc.name;
    descriptor.phase = RenderFeaturePhase::Translucency;
    descriptor.consumedResources = {{PreTranslucencyOutputs::ResourceId, PreTranslucencyOutputs::SchemaVersion},
                                    {SceneDepthSnapshot::ResourceId, SceneDepthSnapshot::SchemaVersion}};
    descriptor.optionalRecipes = ToMask(RenderPipelineRecipe::ForwardStandard) |
        ToMask(RenderPipelineRecipe::DeferredQuality) | ToMask(RenderPipelineRecipe::HybridRayTracing);
    descriptor.fallbackPolicy = RenderFeatureFallbackPolicy::Skip;
    return descriptor;
}

RenderFeatureReadiness SurfaceRenderer::GetReadiness(bool hasWork) const
{
    RenderFeatureReadiness readiness;
    readiness.compiled = true;
    readiness.hardwareSupported = true;
    readiness.implementationSupported = true;
    readiness.pipelineReady = m_problem.empty();
    readiness.inputsReady = hasWork;
    readiness.diagnostic = m_problem;
    return readiness;
}

void SurfaceRenderer::AddPass(RenderFeatureGraphBuilder& builder, RenderGraphBlackboard& blackboard,
                              std::shared_ptr<const ViewData> view, std::vector<Item> items,
                              const WriteConstants& writeConstants)
{
    const auto* scene = blackboard.Require<PreTranslucencyOutputs>(m_id, Describe());
    const auto* depthSnapshot = blackboard.Require<SceneDepthSnapshot>(m_id, Describe());
    if (scene == nullptr || depthSnapshot == nullptr || !depthSnapshot->available || view == nullptr || items.empty())
    {
        return;
    }
    items.resize(std::min<size_t>(items.size(), MaxItems));

    std::vector<std::byte> bytes(items.size() * ConstantsStride);
    for (size_t i = 0; i < items.size(); ++i)
    {
        writeConstants(i, scene->opaqueSceneColorPyramid.rasterToColorUV,
                       std::span(bytes).subspan(i * ConstantsStride, ConstantsStride));
    }
    RHIBufferRef& constants = m_constants[m_device.GetCurrentFrameIndex() % m_constants.size()];
    if (!constants)
    {
        constants = m_device.CreateBuffer({.size = uint64{MaxItems} * ConstantsStride,
                                           .usage = RHIBufferUsage::Constant,
                                           .memoryType = RHIMemoryType::Upload,
                                           .debugName = m_desc.name});
    }
    if (!constants || !Upload(*constants, bytes))
    {
        return;
    }

    static_cast<void>(builder.AddPass<PassData>(
        m_desc.name, RenderGraphPassType::Graphics,
        [this, &view, &items, &constants, scene = *scene, depthSnapshot = *depthSnapshot](RenderGraphBuilder& graph,
                                                                                          PassData& data)
        {
            data.view = std::move(view);
            data.constants = constants;
            data.items = std::move(items);
            std::vector<RefCounted*> used = {data.constants.Get(), m_setLayout.Get(), m_sampler.Get(),
                                             m_pipeline.Get()};
            for (const Item& item : data.items)
            {
                used.push_back(item.vertices.Get());
                if (item.indices)
                {
                    used.push_back(item.indices.Get());
                }
            }
            for (RefCounted* resource : used)
            {
                static_cast<void>(graph.RetainSubmissionResource(Ref<RefCounted>(resource)));
            }

            const auto makeView = [&graph](RGTextureHandle texture, RHIFormat format, RHITextureViewType type)
            {
                RHITextureViewDesc desc{.format = format, .type = type};
                if (format == RHIFormat::D32_FLOAT)
                {
                    desc.subresourceRange.aspect = RHITextureAspect::Depth;
                }
                return graph.CreateTextureView(texture, desc);
            };
            const RGAccessDesc draw = MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel);
            data.color = graph.ReadWrite(
                makeView(scene.hdrSceneColor, RHIFormat::RGBA16_FLOAT, RHITextureViewType::RenderTarget), draw);
            data.reactiveMask = graph.ReadWrite(
                makeView(scene.reactiveMask, RHIFormat::R8_UNORM, RHITextureViewType::RenderTarget), draw);
            data.depth = graph.Read(
                makeView(scene.deviceDepth, RHIFormat::D32_FLOAT, RHITextureViewType::DepthStencil),
                MakeRGAccessDesc(RHIResourceState::DepthRead, RHIShaderStage::Vertex | RHIShaderStage::Pixel));
            data.inputs.Declare(graph, scene, depthSnapshot, *data.view);
        },
        [this](const PassData& data, RenderGraphPassContext& context) { Draw(data, context); }));
}

void SurfaceRenderer::Draw(const PassData& data, RenderGraphPassContext& context) const
{
    RHITextureView* const color = context.GetTextureView(data.color);
    RHITextureView* const reactiveMask = context.GetTextureView(data.reactiveMask);
    RHITextureView* const depth = context.GetTextureView(data.depth);
    const SceneInputs::Views scene = data.inputs.Resolve(context, m_pipelineCache);
    if (color == nullptr || reactiveMask == nullptr || depth == nullptr || !scene.AreComplete())
    {
        context.MarkExecutionFailed("A liquid did not get its textures");
        return;
    }

    RHIRenderPassDesc pass;
    pass.AddColorAttachment(color, RHILoadOp::Load, RHIStoreOp::Store);
    pass.AddColorAttachment(reactiveMask, RHILoadOp::Load, RHIStoreOp::Store);
    pass.SetDepthStencil(depth, RHILoadOp::Load, RHIStoreOp::Store, 1.0f, 0);
    pass.depthStencilAttachment.readOnly = true;
    pass.SetRenderArea(0, 0, data.view->viewportWidth, data.view->viewportHeight);

    RHICommandContext& commands = context.Commands();
    commands.BeginRenderPass(pass);
    commands.SetViewport(data.view->GetRHIViewport());
    commands.SetScissor(data.view->GetRHIScissor());
    commands.SetPipeline(m_pipeline.Get());
    for (size_t i = 0; i < data.items.size(); ++i)
    {
        const Item& item = data.items[i];
        RHIDescriptorSetDesc setDesc;
        setDesc.SetLayout(m_setLayout.Get())
            .BindBuffer(0, data.constants.Get(), i * ConstantsStride, ConstantsStride)
            .BindTexture(1, scene.color)
            .BindTexture(2, scene.depth)
            .BindSampler(3, m_sampler.Get())
            .BindTexture(4, scene.volumetricLighting)
            .BindBuffer(5, scene.exposure)
            .BindTexture(6, scene.environment);
        RHIDescriptorSetRef set = m_device.CreateDescriptorSet(setDesc);
        if (!set || !context.RetainSubmissionResource(Ref<RefCounted>(set.Get())))
        {
            context.MarkExecutionFailed("A liquid could not bind its textures");
            break;
        }
        commands.SetDescriptorSet(0, set.Get());
        commands.SetVertexBuffer(0, item.vertices.Get());
        if (item.indices)
        {
            commands.SetIndexBuffer(item.indices.Get(), RHIFormat::R32_UINT);
            commands.DrawIndexed(item.count, 1, 0, 0, 0);
        }
        else
        {
            commands.Draw(item.count, 1, 0, 0);
        }
    }
    commands.EndRenderPass();
}

std::string SurfaceRenderer::CreatePipeline(IShaderProgramProvider& shaderPrograms)
{
    constexpr RHIShaderStage Pixel = RHIShaderStage::Pixel;
    RHIDescriptorSetLayoutDesc setLayout;
    setLayout.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Vertex | Pixel);
    setLayout.AddBinding(1, RHIBindingType::SampledTexture, Pixel);
    setLayout.AddBinding(2, RHIBindingType::SampledTexture, Pixel);
    setLayout.AddBinding(3, RHIBindingType::Sampler, Pixel);
    setLayout.AddBinding(4, RHIBindingType::SampledTexture, Pixel);
    setLayout.AddBinding(5, RHIBindingType::ShaderResourceBuffer, Pixel);
    setLayout.AddBinding(6, RHIBindingType::SampledTexture, Pixel);
    m_setLayout = m_device.CreateDescriptorSetLayout(setLayout);
    m_pipelineLayout = m_device.CreatePipelineLayout({.setLayouts = {m_setLayout.Get()}});
    m_sampler = m_device.CreateSampler(RHISamplerDesc::LinearClamp());

    const auto load = [&](RHIShaderStage stage, const char* entryPoint)
    {
        return shaderPrograms.Load(m_device,
                                   {.logicalAssetId = m_desc.shader,
                                    .stage = stage,
                                    .entryPoint = entryPoint,
                                    .backend = m_device.GetBackendType()});
    };
    const ShaderProgramResult vertex = load(RHIShaderStage::Vertex, "VSMain");
    const ShaderProgramResult pixel = load(Pixel, "PSMain");
    if (!vertex.Succeeded() || !pixel.Succeeded())
    {
        return std::string(m_desc.shader) + " did not load: " + vertex.diagnostic + pixel.diagnostic;
    }
    m_vertexShader = vertex.shader;
    m_pixelShader = pixel.shader;

    RHIGraphicsPipelineDesc desc;
    desc.vertexShader = m_vertexShader.Get();
    desc.pixelShader = m_pixelShader.Get();
    desc.pipelineLayout = m_pipelineLayout.Get();
    desc.inputLayout = m_desc.inputLayout;
    desc.primitiveTopology = m_desc.topology;
    desc.rasterizerState = RHIRasterizerState::NoCull();
    desc.depthStencilState = RHIDepthStencilState::ReadOnly();
    desc.depthStencilState.depthCompareOp = m_reverseZ ? RHICompareOp::GreaterEqual : RHICompareOp::LessEqual;
    desc.blendState.independentBlendEnable = true;
    desc.blendState.renderTargets[0] = RHIRenderTargetBlendState::Opaque();
    desc.blendState.renderTargets[1] = RHIRenderTargetBlendState::Additive();
    desc.numRenderTargets = 2;
    desc.renderTargetFormats[0] = RHIFormat::RGBA16_FLOAT;
    desc.renderTargetFormats[1] = RHIFormat::R8_UNORM;
    desc.depthStencilFormat = RHIFormat::D32_FLOAT;
    desc.debugName = m_desc.name;
    m_pipeline = m_device.CreateGraphicsPipeline(desc);
    return m_pipeline && m_sampler ? "" : std::string("the pipeline of ") + m_desc.name + " could not be created";
}

RHIBufferRef SurfaceRenderer::CreateFilledBuffer(RHIBufferUsage usage, std::span<const std::byte> bytes, uint32 stride,
                                                 const char* name) const
{
    RHIBufferRef buffer = m_device.CreateBuffer({.size = bytes.size(),
                                                 .usage = usage,
                                                 .memoryType = RHIMemoryType::Upload,
                                                 .stride = stride,
                                                 .debugName = name});
    return buffer && Upload(*buffer, bytes) ? buffer : RHIBufferRef{};
}
} // namespace RVX::Water
