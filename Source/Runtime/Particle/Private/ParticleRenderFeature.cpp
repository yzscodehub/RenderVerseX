#include "ParticleRenderFeature.h"

#include "RHI/RHIDevice.h"
#include "Render/Features/SceneInputs.h"
#include "Render/PipelineCache.h"
#include "Render/Renderer/RenderClipConvention.h"
#include "Render/Renderer/ViewData.h"
#include "ShaderContracts/ShaderProgramProvider.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <utility>

namespace RVX::Particle
{
namespace
{
    /** Constant buffers and the parts of a buffer start at multiples of 256 bytes. */
    constexpr uint64 Alignment = 256;

    /** ParticleConstants in Particles.hlsl, which explains the values. */
    struct alignas(16) Constants
    {
        Mat4 viewProjection{1.0f};
        Mat4 inverseProjection{1.0f};
        Vec4 cameraRightAndSoftness{0.0f};
        Vec4 cameraUpAndDetail{0.0f};
        Vec4 cameraBackAndEnvironment{0.0f};
        Vec4 inverseExtentAndFog{0.0f};
        Vec4 sunDirectionAndMips{0.0f};
        Vec4 sunIlluminance{0.0f};
    };
    static_assert(sizeof(Constants) <= Alignment);

    [[nodiscard]] constexpr uint64 Align(uint64 size) { return (size + Alignment - 1) / Alignment * Alignment; }

    class ParticleRenderFeature final : public IRenderFeature
    {
    public:
        explicit ParticleRenderFeature(const RenderFeatureServices& services)
            : m_id(services.id),
              m_device(services.device),
              m_pipelineCache(services.pipelineCache),
              m_reverseZ(services.reverseZ),
              m_problem(CreatePipeline(services.shaderPrograms))
        {
        }

        RenderFeatureDescriptor Describe() const override
        {
            RenderFeatureDescriptor descriptor;
            descriptor.featureId = m_id;
            descriptor.name = "Particle";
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
            m_items.clear();
            for (const RenderChannelItem<ParticleRenderItem>& item : context.channels.Get<ParticleRenderItem>())
            {
                m_items.push_back(item.value);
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

        /** Every emitter takes its place among the transparent objects. */
        void AddPasses(RenderFeatureGraphBuilder&, RenderGraphBlackboard& blackboard) override
        {
            const auto* scene = blackboard.Require<PreTranslucencyOutputs>(m_id, Describe());
            const auto* depthSnapshot = blackboard.Require<SceneDepthSnapshot>(m_id, Describe());
            if (scene == nullptr || depthSnapshot == nullptr || !depthSnapshot->available)
            {
                return;
            }
            const auto frame = std::make_shared<Frame>();
            frame->view = m_view;
            frame->scene = *scene;
            frame->depthSnapshot = *depthSnapshot;
            std::vector<Batch> batches;
            batches.reserve(m_items.size());
            for (const ParticleRenderItem& item : m_items)
            {
                batches.push_back(MakeBatch(item));
            }
            frame->buffer = Upload(batches);
            if (!frame->buffer)
            {
                return;
            }
            for (const Batch& batch : batches)
            {
                blackboard.SubmitTransparentDraw(
                    {.viewDepth = batch.viewDepth,
                     .setup = [this, frame](RenderGraphBuilder& builder) { Declare(*frame, builder); },
                     .draw = [this, frame, constants = batch.constantsOffset, particles = batch.particlesOffset,
                              count = static_cast<uint32>(batch.particles.size())](RenderGraphPassContext& context)
                     { Draw(*frame, constants, particles, count, context); }});
            }
        }

        RenderFeatureExecutionReceipt CollectReceipt() const override { return {.featureId = m_id}; }

    private:
        /** What the draws of one frame share. */
        struct Frame
        {
            std::shared_ptr<const ViewData> view;
            PreTranslucencyOutputs scene;
            SceneDepthSnapshot depthSnapshot;
            RHIBufferRef buffer;
            SceneInputs inputs;
            bool isDeclared = false;
        };

        struct Batch
        {
            Constants constants;
            /** From far to near. */
            std::vector<ParticleInstance> particles;
            float32 viewDepth = 0.0f;
            uint64 constantsOffset = 0;
            uint64 particlesOffset = 0;
        };

        [[nodiscard]] Batch MakeBatch(const ParticleRenderItem& item) const
        {
            const ViewData& view = *m_view;
            Batch batch;
            batch.particles = *item.particles;
            const auto depthOf = [&view](const ParticleInstance& particle)
            { return dot(particle.position - view.cameraPosition, view.cameraForward); };
            std::ranges::stable_sort(batch.particles, std::ranges::greater{}, depthOf);
            batch.viewDepth = (depthOf(batch.particles.front()) + depthOf(batch.particles.back())) * 0.5f;

            Constants& constants = batch.constants;
            constants.viewProjection =
                ApplyBackendClipConvention(view.jitteredViewProjectionMatrix, m_device.GetBackendType());
            constants.inverseProjection = inverse(view.jitteredProjectionMatrix);
            constants.cameraRightAndSoftness = Vec4(Vec3(view.inverseViewMatrix[0]), std::max(item.softness, 0.001f));
            constants.cameraUpAndDetail = Vec4(Vec3(view.inverseViewMatrix[1]), item.detail);
            constants.cameraBackAndEnvironment =
                Vec4(Vec3(view.inverseViewMatrix[2]), SceneInputs::GetEnvironmentIntensity(view));
            constants.inverseExtentAndFog =
                Vec4(1.0f / static_cast<float32>(view.viewportWidth), 1.0f / static_cast<float32>(view.viewportHeight),
                     std::max(view.nearPlane, 0.001f), view.froxelFarDepthMeters);
            constants.sunDirectionAndMips = Vec4(normalize(-view.directionalLightDirection),
                                                 static_cast<float32>(view.textureIBLPrefilteredMipLevels));
            constants.sunIlluminance = Vec4(view.directionalLightColor * view.directionalLightIntensity, 0.0f);
            return batch;
        }

        /** Put all batches into the buffer of this frame. Returns nothing if that failed. */
        [[nodiscard]] RHIBufferRef Upload(std::vector<Batch>& batches)
        {
            uint64 size = 0;
            for (Batch& batch : batches)
            {
                batch.constantsOffset = size;
                batch.particlesOffset = size + Alignment;
                size = Align(batch.particlesOffset + batch.particles.size() * sizeof(ParticleInstance));
            }
            RHIBufferRef& buffer = m_buffers[m_device.GetCurrentFrameIndex() % m_buffers.size()];
            if (!buffer || buffer->GetSize() < size)
            {
                // Some room to grow, so that the buffer is not made again in every frame.
                buffer = m_device.CreateBuffer(
                    {.size = Align(size + size / 2),
                     .usage = RHIBufferUsage::Constant | RHIBufferUsage::ShaderResource | RHIBufferUsage::Structured,
                     .memoryType = RHIMemoryType::Upload,
                     .stride = sizeof(ParticleInstance),
                     .debugName = "Particles"});
            }
            if (!buffer)
            {
                return {};
            }
            RHIMappedWriteAccess access = buffer->MapWriteRange(0, size);
            if (!access.IsValid())
            {
                return {};
            }
            auto* bytes = static_cast<std::byte*>(access.GetData());
            for (const Batch& batch : batches)
            {
                std::memcpy(bytes + batch.constantsOffset, &batch.constants, sizeof(Constants));
                std::memcpy(bytes + batch.particlesOffset, batch.particles.data(),
                            batch.particles.size() * sizeof(ParticleInstance));
            }
            return buffer->CommitMappedWriteRange(std::move(access)).IsPublished() ? buffer : RHIBufferRef{};
        }

        /** All draws are in the same pass, so the first one speaks for the others. */
        void Declare(Frame& frame, RenderGraphBuilder& builder) const
        {
            if (std::exchange(frame.isDeclared, true))
            {
                return;
            }
            for (RefCounted* resource :
                 {static_cast<RefCounted*>(frame.buffer.Get()), static_cast<RefCounted*>(m_setLayout.Get()),
                  static_cast<RefCounted*>(m_sampler.Get()), static_cast<RefCounted*>(m_pipeline.Get())})
            {
                static_cast<void>(builder.RetainSubmissionResource(Ref<RefCounted>(resource)));
            }
            frame.inputs.Declare(builder, frame.scene, frame.depthSnapshot, *frame.view);
        }

        void Draw(const Frame& frame, uint64 constants, uint64 particles, uint32 count,
                  RenderGraphPassContext& context) const
        {
            const SceneInputs::Views scene = frame.inputs.Resolve(context, m_pipelineCache);
            if (!scene.AreComplete())
            {
                context.MarkExecutionFailed("The particles did not get their textures");
                return;
            }
            RHIDescriptorSetDesc setDesc;
            setDesc.SetLayout(m_setLayout.Get())
                .BindBuffer(0, frame.buffer.Get(), constants, Alignment)
                .BindBuffer(1, frame.buffer.Get(), particles, uint64{count} * sizeof(ParticleInstance))
                .BindTexture(2, scene.depth)
                .BindSampler(3, m_sampler.Get())
                .BindTexture(4, scene.volumetricLighting)
                .BindBuffer(5, scene.exposure)
                .BindTexture(6, scene.environment);
            RHIDescriptorSetRef set = m_device.CreateDescriptorSet(setDesc);
            if (!set || !context.RetainSubmissionResource(Ref<RefCounted>(set.Get())))
            {
                context.MarkExecutionFailed("The particles could not bind their textures");
                return;
            }
            RHICommandContext& commands = context.Commands();
            commands.SetPipeline(m_pipeline.Get());
            commands.SetDescriptorSet(0, set.Get());
            commands.Draw(6, count, 0, 0);
        }

        /** Returns the problem, empty if there is none. */
        [[nodiscard]] std::string CreatePipeline(IShaderProgramProvider& shaderPrograms)
        {
            constexpr RHIShaderStage Pixel = RHIShaderStage::Pixel;
            RHIDescriptorSetLayoutDesc setLayout;
            setLayout.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Vertex | Pixel);
            setLayout.AddBinding(1, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex);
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
                                           {.logicalAssetId = "Particle/Particles.hlsl",
                                            .stage = stage,
                                            .entryPoint = entryPoint,
                                            .backend = m_device.GetBackendType()});
            };
            const ShaderProgramResult vertex = load(RHIShaderStage::Vertex, "VSMain");
            const ShaderProgramResult pixel = load(Pixel, "PSMain");
            if (!vertex.Succeeded() || !pixel.Succeeded())
            {
                return "the particle shader did not load: " + vertex.diagnostic + pixel.diagnostic;
            }
            m_vertexShader = vertex.shader;
            m_pixelShader = pixel.shader;

            RHIGraphicsPipelineDesc desc;
            desc.vertexShader = m_vertexShader.Get();
            desc.pixelShader = m_pixelShader.Get();
            desc.pipelineLayout = m_pipelineLayout.Get();
            desc.rasterizerState = RHIRasterizerState::NoCull();
            desc.depthStencilState = RHIDepthStencilState::ReadOnly();
            desc.depthStencilState.depthCompareOp = m_reverseZ ? RHICompareOp::GreaterEqual : RHICompareOp::LessEqual;
            desc.blendState.independentBlendEnable = true;
            // One state for fire and smoke: the color is added, and alpha says how much it covers.
            desc.blendState.renderTargets[0] = RHIRenderTargetBlendState::PremultipliedAlpha();
            desc.blendState.renderTargets[1] = RHIRenderTargetBlendState::Additive();
            desc.numRenderTargets = 2;
            desc.renderTargetFormats[0] = RHIFormat::RGBA16_FLOAT;
            desc.renderTargetFormats[1] = RHIFormat::R8_UNORM;
            desc.depthStencilFormat = RHIFormat::D32_FLOAT;
            desc.debugName = "Particles";
            m_pipeline = m_device.CreateGraphicsPipeline(desc);
            return m_pipeline && m_sampler ? "" : "the particle pipeline could not be created";
        }

        RenderFeatureId m_id;
        IRHIDevice& m_device;
        PipelineCache& m_pipelineCache;
        bool m_reverseZ = false;

        RHIDescriptorSetLayoutRef m_setLayout;
        RHIPipelineLayoutRef m_pipelineLayout;
        RHIShaderRef m_vertexShader;
        RHIShaderRef m_pixelShader;
        RHISamplerRef m_sampler;
        RHIPipelineRef m_pipeline;
        /** Why there is no pipeline. Initialized after everything that CreatePipeline fills. */
        std::string m_problem;
        std::array<RHIBufferRef, RVX_MAX_FRAME_COUNT> m_buffers;

        // The current frame.
        std::shared_ptr<const ViewData> m_view;
        std::vector<ParticleRenderItem> m_items;
    };
} // namespace

std::unique_ptr<IRenderFeature> CreateParticleRenderFeature(const RenderFeatureServices& services)
{
    return std::make_unique<ParticleRenderFeature>(services);
}
} // namespace RVX::Particle
