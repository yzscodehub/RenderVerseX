#include "WaterRenderFeature.h"

#include "RHI/RHIDevice.h"
#include "Render/PipelineCache.h"
#include "Render/Renderer/RenderClipConvention.h"
#include "Render/Renderer/ViewData.h"
#include "ShaderContracts/ShaderProgramProvider.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace RVX::Water
{
namespace
{
    constexpr uint32 MaxSurfaces = 64;
    /** Squares along one side of the grid that all surfaces share. */
    constexpr uint32 GridResolution = 64;
    /** Room for the constants of one surface. Constant buffers start at multiples of 256 bytes. */
    constexpr uint32 ConstantsStride = 1024;

    struct Ripple
    {
        float32 length = 1.0f;
        /** Turned from the direction of the first wave, in radians. */
        float32 turn = 0.0f;
        float32 slope = 0.0f;
    };
    /** Waves that are smaller than a square of the grid. The pixel shader adds them. */
    constexpr std::array<Ripple, 8> Ripples{{{1.9f, 0.3f, 0.05f},
                                             {1.27f, -0.7f, 0.055f},
                                             {0.86f, 1.2f, 0.05f},
                                             {0.61f, -1.5f, 0.05f},
                                             {0.43f, 0.9f, 0.045f},
                                             {0.31f, -0.2f, 0.045f},
                                             {0.22f, 2.1f, 0.04f},
                                             {0.16f, -2.4f, 0.035f}}};

    /** WaterConstants in Water.hlsl, which explains the values. */
    struct alignas(16) Constants
    {
        Mat4 viewProjection{1.0f};
        Mat4 inverseProjection{1.0f};
        Mat4 inverseViewProjection{1.0f};
        Vec4 cameraPosition{0.0f};
        Vec4 inverseExtentAndColorUV{0.0f};
        Vec4 viewParameters{0.0f};
        Vec4 positionAndDepth{0.0f};
        Vec4 sizeRoughnessReflection{0.0f};
        Vec4 shallowColorAndRefraction{0.0f};
        Vec4 deepColorAndFoam{0.0f};
        Vec4 foamColorAndHeight{0.0f};
        Vec4 absorptionAndEnvironment{0.0f};
        Vec4 sunDirectionAndMips{0.0f};
        Vec4 sunIlluminance{0.0f};
        std::array<Vec4, MaxWaves> waveDirectionAmplitude{};
        std::array<Vec4, MaxWaves> waveSteepnessNumberPhase{};
        std::array<Vec4, Ripples.size()> ripples{};
    };
    static_assert(sizeof(Constants) <= ConstantsStride);

    [[nodiscard]] bool Upload(RHIBuffer& buffer, const void* data, size_t byteCount)
    {
        RHIMappedWriteAccess access = buffer.MapWriteRange(0, byteCount);
        if (!access.IsValid())
        {
            return false;
        }
        std::memcpy(access.GetData(), data, byteCount);
        return buffer.CommitMappedWriteRange(std::move(access)).IsPublished();
    }

    class WaterRenderFeature final : public IRenderFeature
    {
    public:
        explicit WaterRenderFeature(const RenderFeatureServices& services)
            : m_id(services.id),
              m_device(services.device),
              m_pipelineCache(services.pipelineCache),
              m_reverseZ(services.reverseZ)
        {
            m_problem = CreatePipeline(services.shaderPrograms);
            if (m_problem.empty() && !CreateGrid())
            {
                m_problem = "the grid could not be created";
            }
        }

        RenderFeatureDescriptor Describe() const override
        {
            RenderFeatureDescriptor descriptor;
            descriptor.featureId = m_id;
            descriptor.name = "Water";
            descriptor.phase = RenderFeaturePhase::Translucency;
            descriptor.consumedResources = {{PreTranslucencyOutputs::ResourceId, PreTranslucencyOutputs::SchemaVersion},
                                            {SceneDepthSnapshot::ResourceId, SceneDepthSnapshot::SchemaVersion}};
            descriptor.optionalRecipes = ToMask(RenderPipelineRecipe::ForwardStandard) |
                ToMask(RenderPipelineRecipe::DeferredQuality) | ToMask(RenderPipelineRecipe::HybridRayTracing);
            descriptor.fallbackPolicy = RenderFeatureFallbackPolicy::Skip;
            return descriptor;
        }

        void Prepare(const RenderFeatureContext& context) override
        {
            m_view = context.view;
            m_seconds = context.effectTime.simulationSeconds;
            m_items.clear();
            for (const RenderChannelItem<WaterRenderItem>& item : context.channels.Get<WaterRenderItem>())
            {
                if (item.value.surface.size.x > 0.0f && m_items.size() < MaxSurfaces)
                {
                    m_items.push_back(item.value);
                }
            }
        }

        RenderFeatureReadiness ResolveReadiness() const override
        {
            RenderFeatureReadiness readiness;
            readiness.compiled = true;
            readiness.hardwareSupported = true;
            readiness.implementationSupported = true;
            readiness.pipelineReady = m_problem.empty();
            readiness.inputsReady = !m_items.empty() && m_view != nullptr;
            readiness.diagnostic = m_problem;
            return readiness;
        }

        bool NeedsSceneDepthSnapshot() const override { return !m_items.empty(); }

        void AddPasses(RenderFeatureGraphBuilder& builder, RenderGraphBlackboard& blackboard) override
        {
            const auto* scene = blackboard.Require<PreTranslucencyOutputs>(m_id, Describe());
            const auto* depthSnapshot = blackboard.Require<SceneDepthSnapshot>(m_id, Describe());
            RHIBufferRef constants =
                scene != nullptr ? WriteConstants(scene->opaqueSceneColorPyramid.rasterToColorUV) : RHIBufferRef{};
            if (!constants || depthSnapshot == nullptr || !depthSnapshot->available)
            {
                return;
            }

            struct PassData
            {
                RGTextureViewHandle color;
                RGTextureViewHandle reactiveMask;
                RGTextureViewHandle depth;
                RGTextureViewHandle sceneColor;
                RGTextureViewHandle sceneDepth;
                RGTextureViewHandle volumetricLighting;
                RGTextureViewHandle environment;
                RGBufferHandle exposure;
            };
            static_cast<void>(builder.AddPass<PassData>(
                "Water", RenderGraphPassType::Graphics,
                [this, constants, scene = *scene, sceneDepth = depthSnapshot->depthSnapshot](RenderGraphBuilder& graph,
                                                                                             PassData& data)
                {
                    for (RefCounted* resource :
                         {static_cast<RefCounted*>(constants.Get()), static_cast<RefCounted*>(m_vertices.Get()),
                          static_cast<RefCounted*>(m_indices.Get()), static_cast<RefCounted*>(m_setLayout.Get()),
                          static_cast<RefCounted*>(m_sampler.Get()), static_cast<RefCounted*>(m_pipeline.Get()),
                          static_cast<RefCounted*>(m_pipelineCache.GetNeutralVolumetricLightingView().Get())})
                    {
                        static_cast<void>(graph.RetainSubmissionResource(Ref<RefCounted>(resource)));
                    }
                    const auto view = [&graph](RGTextureHandle texture, RHIFormat format, RHITextureViewType type,
                                               RHITextureDimension dimension = RHITextureDimension::Texture2D)
                    {
                        RHITextureViewDesc desc{.format = format, .dimension = dimension, .type = type};
                        if (format == RHIFormat::D32_FLOAT)
                        {
                            desc.subresourceRange.aspect = RHITextureAspect::Depth;
                        }
                        return graph.CreateTextureView(texture, desc);
                    };
                    const RGAccessDesc draw = MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel);
                    const RGAccessDesc sample =
                        MakeRGAccessDesc(RHIResourceState::ShaderResource, RHIShaderStage::Pixel);
                    data.color = graph.ReadWrite(
                        view(scene.hdrSceneColor, RHIFormat::RGBA16_FLOAT, RHITextureViewType::RenderTarget), draw);
                    data.reactiveMask = graph.ReadWrite(
                        view(scene.reactiveMask, RHIFormat::R8_UNORM, RHITextureViewType::RenderTarget), draw);
                    data.depth = graph.Read(
                        view(scene.deviceDepth, RHIFormat::D32_FLOAT, RHITextureViewType::DepthStencil),
                        MakeRGAccessDesc(RHIResourceState::DepthRead, RHIShaderStage::Vertex | RHIShaderStage::Pixel));
                    data.sceneColor = graph.Read(view(scene.opaqueSceneColorPyramid.texture, RHIFormat::RGBA16_FLOAT,
                                                      RHITextureViewType::ShaderResource),
                                                 sample);
                    data.sceneDepth =
                        graph.Read(view(sceneDepth, RHIFormat::D32_FLOAT, RHITextureViewType::ShaderResource), sample);
                    if (!scene.volumetricIdentityRoute)
                    {
                        data.volumetricLighting =
                            graph.Read(view(scene.integratedScatteringTransmittance, RHIFormat::RGBA16_FLOAT,
                                            RHITextureViewType::ShaderResource, RHITextureDimension::Texture3D),
                                       sample);
                    }
                    if (HasEnvironment())
                    {
                        const RGTextureHandle texture = m_view->environmentPrefilteredTexture;
                        const RHITextureDesc* desc = graph.GetTextureDesc(texture);
                        data.environment =
                            graph.Read(view(texture, desc != nullptr ? desc->format : RHIFormat::Unknown,
                                            RHITextureViewType::ShaderResource, RHITextureDimension::TextureCube),
                                       sample);
                    }
                    data.exposure =
                        graph.Read(scene.exposureState,
                                   MakeRHIAccessSnapshot(RHIResourceState::ShaderResource, RHIShaderStage::Pixel));
                },
                [this, constants, view = m_view,
                 count = static_cast<uint32>(m_items.size())](const PassData& data, RenderGraphPassContext& context)
                { Draw(data, context, *view, constants, count); }));
        }

        RenderFeatureExecutionReceipt CollectReceipt() const override { return {.featureId = m_id}; }

    private:
        template<typename PassData>
        void Draw(const PassData& data, RenderGraphPassContext& context, const ViewData& view,
                  const RHIBufferRef& constants, uint32 count) const
        {
            RHITextureView* const color = context.GetTextureView(data.color);
            RHITextureView* const reactiveMask = context.GetTextureView(data.reactiveMask);
            RHITextureView* const depth = context.GetTextureView(data.depth);
            RHITextureView* const sceneColor = context.GetTextureView(data.sceneColor);
            RHITextureView* const sceneDepth = context.GetTextureView(data.sceneDepth);
            RHITextureView* const volumetricLighting = data.volumetricLighting.IsValid()
                ? context.GetTextureView(data.volumetricLighting)
                : m_pipelineCache.GetNeutralVolumetricLightingView().Get();
            RHITextureView* const environment =
                data.environment.IsValid() ? context.GetTextureView(data.environment) : m_noEnvironment.Get();
            RHIBuffer* const exposure = context.GetBuffer(data.exposure);
            if (color == nullptr || reactiveMask == nullptr || depth == nullptr || sceneColor == nullptr ||
                sceneDepth == nullptr || volumetricLighting == nullptr || environment == nullptr || exposure == nullptr)
            {
                context.MarkExecutionFailed("The water pass did not get its textures");
                return;
            }

            RHIRenderPassDesc pass;
            pass.AddColorAttachment(color, RHILoadOp::Load, RHIStoreOp::Store);
            pass.AddColorAttachment(reactiveMask, RHILoadOp::Load, RHIStoreOp::Store);
            pass.SetDepthStencil(depth, RHILoadOp::Load, RHIStoreOp::Store, 1.0f, 0);
            pass.depthStencilAttachment.readOnly = true;
            pass.SetRenderArea(0, 0, view.viewportWidth, view.viewportHeight);

            RHICommandContext& commands = context.Commands();
            commands.BeginRenderPass(pass);
            commands.SetViewport(view.GetRHIViewport());
            commands.SetScissor(view.GetRHIScissor());
            commands.SetPipeline(m_pipeline.Get());
            commands.SetVertexBuffer(0, m_vertices.Get());
            commands.SetIndexBuffer(m_indices.Get(), RHIFormat::R32_UINT);
            for (uint32 i = 0; i < count; ++i)
            {
                RHIDescriptorSetDesc setDesc;
                setDesc.SetLayout(m_setLayout.Get())
                    .BindBuffer(0, constants.Get(), uint64{i} * ConstantsStride, ConstantsStride)
                    .BindTexture(1, sceneColor)
                    .BindTexture(2, sceneDepth)
                    .BindSampler(3, m_sampler.Get())
                    .BindTexture(4, volumetricLighting)
                    .BindBuffer(5, exposure)
                    .BindTexture(6, environment);
                RHIDescriptorSetRef set = m_device.CreateDescriptorSet(setDesc);
                if (!set || !context.RetainSubmissionResource(Ref<RefCounted>(set.Get())))
                {
                    context.MarkExecutionFailed("The water pass could not bind its textures");
                    break;
                }
                commands.SetDescriptorSet(0, set.Get());
                commands.DrawIndexed(GridResolution * GridResolution * 6, 1, 0, 0, 0);
            }
            commands.EndRenderPass();
        }

        /** Returns the problem, empty if there is none. */
        [[nodiscard]] std::string CreatePipeline(IShaderProgramProvider& shaderPrograms)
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
            if (RHITextureRef cubemap = m_pipelineCache.GetFallbackEnvironmentIBLCubemapTexture())
            {
                m_noEnvironment = m_device.CreateTextureView(
                    cubemap.Get(), {.format = cubemap->GetFormat(), .dimension = RHITextureDimension::TextureCube});
            }

            const auto load = [&](RHIShaderStage stage, const char* entryPoint)
            {
                const RHIBackendType backend = m_device.GetBackendType();
                return shaderPrograms.Load(m_device,
                                           {.logicalAssetId = "Water/Water.hlsl",
                                            .stage = stage,
                                            .entryPoint = entryPoint,
                                            .backend = backend});
            };
            const ShaderProgramResult vertex = load(RHIShaderStage::Vertex, "VSMain");
            const ShaderProgramResult pixel = load(Pixel, "PSMain");
            if (!vertex.Succeeded() || !pixel.Succeeded())
            {
                return "the water shader did not load: " + vertex.diagnostic + pixel.diagnostic;
            }
            m_vertexShader = vertex.shader;
            m_pixelShader = pixel.shader;

            RHIGraphicsPipelineDesc desc;
            desc.vertexShader = m_vertexShader.Get();
            desc.pixelShader = m_pixelShader.Get();
            desc.pipelineLayout = m_pipelineLayout.Get();
            desc.inputLayout.AddElement("POSITION", RHIFormat::RG32_FLOAT);
            desc.rasterizerState = RHIRasterizerState::NoCull();
            desc.depthStencilState = RHIDepthStencilState::ReadOnly();
            desc.depthStencilState.depthCompareOp = m_reverseZ ? RHICompareOp::GreaterEqual : RHICompareOp::LessEqual;
            desc.blendState.independentBlendEnable = true;
            // The shader already mixes the water with what lies behind it.
            desc.blendState.renderTargets[0] = RHIRenderTargetBlendState::Opaque();
            desc.blendState.renderTargets[1] = RHIRenderTargetBlendState::Additive();
            desc.numRenderTargets = 2;
            desc.renderTargetFormats[0] = RHIFormat::RGBA16_FLOAT;
            desc.renderTargetFormats[1] = RHIFormat::R8_UNORM;
            desc.depthStencilFormat = RHIFormat::D32_FLOAT;
            desc.debugName = "Water";
            m_pipeline = m_device.CreateGraphicsPipeline(desc);
            return m_pipeline && m_sampler ? "" : "the water pipeline could not be created";
        }

        /** A flat square with sides of one meter around the origin. */
        [[nodiscard]] bool CreateGrid()
        {
            constexpr uint32 Stride = GridResolution + 1;
            std::vector<Vec2> vertices;
            std::vector<uint32> indices;
            for (uint32 z = 0; z <= GridResolution; ++z)
            {
                for (uint32 x = 0; x <= GridResolution; ++x)
                {
                    vertices.emplace_back(static_cast<float32>(x) / GridResolution - 0.5f,
                                          static_cast<float32>(z) / GridResolution - 0.5f);
                    if (x < GridResolution && z < GridResolution)
                    {
                        const uint32 corner = z * Stride + x;
                        indices.insert(
                            indices.end(),
                            {corner, corner + Stride, corner + 1, corner + 1, corner + Stride, corner + Stride + 1});
                    }
                }
            }
            const size_t vertexBytes = vertices.size() * sizeof(Vec2);
            const size_t indexBytes = indices.size() * sizeof(uint32);
            m_vertices = m_device.CreateBuffer({.size = vertexBytes,
                                                .usage = RHIBufferUsage::Vertex,
                                                .memoryType = RHIMemoryType::Upload,
                                                .stride = sizeof(Vec2),
                                                .debugName = "Water.Vertices"});
            m_indices = m_device.CreateBuffer({.size = indexBytes,
                                               .usage = RHIBufferUsage::Index,
                                               .memoryType = RHIMemoryType::Upload,
                                               .stride = sizeof(uint32),
                                               .debugName = "Water.Indices"});
            return m_vertices && m_indices && Upload(*m_vertices, vertices.data(), vertexBytes) &&
                Upload(*m_indices, indices.data(), indexBytes);
        }

        /** Each frame in flight has its own buffer. Returns nothing if the upload failed. */
        [[nodiscard]] RHIBufferRef WriteConstants(Vec2 rasterToColorUV)
        {
            RHIBufferRef& buffer = m_constants[m_device.GetCurrentFrameIndex() % m_constants.size()];
            if (!buffer)
            {
                buffer = m_device.CreateBuffer({.size = uint64{MaxSurfaces} * ConstantsStride,
                                                .usage = RHIBufferUsage::Constant,
                                                .memoryType = RHIMemoryType::Upload,
                                                .debugName = "Water.Constants"});
            }
            std::vector<std::byte> bytes(m_items.size() * ConstantsStride);
            for (size_t i = 0; i < m_items.size(); ++i)
            {
                const Constants constants = MakeConstants(m_items[i], rasterToColorUV);
                std::memcpy(bytes.data() + i * ConstantsStride, &constants, sizeof(constants));
            }
            return buffer && Upload(*buffer, bytes.data(), bytes.size()) ? buffer : RHIBufferRef{};
        }

        [[nodiscard]] Constants MakeConstants(const WaterRenderItem& item, Vec2 rasterToColorUV) const
        {
            const ViewData& view = *m_view;
            const WaterSurface& surface = item.surface;
            const RHIBackendType backend = m_device.GetBackendType();
            const float32 nearPlane = std::max(view.nearPlane, 0.001f);
            Constants constants;
            constants.viewProjection = ApplyBackendClipConvention(view.jitteredViewProjectionMatrix, backend);
            constants.inverseProjection = inverse(view.jitteredProjectionMatrix);
            constants.inverseViewProjection = view.inverseJitteredViewProjectionMatrix;
            constants.cameraPosition = Vec4(view.cameraPosition, 0.0f);
            constants.inverseExtentAndColorUV =
                Vec4(1.0f / static_cast<float32>(view.viewportWidth), 1.0f / static_cast<float32>(view.viewportHeight),
                     rasterToColorUV.x, rasterToColorUV.y);
            constants.viewParameters =
                Vec4(m_reverseZ ? 1.0f : 0.0f, -0.5f * RasterClipYSign(backend), nearPlane, view.froxelFarDepthMeters);
            constants.positionAndDepth = Vec4(item.position, surface.depth);
            constants.sizeRoughnessReflection =
                Vec4(surface.size.x, surface.size.y, surface.roughness, surface.reflection);
            constants.shallowColorAndRefraction = Vec4(surface.shallowColor, surface.refraction);
            constants.deepColorAndFoam = Vec4(surface.deepColor, surface.foam);
            constants.foamColorAndHeight = Vec4(surface.foamColor, surface.foamHeight);
            constants.absorptionAndEnvironment =
                Vec4(surface.absorption, HasEnvironment() ? view.textureIBLIntensity : 0.0f);
            constants.sunDirectionAndMips = Vec4(normalize(-view.directionalLightDirection),
                                                 static_cast<float32>(view.textureIBLPrefilteredMipLevels));
            constants.sunIlluminance = Vec4(view.directionalLightColor * view.directionalLightIntensity, 0.0f);
            for (uint32 i = 0; i < surface.waveCount; ++i)
            {
                const Wave& wave = surface.waves[i];
                const WaveAtTime now = EvaluateWave(wave, m_seconds);
                constants.waveDirectionAmplitude[i] = Vec4(now.direction, wave.amplitude, 0.0f);
                constants.waveSteepnessNumberPhase[i] =
                    Vec4(wave.steepness, static_cast<float32>(now.waveNumber), static_cast<float32>(now.phase), 1.0f);
            }
            const Vec2 wind = surface.waveCount != 0 ? surface.waves[0].direction : Vec2(1.0f, 0.0f);
            for (size_t i = 0; i < Ripples.size(); ++i)
            {
                const Ripple& ripple = Ripples[i];
                const float32 angle = std::atan2(wind.y, wind.x) + ripple.turn;
                const WaveAtTime now = EvaluateWave(
                    {.direction = Vec2(std::cos(angle), std::sin(angle)), .length = ripple.length}, m_seconds);
                constants.ripples[i] = Vec4(now.direction * static_cast<float32>(now.waveNumber),
                                            static_cast<float32>(now.phase), ripple.slope * surface.rippleStrength);
            }
            return constants;
        }

        [[nodiscard]] bool HasEnvironment() const
        {
            return m_view->textureIBLEnabled != 0 && m_view->environmentPrefilteredTexture.IsValid();
        }

        RenderFeatureId m_id;
        IRHIDevice& m_device;
        PipelineCache& m_pipelineCache;
        bool m_reverseZ = false;
        std::string m_problem;

        RHIDescriptorSetLayoutRef m_setLayout;
        RHIPipelineLayoutRef m_pipelineLayout;
        RHIShaderRef m_vertexShader;
        RHIShaderRef m_pixelShader;
        RHISamplerRef m_sampler;
        RHITextureViewRef m_noEnvironment;
        RHIPipelineRef m_pipeline;
        RHIBufferRef m_vertices;
        RHIBufferRef m_indices;
        std::array<RHIBufferRef, RVX_MAX_FRAME_COUNT> m_constants;

        // The current frame.
        std::shared_ptr<const ViewData> m_view;
        float64 m_seconds = 0.0;
        std::vector<WaterRenderItem> m_items;
    };
} // namespace

std::unique_ptr<IRenderFeature> CreateWaterRenderFeature(const RenderFeatureServices& services)
{
    return std::make_unique<WaterRenderFeature>(services);
}
} // namespace RVX::Water
