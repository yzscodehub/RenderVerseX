#include "Nature/RiverRenderer.h"

#include "Render/PipelineCache.h"
#include "Render/Renderer/RenderClipConvention.h"
#include "RHI/RHIDevice.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace RVX
{
namespace
{
    struct RibbonVertex
    {
        Vec4 positionAndBank;
        Vec4 flowAndGrade;
        // Transverse metres, flow travel coordinate, and residual turbulence.
        Vec4 flowDetails;
    };
    struct alignas(256) FrameUniforms
    {
        Mat4 clip;
        Mat4 inverseProjection;
        Vec4 cameraAndTime;
        Vec4 extentAndJitter;
        Vec4 tintAndSpeed;
        Vec4 reflection;
        Vec4 fogDepth;
        Vec4 cameraForward;
        Mat4 inverseViewProjection;
    };
    static_assert(sizeof(FrameUniforms) == 512);

    bool Upload(IRHIDevice& device, RHIBufferRef& buffer, RHIBufferUsage usage,
                const void* data, size_t size)
    {
        if (!buffer || buffer->GetSize() < size)
        {
            RHIBufferDesc desc;
            desc.debugName = "River.FrameUpload";
            desc.size = size;
            desc.memoryType = RHIMemoryType::Upload;
            desc.usage = usage;
            if (usage == RHIBufferUsage::Vertex)
                desc.stride = sizeof(RibbonVertex);
            buffer = device.CreateBuffer(desc);
        }
        if (!buffer) return false;
        auto range = buffer->MapWriteRange(0, size);
        if (!range.IsValid()) return false;
        std::memcpy(range.GetData(), data, size);
        return buffer->CommitMappedWriteRange(std::move(range)).IsPublished();
    }

    struct RiverDraw
    {
        RGBufferHandle uniform, vertices, exposure;
        RGTextureViewHandle hdr, mask, depth, opaque, sampledDepth, sky, fog;
        RHITextureViewRef neutral;
        IRHIDevice* device = nullptr;
        RHIDescriptorSetLayoutRef layout;
        RHIPipelineRef pipeline;
        RHISamplerRef sampler;
        ViewData view{};
        uint32 count = 0;
        bool retained = false;
    };

    void Execute(const RiverDraw& draw, RenderGraphPassContext& pass)
    {
        if (!draw.retained)
        {
            pass.MarkExecutionFailed("RiverSurface could not retain draw dependencies");
            return;
        }
        auto* hdr = pass.GetTextureView(draw.hdr);
        auto* mask = pass.GetTextureView(draw.mask);
        auto* depth = pass.GetTextureView(draw.depth);
        auto* opaque = pass.GetTextureView(draw.opaque);
        auto* sampled = pass.GetTextureView(draw.sampledDepth);
        auto* sky = pass.GetTextureView(draw.sky);
        auto* fog = draw.neutral ? draw.neutral.Get() : pass.GetTextureView(draw.fog);
        auto* vb = pass.GetBuffer(draw.vertices);
        auto* cb = pass.GetBuffer(draw.uniform);
        auto* exposure = pass.GetBuffer(draw.exposure);
        if (!hdr || !mask || !depth || !opaque || !sampled || !sky || !fog || !vb || !cb || !exposure ||
            hdr->GetTexture() == opaque->GetTexture() || depth->GetTexture() == sampled->GetTexture())
        {
            pass.MarkExecutionFailed("RiverSurface needs distinct immutable color and depth inputs");
            return;
        }
        RHIDescriptorSetDesc bindings;
        bindings.debugName = "River.FrameBindings";
        bindings.SetLayout(draw.layout.Get()).BindBuffer(0, cb, 0, sizeof(FrameUniforms))
            .BindTexture(1, opaque).BindTexture(2, sampled).BindTexture(3, sky)
            .BindSampler(4, draw.sampler.Get()).BindBuffer(5, exposure).BindTexture(6, fog);
        auto set = draw.device->CreateDescriptorSet(bindings);
        if (!set || !set->IsReadyForBinding(draw.layout.Get()) ||
            !pass.RetainSubmissionResource(set) ||
            !pass.RetainSubmissionResource(Ref<RefCounted>(exposure)))
        {
            pass.MarkExecutionFailed("RiverSurface descriptor publication failed");
            return;
        }
        RHIRenderPassDesc targets;
        targets.AddColorAttachment(hdr, RHILoadOp::Load, RHIStoreOp::Store);
        targets.AddColorAttachment(mask, RHILoadOp::Load, RHIStoreOp::Store);
        targets.SetDepthStencil(depth, RHILoadOp::Load, RHIStoreOp::Store, 1.0f, 0);
        targets.depthStencilAttachment.readOnly = true;
        targets.SetRenderArea(0, 0, draw.view.viewportWidth, draw.view.viewportHeight);
        auto& cmd = pass.Commands();
        cmd.BeginRenderPass(targets);
        cmd.SetViewport(draw.view.GetRHIViewport());
        cmd.SetScissor(draw.view.GetRHIScissor());
        cmd.SetPipeline(draw.pipeline.Get());
        cmd.SetVertexBuffer(0, vb);
        cmd.SetDescriptorSet(0, set.Get());
        cmd.Draw(draw.count, 1, 0, 0);
        cmd.EndRenderPass();
    }
}

RiverRenderer::RiverRenderer(IRHIDevice* device, IShaderProgramProvider* programs, PipelineCache* cache, bool reverseZ)
    : m_device(device), m_programs(programs), m_cache(cache), m_reverseZ(reverseZ)
{
}

bool RiverRenderer::Initialize(std::string& reason)
{
    if (m_pipeline) return true;
    if (!m_device || !m_programs || !m_cache)
    {
        reason = "RiverSurface requires a device and injected shader provider";
        return false;
    }
    const auto load = [this](RHIShaderStage stage, const char* name)
    {
        ShaderProgramRequest request;
        request.logicalAssetId = "Nature/River.hlsl";
        request.backend = m_device->GetBackendType();
        request.stage = stage;
        request.entryPoint = name;
        return m_programs->Load(*m_device, request);
    };
    auto vs = load(RHIShaderStage::Vertex, "VSMain");
    auto ps = load(RHIShaderStage::Pixel, "PSMain");
    if (!vs.Succeeded() || !ps.Succeeded())
    {
        reason = "RiverSurface shader unavailable: " + (!vs.Succeeded() ? vs.diagnostic : ps.diagnostic);
        return false;
    }
    RHIDescriptorSetLayoutDesc set;
    set.debugName = "River.Bindings";
    set.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Vertex | RHIShaderStage::Pixel);
    for (uint32 i = 1; i <= 3; ++i)
        set.AddBinding(i, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
    set.AddBinding(4, RHIBindingType::Sampler, RHIShaderStage::Pixel);
    set.AddBinding(5, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Pixel);
    set.AddBinding(6, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
    m_set = m_device->CreateDescriptorSetLayout(set);
    m_sampler = m_device->CreateSampler(RHISamplerDesc::LinearClamp());
    if (!m_set || !m_sampler)
    {
        reason = "RiverSurface sampler or layout unavailable";
        return false;
    }
    RHIPipelineLayoutDesc layout;
    layout.setLayouts = {m_set.Get()};
    m_layout = m_device->CreatePipelineLayout(layout);
    if (!m_layout)
    {
        reason = "RiverSurface pipeline layout creation failed";
        return false;
    }
    RHIGraphicsPipelineDesc desc;
    desc.debugName = "River.FlowRibbon";
    desc.pipelineLayout = m_layout.Get();
    desc.vertexShader = vs.shader.Get();
    desc.pixelShader = ps.shader.Get();
    desc.inputLayout.AddElementAtLocation(0, "POSITION", 0, RHIFormat::RGBA32_FLOAT);
    desc.inputLayout.AddElementAtLocation(1, "TEXCOORD", 0, RHIFormat::RGBA32_FLOAT);
    desc.inputLayout.AddElementAtLocation(2, "TEXCOORD", 1, RHIFormat::RGBA32_FLOAT);
    desc.primitiveTopology = RHIPrimitiveTopology::TriangleStrip;
    desc.rasterizerState = RHIRasterizerState::NoCull();
    desc.depthStencilState = RHIDepthStencilState::ReadOnly();
    desc.depthStencilState.depthCompareOp = m_reverseZ ? RHICompareOp::GreaterEqual : RHICompareOp::LessEqual;
    desc.numRenderTargets = 2;
    desc.renderTargetFormats[0] = RHIFormat::RGBA16_FLOAT;
    desc.renderTargetFormats[1] = RHIFormat::R8_UNORM;
    desc.depthStencilFormat = RHIFormat::D32_FLOAT;
    desc.blendState.independentBlendEnable = true;
    desc.blendState.renderTargets[0] = RHIRenderTargetBlendState::Opaque();
    desc.blendState.renderTargets[1] = RHIRenderTargetBlendState::Additive();
    m_pipeline = m_device->CreateGraphicsPipeline(desc);
    if (!m_pipeline) reason = "RiverSurface PSO creation failed";
    return static_cast<bool>(m_pipeline);
}

bool RiverRenderer::Record(RenderFeatureGraphBuilder& builder,
                           const RenderPassRecordContext& context,
                           const std::vector<RiverRenderSnapshotItem>& rivers, std::string& reason)
{
    if (rivers.empty()) return true;
    const auto& view = context.view;
    const auto& pyramid = context.opaqueSceneColorPyramid;
    const auto& depth = context.sceneDepthSnapshot;
    if (rivers.size() != 1 || !rivers.front().IsStructurallyValid() ||
        !context.MatchesTargetGraph(builder.GetGraph()) || !view.colorTarget.IsValid() ||
        !view.depthTarget.IsValid() || !view.reactiveMaskTarget.IsValid() ||
        !view.environmentPrefilteredTexture.IsValid() || !view.exposureState.IsValid() ||
        !pyramid.texture.IsValid() || !depth.texture.IsValid() ||
        view.viewportWidth == 0 || view.viewportHeight == 0)
    {
        reason = "RiverSurface expects a single river, an HDR environment, depth and a color pyramid";
        return false;
    }
    if (!Initialize(reason)) return false;
    const auto& river = rivers.front();
    const uint32 index = m_device->GetCurrentFrameIndex();
    if (index >= m_slots.size())
    {
        reason = "RiverSurface frame slot is out of range";
        return false;
    }
    auto& slot = m_slots[index];
    const auto& path = river.centerline;
    if (slot.profile != path)
    {
        std::vector<RibbonVertex> vertices;
        vertices.reserve(2 * path.size());
        float distance = 0.0f;
        float travel = 0.0f;
        float previousFlowMultiplier = 1.0f;
        float turbulence = 0.0f;
        for (size_t i = 0; i < path.size(); ++i)
        {
            const auto& row = path[i];
            const Vec3 tangent = path[std::min(i + 1, path.size() - 1)].position -
                                 path[i > 0 ? i - 1 : i].position;
            const float run = length(Vec2(tangent.x, tangent.z));
            if (!(run > 0.0001f))
            {
                reason = "RiverSurface received a degenerate longitudinal segment";
                return false;
            }
            const Vec2 heading(tangent.x / run, tangent.z / run);
            const float grade = -tangent.y / run;
            const float flowMultiplier = 1.0f + std::clamp(grade * 2.5f, 0.0f, 0.8f);
            const float segment = i > 0 ? length(row.position - path[i - 1].position) : 0.0f;
            distance += segment;
            travel += segment * 0.5f * (1.0f / previousFlowMultiplier + 1.0f / flowMultiplier);
            previousFlowMultiplier = flowMultiplier;
            // An energetic drop leaves a finite wake. Turbulence does not end
            // abruptly where the last sloping strip joins the downstream pool.
            turbulence = std::max(turbulence * std::exp(-segment / 3.5f),
                                  std::clamp((grade - 0.03f) / 0.22f, 0.0f, 1.0f));
            // The bank generator samples a heightfield row at constant world Z.
            for (float bank : {-1.0f, 1.0f})
            {
                const float offset = bank * row.halfWidth;
                // Project that oblique cross section into the local flow.
                // Physical coordinates preserve wavelength as the channel widens.
                const float transverse = offset * heading.y;
                const float longitudinal = offset * heading.x;
                vertices.push_back({Vec4(row.position + Vec3(offset, 0, 0), bank),
                    Vec4(heading.x, heading.y, grade, distance + longitudinal),
                    Vec4(transverse, travel + longitudinal / flowMultiplier,
                         turbulence, 0.0f)});
            }
        }
        if (!Upload(*m_device, slot.ribbon, RHIBufferUsage::Vertex, vertices.data(),
                    vertices.size() * sizeof(RibbonVertex)))
        {
            reason = "RiverSurface failed to upload cross sections";
            return false;
        }
        slot.profile = path;
    }
    FrameUniforms u{};
    u.clip = ApplyBackendClipConvention(view.jitteredViewProjectionMatrix, m_device->GetBackendType());
    u.inverseProjection = inverse(view.jitteredProjectionMatrix);
    u.cameraAndTime = Vec4(view.cameraPosition, float(std::fmod(context.effectTime.simulationSeconds, 4096.0)));
    u.extentAndJitter = Vec4(1.0f / view.viewportWidth, 1.0f / view.viewportHeight,
                             pyramid.rasterToColorUV.x, pyramid.rasterToColorUV.y);
    u.tintAndSpeed = Vec4(river.tint, river.speed);
    u.reflection = Vec4(view.textureIBLIntensity, river.cinematic ? 2.0f : 1.0f,
                        m_reverseZ ? 1.0f : 0.0f,
                        m_device->GetBackendType() == RHIBackendType::Vulkan ? 0.5f : -0.5f);
    const float nearZ = std::max(view.nearPlane, 0.001f);
    u.fogDepth = Vec4(nearZ, std::max(view.froxelFarDepthMeters, nearZ + 0.001f),
                      float(context.volumetricLighting.froxelGrid.depthSliceCount),
                      context.volumetricLighting.identityRoute ? 0.0f : 1.0f);
    u.cameraForward = Vec4(view.cameraForward, 0.0f);
    u.inverseViewProjection = view.inverseJitteredViewProjectionMatrix;
    if (!Upload(*m_device, slot.constants, RHIBufferUsage::Constant, &u, sizeof(u)))
    {
        reason = "RiverSurface failed to upload frame parameters";
        return false;
    }
    const auto* sky = builder.GetGraph().GetTextureDesc(view.environmentPrefilteredTexture);
    if (!sky || sky->dimension != RHITextureDimension::TextureCube)
    {
        reason = "RiverSurface requires a cube reflection source";
        return false;
    }
    const auto skyFormat = sky->format;
    return builder.AddPass<RiverDraw>("RiverSurface", RenderGraphPassType::Graphics,
        [this, &view, &slot, skyFormat, color = pyramid.texture, depthCopy = depth.texture,
         volume = context.volumetricLighting]
        (RenderGraphBuilder& graph, RiverDraw& d)
        {
            d.device = m_device;
            d.layout = m_set;
            d.sampler = m_sampler;
            d.pipeline = m_pipeline;
            d.view = view;
            d.count = static_cast<uint32>(slot.profile.size() * 2);
            d.retained = graph.RetainSubmissionResource(m_pipeline) &&
                graph.RetainSubmissionResource(m_layout) && graph.RetainSubmissionResource(m_set) &&
                graph.RetainSubmissionResource(m_sampler) && graph.RetainSubmissionResource(slot.ribbon) &&
                graph.RetainSubmissionResource(slot.constants);
            const auto buffer = [&graph](const RHIBufferRef& b, RHIResourceState state,
                                         RHIShaderStage stages, const char* name)
            {
                auto imported = graph.ImportBuffer(b, MakeRHIBufferAccessSnapshot(state, stages),
                    {name, RGImportedResourceClass::Persistent});
                return graph.Read(imported, MakeRHIAccessSnapshot(state, stages));
            };
            d.uniform = buffer(slot.constants, RHIResourceState::ConstantBuffer,
                               RHIShaderStage::Vertex | RHIShaderStage::Pixel, "River.Uniform");
            d.vertices = buffer(slot.ribbon, RHIResourceState::VertexBuffer, RHIShaderStage::Vertex, "River.Ribbon");
            d.exposure = graph.Read(view.exposureState,
                MakeRHIAccessSnapshot(RHIResourceState::ShaderResource, RHIShaderStage::Pixel));
            const auto texture = [&graph](RGTextureHandle h, RHIFormat format, RHITextureViewType type,
                                          RHITextureDimension dim = RHITextureDimension::Texture2D)
            {
                RHITextureViewDesc v;
                v.type = type;
                v.format = format;
                v.dimension = dim;
                if (format == RHIFormat::D32_FLOAT) v.subresourceRange.aspect = RHITextureAspect::Depth;
                else if (type == RHITextureViewType::ShaderResource) v.subresourceRange = RHISubresourceRange::All();
                auto handle = graph.CreateTextureView(h, v);
                if (type == RHITextureViewType::RenderTarget)
                    return graph.ReadWrite(handle, MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel));
                if (type == RHITextureViewType::DepthStencil)
                    return graph.Read(handle, MakeRGAccessDesc(RHIResourceState::DepthRead,
                        RHIShaderStage::Vertex | RHIShaderStage::Pixel));
                return graph.Read(handle, MakeRGAccessDesc(RHIResourceState::ShaderResource, RHIShaderStage::Pixel));
            };
            d.hdr = texture(view.colorTarget, RHIFormat::RGBA16_FLOAT, RHITextureViewType::RenderTarget);
            d.mask = texture(view.reactiveMaskTarget, RHIFormat::R8_UNORM, RHITextureViewType::RenderTarget);
            d.depth = texture(view.depthTarget, RHIFormat::D32_FLOAT, RHITextureViewType::DepthStencil);
            d.opaque = texture(color, RHIFormat::RGBA16_FLOAT, RHITextureViewType::ShaderResource);
            d.sampledDepth = texture(depthCopy, RHIFormat::D32_FLOAT, RHITextureViewType::ShaderResource);
            d.sky = texture(view.environmentPrefilteredTexture, skyFormat, RHITextureViewType::ShaderResource,
                            RHITextureDimension::TextureCube);
            if (volume.identityRoute)
            {
                d.neutral = m_cache->GetNeutralVolumetricLightingView();
                d.retained = d.retained && d.neutral && graph.RetainSubmissionResource(d.neutral);
            }
            else
            {
                d.fog = texture(volume.integratedScatteringTransmittance, RHIFormat::RGBA16_FLOAT,
                                RHITextureViewType::ShaderResource, RHITextureDimension::Texture3D);
            }
        }, Execute);
}
}
