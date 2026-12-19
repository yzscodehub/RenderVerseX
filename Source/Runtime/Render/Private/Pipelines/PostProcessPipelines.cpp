#include "Render/Pipelines/PostProcessPipelines.h"

#include "Render/Graph/RenderGraph.h"
#include "Render/Pipelines/PipelineStateStore.h"
#include "Render/Pipelines/RenderShaderProgramLoader.h"

#include <array>
#include <utility>

namespace RVX
{
namespace
{
    constexpr uint32 RVX_PIPELINE_PURPOSE_DEFAULT = 0x50445354u;
    constexpr uint32 RVX_PIPELINE_PURPOSE_SCREEN_SPACE_OUTLINE = 0x4F55544Cu;
    constexpr uint32 RVX_PIPELINE_PURPOSE_SCREEN_SPACE_OUTLINE_VERIFIER = 0x4F565246u;
    constexpr uint32 RVX_PIPELINE_PURPOSE_WEIGHTED_OIT_COMPOSITE = 0x574F434Du;

    struct EffectDescription
    {
        PostProcessLayout layout;
        const char* debugName;
        const char* effectName;
        uint32 purpose = RVX_PIPELINE_PURPOSE_DEFAULT;
    };

    constexpr std::array<EffectDescription, static_cast<size_t>(PostProcessEffect::Count)>
        RVX_POST_PROCESS_EFFECTS{{
            {PostProcessLayout::Fullscreen, "ColorGradingPipeline", "ColorGrading"},
            {PostProcessLayout::Fullscreen, "ChromaticAberrationPipeline", "ChromaticAberration"},
            {PostProcessLayout::Fullscreen, "FXAAPipeline", "FXAA"},
            {PostProcessLayout::TAA, "TAAResolvePipeline", "TAA resolve"},
            {PostProcessLayout::Fullscreen, "FilmGrainPipeline", "FilmGrain"},
            {PostProcessLayout::Fullscreen, "VignettePipeline", "Vignette"},
            {PostProcessLayout::SSR, "SSRHiZBasePipeline", "SSR Hi-Z base"},
            {PostProcessLayout::SSR, "SSRHiZReducePipeline", "SSR Hi-Z reduction"},
            {PostProcessLayout::SSR, "SSRTracePipeline", "SSR Hi-Z trace"},
            {PostProcessLayout::SSR, "SSRResolvePipeline", "SSR reflection resolve"},
            {PostProcessLayout::Outline, "ScreenSpaceOutlinePipeline", "ScreenSpaceOutline",
                RVX_PIPELINE_PURPOSE_SCREEN_SPACE_OUTLINE},
            {PostProcessLayout::OutlineVerifier, "ScreenSpaceOutlineVerifierPipeline",
                "ScreenSpaceOutline verifier", RVX_PIPELINE_PURPOSE_SCREEN_SPACE_OUTLINE_VERIFIER},
            {PostProcessLayout::OpaqueSceneColorPyramid, "OpaqueSceneColorPyramidPipeline",
                "opaque scene-color pyramid"},
            {PostProcessLayout::WeightedOITComposite, "WeightedBlendedOITCompositePipeline",
                "weighted-blended OIT composite", RVX_PIPELINE_PURPOSE_WEIGHTED_OIT_COMPOSITE},
            {PostProcessLayout::Fullscreen, "CameraVelocityPipeline", "CameraVelocity"}
        }};

    struct ProgramPair
    {
        RHIShaderRef vertex;
        RHIShaderRef pixel;
        GraphicsPipelineShaderIdentity identity;
    };

    bool DescribeLayout(PostProcessLayout layout, RHIDescriptorSetLayoutDesc& setLayoutDesc,
                        RHIPipelineLayoutDesc& layoutDesc, const char*& effectName)
    {
        switch (layout)
        {
        case PostProcessLayout::Fullscreen:
            setLayoutDesc.debugName = "PostProcessSetLayout";
            setLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(1, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(2, RHIBindingType::Sampler, RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(3, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);

            layoutDesc.debugName = "PostProcessPipelineLayout";
            effectName = "post-process";
            break;
        case PostProcessLayout::TAA:
            setLayoutDesc.debugName = "TAASetLayout";
            setLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(1, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(2, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(3, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(4, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(5, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(6, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(7, RHIBindingType::Sampler, RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(8, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Pixel);

            layoutDesc.debugName = "TAAPipelineLayout";
            effectName = "TAA";
            break;
        case PostProcessLayout::SSR:
            setLayoutDesc.debugName = "SSRSetLayout";
            setLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer,
                                     RHIShaderStage::Pixel);
            // t1 scene color, t2 stage source/depth, t3 normal/roughness,
            // t4 complete Hi-Z pyramid, t5 raw reflection, t6 confidence,
            // t7[8] fixed-capacity local probes, t15 exact pre-exposed base indirect
            // specular, t16 committed exposure state, t17 dimensionless specular
            // response, and s19 the shared linear-clamp sampler. The sparse bindings
            // keep the descriptor ABI identical across DX12, Vulkan, and Metal.
            for (uint32 binding = 1; binding <= 6; ++binding)
            {
                setLayoutDesc.AddBinding(binding, RHIBindingType::SampledTexture,
                                         RHIShaderStage::Pixel);
            }
            setLayoutDesc.AddBinding(7, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Pixel,
                                     8U);
            setLayoutDesc.AddBinding(15, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(16, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(17, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(19, RHIBindingType::Sampler,
                                     RHIShaderStage::Pixel);

            layoutDesc.debugName = "SSRPipelineLayout";
            effectName = "SSR";
            break;
        case PostProcessLayout::Outline:
            setLayoutDesc.debugName = "ScreenSpaceOutlineSetLayout";
            // b0 constants; t1 HDR scene color; t2 depth; t3 oct-normal; t4 exact
            // R32_UINT material identity; t5 MaterialGPUConstants table; s7 point
            // sampler. All are consumed solely by the fullscreen pixel program.
            setLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer,
                                     RHIShaderStage::Pixel);
            for (uint32 binding = 1; binding <= 4; ++binding)
            {
                setLayoutDesc.AddBinding(binding, RHIBindingType::SampledTexture,
                                         RHIShaderStage::Pixel);
            }
            setLayoutDesc.AddBinding(5, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(7, RHIBindingType::Sampler,
                                     RHIShaderStage::Pixel);

            layoutDesc.debugName = "ScreenSpaceOutlinePipelineLayout";
            effectName = "screen-space outline";
            break;
        case PostProcessLayout::OutlineVerifier:
            setLayoutDesc.debugName = "ScreenSpaceOutlineVerifierSetLayout";
            // b0 constants; t1 pre-outline HDR; t2 post-outline HDR; t3 R32_UINT
            // material identity; t4 MaterialGPUConstants table; s5 point sampler.
            // The verifier is a qualification-only fullscreen pixel program.
            setLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer,
                                     RHIShaderStage::Pixel);
            for (uint32 binding = 1; binding <= 3; ++binding)
            {
                setLayoutDesc.AddBinding(binding, RHIBindingType::SampledTexture,
                                         RHIShaderStage::Pixel);
            }
            setLayoutDesc.AddBinding(4, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(5, RHIBindingType::Sampler,
                                     RHIShaderStage::Pixel);

            layoutDesc.debugName = "ScreenSpaceOutlineVerifierPipelineLayout";
            effectName = "screen-space outline verifier";
            break;
        case PostProcessLayout::OpaqueSceneColorPyramid:
            setLayoutDesc.debugName = "OpaqueSceneColorPyramidSetLayout";
            setLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer,
                                     RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(1, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(2, RHIBindingType::Sampler,
                                     RHIShaderStage::Pixel);
            layoutDesc.debugName = "OpaqueSceneColorPyramidPipelineLayout";
            effectName = "opaque scene-color pyramid";
            break;
        case PostProcessLayout::WeightedOITComposite:
            setLayoutDesc.debugName = "WeightedBlendedOITCompositeSetLayout";
            setLayoutDesc.AddBinding(
                0, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
            setLayoutDesc.AddBinding(
                1, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);

            layoutDesc.debugName = "WeightedBlendedOITCompositePipelineLayout";
            effectName = "weighted-blended OIT composite";
            break;
        default:
            return false;
        }
        return true;
    }

    RHIGraphicsPipelineDesc BuildPipelineDesc(
        PostProcessEffect effect, const EffectDescription& description,
        const ProgramPair& program, RHIPipelineLayout* layout, RHIFormat outputFormat)
    {
        RHIGraphicsPipelineDesc desc;
        desc.vertexShader = program.vertex.Get();
        desc.pixelShader = program.pixel.Get();
        desc.pipelineLayout = layout;
        desc.debugName = description.debugName;
        desc.rasterizerState = RHIRasterizerState::Default();
        desc.rasterizerState.cullMode = RHICullMode::None;
        desc.depthStencilState = RHIDepthStencilState::Disabled();
        desc.blendState = RHIBlendState::Default();
        desc.numRenderTargets = 1;
        desc.renderTargetFormats[0] = outputFormat;
        desc.depthStencilFormat = RHIFormat::Unknown;
        desc.primitiveTopology = RHIPrimitiveTopology::TriangleList;

        switch (effect)
        {
            case PostProcessEffect::TAA:
                desc.numRenderTargets = 3;
                desc.renderTargetFormats[1] = RHIFormat::RGBA16_FLOAT;
                desc.renderTargetFormats[2] = RHIFormat::R32_FLOAT;
                break;
            case PostProcessEffect::SSRHiZBase:
            case PostProcessEffect::SSRHiZReduce:
                desc.renderTargetFormats[0] = RHIFormat::R32_FLOAT;
                break;
            case PostProcessEffect::SSRTrace:
            case PostProcessEffect::SSRResolve:
                desc.numRenderTargets = 2;
                desc.renderTargetFormats[0] = RHIFormat::RGBA16_FLOAT;
                desc.renderTargetFormats[1] = RHIFormat::R8_UNORM;
                break;
            case PostProcessEffect::WeightedOITComposite:
            {
                desc.numRenderTargets = 2;
                desc.renderTargetFormats[1] = RHIFormat::R8_UNORM;
                desc.blendState.independentBlendEnable = true;
                RHIRenderTargetBlendState& sceneBlend = desc.blendState.renderTargets[0];
                sceneBlend.blendEnable = true;
                sceneBlend.srcColorBlend = RHIBlendFactor::One;
                sceneBlend.dstColorBlend = RHIBlendFactor::InvSrcAlpha;
                sceneBlend.colorBlendOp = RHIBlendOp::Add;
                sceneBlend.srcAlphaBlend = RHIBlendFactor::Zero;
                sceneBlend.dstAlphaBlend = RHIBlendFactor::One;
                sceneBlend.alphaBlendOp = RHIBlendOp::Add;
                RHIRenderTargetBlendState& reactiveBlend = desc.blendState.renderTargets[1];
                reactiveBlend.blendEnable = true;
                reactiveBlend.srcColorBlend = RHIBlendFactor::One;
                reactiveBlend.dstColorBlend = RHIBlendFactor::One;
                reactiveBlend.colorBlendOp = RHIBlendOp::Max;
                reactiveBlend.srcAlphaBlend = RHIBlendFactor::One;
                reactiveBlend.dstAlphaBlend = RHIBlendFactor::One;
                reactiveBlend.alphaBlendOp = RHIBlendOp::Max;
                reactiveBlend.colorWriteMask = 0x1;
                break;
            }
            default:
                break;
        }
        return desc;
    }

    std::string ValidatePipelineDesc(PostProcessEffect effect, const EffectDescription& description,
                                     const RHIGraphicsPipelineDesc& desc)
    {
        const bool incomplete = !desc.vertexShader || !desc.pixelShader || !desc.pipelineLayout;
        switch (effect)
        {
            case PostProcessEffect::TAA:
                return incomplete || desc.renderTargetFormats[0] == RHIFormat::Unknown
                    ? "Cannot create TAA resolve pipeline from incomplete state" : "";
            case PostProcessEffect::Outline:
                return incomplete || desc.renderTargetFormats[0] != RHIFormat::RGBA16_FLOAT
                    ? "Cannot create ScreenSpaceOutline pipeline from incomplete HDR state" : "";
            case PostProcessEffect::OutlineVerifier:
                return incomplete || desc.renderTargetFormats[0] != RHIFormat::R8_UNORM
                    ? "Cannot create ScreenSpaceOutline verifier pipeline from incomplete mask state" : "";
            case PostProcessEffect::OpaqueSceneColorPyramid:
                return incomplete || desc.renderTargetFormats[0] != RHIFormat::RGBA16_FLOAT
                    ? "Cannot create opaque scene-color pyramid pipeline from incomplete RGBA16F state" : "";
            case PostProcessEffect::WeightedOITComposite:
                if (desc.renderTargetFormats[0] != RHIFormat::RGBA16_FLOAT)
                {
                    return "Weighted-blended OIT composite requires RGBA16_FLOAT scene HDR";
                }
                return incomplete ? "Cannot create an incomplete weighted-blended OIT composite pipeline" : "";
            case PostProcessEffect::SSRHiZBase:
            case PostProcessEffect::SSRHiZReduce:
            case PostProcessEffect::SSRTrace:
            case PostProcessEffect::SSRResolve:
                return incomplete
                    ? std::string("Cannot create ") + description.effectName +
                        " pipeline from incomplete output state" : "";
            default:
                break;
        }

        const std::string prefix = std::string("Cannot create ") + description.effectName + " pipeline";
        if (!desc.vertexShader)
        {
            return prefix + " without vertex shader";
        }
        if (!desc.pixelShader)
        {
            return prefix + " without pixel shader";
        }
        if (!desc.pipelineLayout)
        {
            return prefix + " without pipeline layout";
        }
        if (desc.renderTargetFormats[0] == RHIFormat::Unknown)
        {
            return prefix + " with invalid render target format";
        }
        return {};
    }

    class PostProcessPipelines final : public IPostProcessPipelines
    {
    public:
        void Configure(IRHIDevice& device, PipelineStateStore& store,
                       std::function<void(const PostProcessLookupEvent&)> onLookup) override
        {
            m_device = &device;
            m_store = &store;
            m_onLookup = std::move(onLookup);
        }

        bool CreateLayout(PostProcessLayout layout, std::string& error) override
        {
            RHIDescriptorSetLayoutDesc setLayoutDesc;
            RHIPipelineLayoutDesc layoutDesc;
            const char* effectName = nullptr;
            if (!m_device || !DescribeLayout(layout, setLayoutDesc, layoutDesc, effectName))
            {
                error = "Post-process layout configuration is unavailable";
                return false;
            }

            auto& binding = m_layouts[static_cast<size_t>(layout)];
            binding.setLayout = m_device->CreateDescriptorSetLayout(setLayoutDesc);
            if (!binding.setLayout)
            {
                error = std::string("Failed to create ") + effectName + " descriptor set layout";
                return false;
            }
            layoutDesc.setLayouts.push_back(binding.setLayout.Get());
            binding.layout = m_device->CreatePipelineLayout(layoutDesc);
            if (!binding.layout)
            {
                error = std::string("Failed to create ") + effectName + " pipeline layout";
                return false;
            }
            return true;
        }

        PostProcessLayoutBinding GetLayout(PostProcessLayout layout) const override
        {
            const auto index = static_cast<size_t>(layout);
            return index < m_layouts.size() ? m_layouts[index] : PostProcessLayoutBinding{};
        }

        void ConfigureProgram(PostProcessEffect effect, RHIShaderRef vertex,
                              RHIShaderRef pixel, GraphicsPipelineShaderIdentity identity) override
        {
            const auto index = static_cast<size_t>(effect);
            if (index < m_programs.size())
            {
                m_programs[index] = {std::move(vertex), std::move(pixel), identity};
            }
        }

        bool Prewarm(PostProcessEffect effect, RHIFormat outputFormat) override
        {
            const auto index = static_cast<size_t>(effect);
            if (index >= m_defaults.size())
            {
                return false;
            }
            m_defaults[index] = AcquireImpl(effect, outputFormat);
            m_defaultFormats[index] = outputFormat;
            return m_defaults[index].IsComplete();
        }

        IRHIDevice* GetDevice() const noexcept override
        {
            return m_ready ? m_device : nullptr;
        }

        PostProcessPipelineBinding GetDefault(PostProcessEffect effect) const override
        {
            const auto index = static_cast<size_t>(effect);
            return index < m_defaults.size() ? m_defaults[index] : PostProcessPipelineBinding{};
        }

        PostProcessPipelineBinding Acquire(PostProcessEffect effect, RHIFormat outputFormat) override
        {
            const auto index = static_cast<size_t>(effect);
            if (index >= m_defaults.size())
            {
                return {};
            }
            if (effect == PostProcessEffect::Outline && outputFormat != RHIFormat::RGBA16_FLOAT)
            {
                Report(effect, PostProcessLookupOutcome::Invalid, 0,
                    "ScreenSpaceOutline requires an RGBA16_FLOAT scene-linear HDR output");
                return {};
            }
            if (effect == PostProcessEffect::OutlineVerifier && outputFormat != RHIFormat::R8_UNORM)
            {
                Report(effect, PostProcessLookupOutcome::Invalid, 0,
                    "ScreenSpaceOutline verifier requires an R8_UNORM qualification mask output");
                return {};
            }
            if (effect == PostProcessEffect::OpaqueSceneColorPyramid && outputFormat != RHIFormat::RGBA16_FLOAT)
            {
                Report(effect, PostProcessLookupOutcome::Invalid, 0,
                    "Opaque scene-color pyramid requires RGBA16_FLOAT output");
                return {};
            }
            if (effect == PostProcessEffect::WeightedOITComposite && outputFormat != RHIFormat::RGBA16_FLOAT)
            {
                Report(effect, PostProcessLookupOutcome::Invalid, 0,
                    "Weighted-blended OIT composite requires RGBA16_FLOAT scene HDR");
                return {};
            }
            if (!m_ready)
            {
                return {};
            }
            if (outputFormat == RHIFormat::Unknown)
            {
                return m_defaults[index];
            }
            if (outputFormat == m_defaultFormats[index] &&
                (effect == PostProcessEffect::TAA || effect == PostProcessEffect::Outline ||
                 effect == PostProcessEffect::OutlineVerifier ||
                 effect == PostProcessEffect::OpaqueSceneColorPyramid ||
                 effect == PostProcessEffect::CameraVelocity))
            {
                return m_defaults[index];
            }
            return AcquireImpl(effect, outputFormat);
        }

        void ConfigureAuxiliary(RenderShaderProgramLoader& loader, std::string shaderDirectory,
            RHIShaderRef exposureClear, RHIShaderRef exposureBuild, RHIShaderRef exposureAdaptation,
            std::function<void(const PostProcessAuxiliaryEvent&)> onAuxiliary) override
        {
            m_loader = &loader;
            m_shaderDirectory = std::move(shaderDirectory);
            m_exposureHistogramClearComputeShader = std::move(exposureClear);
            m_exposureHistogramBuildComputeShader = std::move(exposureBuild);
            m_exposureAdaptationComputeShader = std::move(exposureAdaptation);
            m_onAuxiliary = std::move(onAuxiliary);
        }

        bool IsExposureComputePipelineReady() const noexcept override
        {
            return m_ready && m_exposureComputeSetLayout && m_exposureComputePipelineLayout &&
                m_exposureHistogramClearPipeline && m_exposureHistogramBuildPipeline &&
                m_exposureAdaptationPipeline;
        }

        ExposureComputeBinding AcquireExposure(ExposureComputeStage stage) override
        {
            if (!EnsureExposureComputePipelines())
            {
                return {};
            }
            ExposureComputeBinding binding;
            binding.layout = m_exposureComputePipelineLayout;
            binding.setLayout = m_exposureComputeSetLayout;
            switch (stage)
            {
                case ExposureComputeStage::HistogramClear:
                    binding.pipeline = m_exposureHistogramClearPipeline;
                    binding.computeShader = m_exposureHistogramClearComputeShader;
                    break;
                case ExposureComputeStage::HistogramBuild:
                    binding.pipeline = m_exposureHistogramBuildPipeline;
                    binding.computeShader = m_exposureHistogramBuildComputeShader;
                    break;
                case ExposureComputeStage::Adaptation:
                    binding.pipeline = m_exposureAdaptationPipeline;
                    binding.computeShader = m_exposureAdaptationComputeShader;
                    break;
            }
            return binding;
        }

        PostProcessPipelineBinding AcquireTransparentTemporalResolve(
            TransparentTemporalResolveVariant variant) override
        {
            if (!GetDevice())
            {
                return {};
            }
            PostProcessPipelineBinding binding;
            switch (variant)
            {
                case TransparentTemporalResolveVariant::Candidates:
                    binding.pipeline = RHIPipelineRef(GetTransparentTemporalCandidateResolvePipeline());
                    binding.layout = m_transparentTemporalCandidateLayout;
                    binding.setLayout = m_transparentTemporalCandidateSetLayout;
                    binding.pixelShader = m_transparentTemporalCandidateShader;
                    break;
                case TransparentTemporalResolveVariant::WithHistory:
                case TransparentTemporalResolveVariant::WithoutHistory:
                {
                    const bool history = variant == TransparentTemporalResolveVariant::WithHistory;
                    binding.pipeline = RHIPipelineRef(GetTransparentTemporalResolvePipeline(history));
                    binding.layout = m_transparentTemporalResolveLayout;
                    binding.setLayout = m_transparentTemporalResolveSetLayout;
                    binding.pixelShader = history ? m_transparentTemporalResolvePixelShader
                                                  : m_transparentTemporalResolveNoHistoryPixelShader;
                    break;
                }
            }
            binding.vertexShader = m_programs[static_cast<size_t>(PostProcessEffect::Outline)].vertex;
            return binding.IsComplete() ? binding : PostProcessPipelineBinding{};
        }

        RHIDescriptorSetLayout* GetExposureComputeSetLayout() const noexcept override
        {
            return m_exposureComputeSetLayout.Get();
        }

        RHIDescriptorSetLayout* GetTransparentTemporalCandidateResolveSetLayout() const noexcept override
        {
            return m_transparentTemporalCandidateSetLayout.Get();
        }

        RHIDescriptorSetLayout* GetTransparentTemporalResolveSetLayout() const noexcept override
        {
            return m_transparentTemporalResolveSetLayout.Get();
        }

        RHIPipeline* GetExposureHistogramClearPipeline() override
        {
            return EnsureExposureComputePipelines()
                ? m_exposureHistogramClearPipeline.Get() : nullptr;
        }

        RHIPipeline* GetExposureHistogramBuildPipeline() override
        {
            return EnsureExposureComputePipelines()
                ? m_exposureHistogramBuildPipeline.Get() : nullptr;
        }

        RHIPipeline* GetExposureAdaptationPipeline() override
        {
            return EnsureExposureComputePipelines()
                ? m_exposureAdaptationPipeline.Get() : nullptr;
        }

        RHIPipeline* GetTransmissionDepthPyramidPipeline() override
        {
            if (m_transmissionDepthPyramidPipeline)
            {
                return m_transmissionDepthPyramidPipeline.Get();
            }
            if (!m_device || !m_loader ||
                !m_programs[static_cast<size_t>(PostProcessEffect::OpaqueSceneColorPyramid)].vertex ||
                !m_layouts[static_cast<size_t>(PostProcessLayout::OpaqueSceneColorPyramid)].layout.Get())
            {
                SetLastError(
                    "Transmission depth pyramid requires initialized fullscreen shader, layout, device, and provider resources");
                return nullptr;
            }

            if (!m_transmissionDepthPyramidPixelShader)
            {
                RenderShaderLoadDesc shader;
                shader.path = m_shaderDirectory + "/Translucency/TransmissionDepthPyramid.hlsl";
                shader.entryPoint = "PSMain";
                shader.stage = RHIShaderStage::Pixel;
                shader.backend = m_device->GetBackendType();
                if (shader.backend == RHIBackendType::DX11)
                {
                    shader.targetProfile = "ps_5_0";
                }

                auto loaded = m_loader->LoadFromFile(m_device, shader);
                if (!loaded.compileResult.success || !loaded.shader)
                {
                    SetLastError("Transmission depth pyramid shader unavailable: " +
                                 loaded.compileResult.errorMessage);
                    return nullptr;
                }
                m_transmissionDepthPyramidPixelShader = loaded.shader;
                m_transmissionDepthPyramidMetadata =
                    std::make_unique<ShaderProgramMetadata>(
                        std::move(loaded.compileResult));
            }

            RHIGraphicsPipelineDesc desc;
            desc.vertexShader = m_programs[static_cast<size_t>(PostProcessEffect::OpaqueSceneColorPyramid)].vertex.Get();
            desc.pixelShader = m_transmissionDepthPyramidPixelShader.Get();
            desc.pipelineLayout = m_layouts[static_cast<size_t>(PostProcessLayout::OpaqueSceneColorPyramid)].layout.Get();
            desc.debugName = "TransmissionDepthPyramidPipeline";
            desc.rasterizerState = RHIRasterizerState::Default();
            desc.rasterizerState.cullMode = RHICullMode::None;
            desc.depthStencilState = RHIDepthStencilState::Disabled();
            desc.blendState = RHIBlendState::Default();
            desc.numRenderTargets = 1;
            desc.renderTargetFormats[0] = RHIFormat::R32_FLOAT;
            desc.depthStencilFormat = RHIFormat::Unknown;
            desc.primitiveTopology = RHIPrimitiveTopology::TriangleList;

            const uint64 hash = ComputeGraphicsPipelineStateHash(
                desc, m_device->GetBackendType(), MaterialPipelineVariant::Transparent, RVX_PIPELINE_PURPOSE_DEFAULT,
                {m_programs[static_cast<size_t>(PostProcessEffect::OpaqueSceneColorPyramid)].identity.vertexProgramHash,
                    ComputeShaderProgramHash(m_transmissionDepthPyramidMetadata.get())});
            const RHIPipelineRef* const cached = m_store->Find(hash);
            if (cached != nullptr)
            {
                ReportAuxiliary(PostProcessAuxiliaryOutcome::Hit);
                m_transmissionDepthPyramidPipeline = (*cached);
                return m_transmissionDepthPyramidPipeline.Get();
            }

            ReportAuxiliary(PostProcessAuxiliaryOutcome::Miss);
            m_transmissionDepthPyramidPipeline = m_device->CreateGraphicsPipeline(desc);
            if (!m_transmissionDepthPyramidPipeline)
            {
                SetLastError("Backend rejected transmission depth pyramid pipeline");
                return nullptr;
            }

            ReportAuxiliary(PostProcessAuxiliaryOutcome::Created);
            m_store->Store(hash, m_transmissionDepthPyramidPipeline);
            return m_transmissionDepthPyramidPipeline.Get();
        }

        RHIPipeline* GetTransparentTemporalCandidateResolvePipeline() override
        {
            if (!m_device || !m_loader || !m_programs[static_cast<size_t>(PostProcessEffect::Outline)].vertex) return nullptr;
            auto& shader = m_transparentTemporalCandidateShader;
            if (!shader)
            {
                RenderShaderLoadDesc request;
                request.path = m_shaderDirectory + "/PostProcess/TransparentTemporalResolve.hlsl";
                request.entryPoint = "PSRaw";
                request.stage = RHIShaderStage::Pixel;
                request.backend = m_device->GetBackendType();
                if (request.backend == RHIBackendType::DX11) request.targetProfile = "ps_5_0";
                auto loaded = m_loader->LoadFromFile(m_device, request);
                if (!loaded.compileResult.success || !loaded.shader)
                {
                    SetLastError("Transparent temporal admission shader unavailable: " + loaded.compileResult.errorMessage);
                    return nullptr;
                }
                shader = loaded.shader;
                m_transparentTemporalCandidateMetadata =
                    std::make_unique<ShaderProgramMetadata>(std::move(loaded.compileResult));
            }
            if (!m_transparentTemporalCandidateSetLayout)
            {
                RHIDescriptorSetLayoutDesc desc;
                desc.debugName = "TransparentTemporalCandidateSetLayout";
                for (uint32 i = 0; i < 7; ++i)
                    desc.AddBinding(i, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
                desc.AddBinding(7, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
                m_transparentTemporalCandidateSetLayout = m_device->CreateDescriptorSetLayout(desc);
                if (!m_transparentTemporalCandidateSetLayout) return nullptr;
            }
            if (!m_transparentTemporalCandidateLayout)
            {
                RHIPipelineLayoutDesc desc;
                desc.setLayouts.push_back(m_transparentTemporalCandidateSetLayout.Get());
                desc.debugName = "TransparentTemporalCandidateLayout";
                m_transparentTemporalCandidateLayout = m_device->CreatePipelineLayout(desc);
                if (!m_transparentTemporalCandidateLayout) return nullptr;
            }
            RHIGraphicsPipelineDesc desc;
            desc.vertexShader = m_programs[static_cast<size_t>(PostProcessEffect::Outline)].vertex.Get();
            desc.pixelShader = shader.Get();
            desc.pipelineLayout = m_transparentTemporalCandidateLayout.Get();
            desc.debugName = "TransparentTemporalAdmission";
            desc.rasterizerState = RHIRasterizerState::Default();
            desc.rasterizerState.cullMode = RHICullMode::None;
            desc.depthStencilState = RHIDepthStencilState::Disabled();
            desc.blendState = RHIBlendState::Default();
            desc.numRenderTargets = 3;
            desc.renderTargetFormats[0] = RHIFormat::RG16_FLOAT;
            desc.renderTargetFormats[1] = RHIFormat::R8_UNORM;
            desc.renderTargetFormats[2] = RHIFormat::R32_FLOAT;
            desc.depthStencilFormat = RHIFormat::Unknown;
            desc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
            const auto hash = ComputeGraphicsPipelineStateHash(
                desc, m_device->GetBackendType(), MaterialPipelineVariant::Transparent, 0x54525202u,
                {m_programs[static_cast<size_t>(PostProcessEffect::Outline)].identity.vertexProgramHash,
                    ComputeShaderProgramHash(m_transparentTemporalCandidateMetadata.get())});
            if (const RHIPipelineRef* const found = m_store->Find(hash); found != nullptr) return (*found).Get();
            auto pipeline = m_device->CreateGraphicsPipeline(desc);
            if (!pipeline) { SetLastError("Transparent temporal admission pipeline unavailable"); return nullptr; }
            ReportAuxiliary(PostProcessAuxiliaryOutcome::Created);
            m_store->Store(hash, pipeline);
            return pipeline.Get();
        }

        RHIPipeline* GetTransparentTemporalResolvePipeline(bool allowHistory) override
        {
            auto& requestedPipeline = allowHistory ? m_transparentTemporalResolvePipeline
                : m_transparentTemporalResolveNoHistoryPipeline;
            auto& requestedShader = allowHistory ? m_transparentTemporalResolvePixelShader
                : m_transparentTemporalResolveNoHistoryPixelShader;
            auto& requestedMetadata = allowHistory ? m_transparentTemporalResolveMetadata
                : m_transparentTemporalResolveNoHistoryMetadata;
            if (requestedPipeline)
                return requestedPipeline.Get();
            if (!m_device || !m_loader || !m_programs[static_cast<size_t>(PostProcessEffect::Outline)].vertex)
            {
                SetLastError("Transparent temporal resolve requires initialized shader/device resources");
                return nullptr;
            }
            if (!requestedShader)
            {
                RenderShaderLoadDesc shader;
                shader.path = m_shaderDirectory + "/PostProcess/TransparentTemporalResolve.hlsl";
                shader.entryPoint = allowHistory ? "PSMain" : "PSNoHistory";
                shader.stage = RHIShaderStage::Pixel;
                shader.backend = m_device->GetBackendType();
                if (m_device->GetBackendType() == RHIBackendType::DX11)
                    shader.targetProfile = "ps_5_0";
                auto loaded = m_loader->LoadFromFile(m_device, shader);
                if (!loaded.compileResult.success || !loaded.shader)
                {
                    SetLastError("Transparent temporal resolve shader unavailable: " +
                                 loaded.compileResult.errorMessage);
                    return nullptr;
                }
                requestedShader = loaded.shader;
                requestedMetadata =
                    std::make_unique<ShaderProgramMetadata>(std::move(loaded.compileResult));
            }
            if (!m_transparentTemporalResolveSetLayout)
            {
                RHIDescriptorSetLayoutDesc desc;
                desc.debugName = "TransparentTemporalResolveSetLayout";
                for (uint32 slot = 0; slot < 5; ++slot)
                    desc.AddBinding(slot, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
                m_transparentTemporalResolveSetLayout = m_device->CreateDescriptorSetLayout(desc);
                if (!m_transparentTemporalResolveSetLayout)
                {
                    SetLastError("Transparent temporal resolve descriptor layout unavailable");
                    return nullptr;
                }
            }
            if (!m_transparentTemporalResolveLayout)
            {
                RHIPipelineLayoutDesc desc;
                desc.setLayouts.push_back(m_transparentTemporalResolveSetLayout.Get());
                desc.debugName = "TransparentTemporalResolveLayout";
                m_transparentTemporalResolveLayout = m_device->CreatePipelineLayout(desc);
                if (!m_transparentTemporalResolveLayout)
                {
                    SetLastError("Transparent temporal resolve pipeline layout unavailable");
                    return nullptr;
                }
            }
            RHIGraphicsPipelineDesc desc;
            desc.vertexShader = m_programs[static_cast<size_t>(PostProcessEffect::Outline)].vertex.Get();
            desc.pixelShader = requestedShader.Get();
            desc.pipelineLayout = m_transparentTemporalResolveLayout.Get();
            desc.debugName = "TransparentTemporalResolve";
            desc.rasterizerState = RHIRasterizerState::Default();
            desc.rasterizerState.cullMode = RHICullMode::None;
            desc.depthStencilState = RHIDepthStencilState::Disabled();
            desc.blendState = RHIBlendState::Default();
            desc.numRenderTargets = 3;
            desc.renderTargetFormats[0] = RHIFormat::RG16_FLOAT;
            desc.renderTargetFormats[1] = RHIFormat::R8_UNORM;
            desc.renderTargetFormats[2] = RHIFormat::R32_FLOAT;
            desc.depthStencilFormat = RHIFormat::Unknown;
            desc.primitiveTopology = RHIPrimitiveTopology::TriangleList;
            const uint64 hash = ComputeGraphicsPipelineStateHash(
                desc, m_device->GetBackendType(), MaterialPipelineVariant::Transparent,
                allowHistory ? 0x54525201u : 0x54525200u,
                {m_programs[static_cast<size_t>(PostProcessEffect::Outline)].identity.vertexProgramHash,
                    ComputeShaderProgramHash(requestedMetadata.get())});
            const RHIPipelineRef* const cached = m_store->Find(hash);
            if (cached != nullptr)
            {
                ReportAuxiliary(PostProcessAuxiliaryOutcome::Hit);
                requestedPipeline = (*cached);
                return requestedPipeline.Get();
            }
            ReportAuxiliary(PostProcessAuxiliaryOutcome::Miss);
            requestedPipeline = m_device->CreateGraphicsPipeline(desc);
            if (!requestedPipeline)
                SetLastError("Backend rejected transparent temporal resolve pipeline");
            else
            {
                ReportAuxiliary(PostProcessAuxiliaryOutcome::Created);
                m_store->Store(hash, requestedPipeline);
            }
            return requestedPipeline.Get();
        }

        void SetReady() noexcept override
        {
            m_ready = true;
        }

        void Reset() noexcept override
        {
            m_ready = false;
            m_loader = nullptr;
            m_shaderDirectory.clear();
            m_onAuxiliary = {};
            m_exposureAdaptationPipeline.Reset();
            m_exposureHistogramBuildPipeline.Reset();
            m_exposureHistogramClearPipeline.Reset();
            m_transmissionDepthPyramidPipeline.Reset();
            m_transparentTemporalResolveNoHistoryPipeline.Reset();
            m_transparentTemporalResolvePipeline.Reset();
            m_exposureComputePipelineLayout.Reset();
            m_exposureComputeSetLayout.Reset();
            m_transmissionDepthPyramidMetadata.reset();
            m_transmissionDepthPyramidPixelShader.Reset();
            m_transparentTemporalCandidateLayout.Reset();
            m_transparentTemporalCandidateMetadata.reset();
            m_transparentTemporalCandidateSetLayout.Reset();
            m_transparentTemporalCandidateShader.Reset();
            m_transparentTemporalResolveLayout.Reset();
            m_transparentTemporalResolveMetadata.reset();
            m_transparentTemporalResolveNoHistoryMetadata.reset();
            m_transparentTemporalResolveNoHistoryPixelShader.Reset();
            m_transparentTemporalResolvePixelShader.Reset();
            m_transparentTemporalResolveSetLayout.Reset();
            m_exposureAdaptationComputeShader.Reset();
            m_exposureHistogramBuildComputeShader.Reset();
            m_exposureHistogramClearComputeShader.Reset();
            m_defaults = {};
            m_defaultFormats = {};
            m_programs = {};
            m_layouts = {};
            m_device = nullptr;
            m_store = nullptr;
            m_onLookup = {};
        }

    private:
        void ReportAuxiliary(PostProcessAuxiliaryOutcome outcome,
            uint32 pipelineCount = 1, const char* error = nullptr)
        {
            if (m_onAuxiliary)
            {
                m_onAuxiliary({outcome, pipelineCount, error});
            }
        }

        void SetLastError(const std::string& error)
        {
            ReportAuxiliary(PostProcessAuxiliaryOutcome::Error, 0, error.c_str());
        }

        bool CreateExposureComputePipelineLayout()
        {
            if (!m_device || !m_device->GetCapabilities().supportsComputePipeline)
            {
                return false;
            }
            if (m_exposureComputeSetLayout && m_exposureComputePipelineLayout)
            {
                return true;
            }

            RHIDescriptorSetLayoutDesc setLayoutDesc;
            setLayoutDesc.debugName = "ExposureComputeSetLayout";
            setLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(1, RHIBindingType::SampledTexture, RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(2, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(3, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(4, RHIBindingType::StorageBuffer, RHIShaderStage::Compute);
            RHIDescriptorSetLayoutRef setLayout =
                m_device->CreateDescriptorSetLayout(setLayoutDesc);
            if (!setLayout)
            {
                SetLastError("Failed to create exposure compute descriptor set layout");
                return false;
            }

            RHIPipelineLayoutDesc layoutDesc;
            layoutDesc.debugName = "ExposureComputePipelineLayout";
            layoutDesc.setLayouts.push_back(setLayout.Get());
            RHIPipelineLayoutRef pipelineLayout = m_device->CreatePipelineLayout(layoutDesc);
            if (!pipelineLayout)
            {
                SetLastError("Failed to create exposure compute pipeline layout");
                return false;
            }

            m_exposureComputeSetLayout = std::move(setLayout);
            m_exposureComputePipelineLayout = std::move(pipelineLayout);
            return true;
        }

        bool EnsureExposureComputePipelines()
        {
            if (IsExposureComputePipelineReady())
            {
                return true;
            }
            if (!m_ready || !m_device ||
                !m_device->GetCapabilities().supportsComputePipeline ||
                !m_exposureHistogramClearComputeShader ||
                !m_exposureHistogramBuildComputeShader ||
                !m_exposureAdaptationComputeShader ||
                !CreateExposureComputePipelineLayout())
            {
                ReportAuxiliary(PostProcessAuxiliaryOutcome::DefaultError, 0,
                    "Exposure compute programs or layout are unavailable");
                return false;
            }

            const auto create = [this](RHIShader* shader, const char* debugName)
                -> RHIPipelineRef
            {
                RHIComputePipelineDesc descriptor;
                descriptor.computeShader = shader;
                descriptor.pipelineLayout = m_exposureComputePipelineLayout.Get();
                descriptor.debugName = debugName;
                RHIPipelineRef pipeline = m_device->CreateComputePipeline(descriptor);
                if (!pipeline)
                {
                    SetLastError(std::string("Backend failed to create ") + debugName);
                }
                return pipeline;
            };

            m_exposureHistogramClearPipeline = create(
                m_exposureHistogramClearComputeShader.Get(), "ExposureHistogramClearPipeline");
            m_exposureHistogramBuildPipeline = create(
                m_exposureHistogramBuildComputeShader.Get(), "ExposureHistogramBuildPipeline");
            m_exposureAdaptationPipeline = create(
                m_exposureAdaptationComputeShader.Get(), "ExposureAdaptationPipeline");
            if (!m_exposureHistogramClearPipeline || !m_exposureHistogramBuildPipeline ||
                !m_exposureAdaptationPipeline)
            {
                m_exposureHistogramClearPipeline.Reset();
                m_exposureHistogramBuildPipeline.Reset();
                m_exposureAdaptationPipeline.Reset();
                return false;
            }
            ReportAuxiliary(PostProcessAuxiliaryOutcome::Created, 3);
            return true;
        }

        PostProcessPipelineBinding AcquireImpl(PostProcessEffect effect, RHIFormat outputFormat)
        {
            const auto index = static_cast<size_t>(effect);
            if (!m_device || !m_store || index >= m_programs.size())
            {
                return {};
            }
            const auto& description = RVX_POST_PROCESS_EFFECTS[index];
            const auto& program = m_programs[index];
            const PostProcessLayoutBinding layout = GetLayout(description.layout);
            const auto desc = BuildPipelineDesc(effect, description, program, layout.layout.Get(), outputFormat);
            const std::string invalid = ValidatePipelineDesc(effect, description, desc);
            if (!invalid.empty())
            {
                Report(effect, PostProcessLookupOutcome::Invalid, 0, invalid.c_str());
                return {};
            }

            const GraphicsPipelineLayoutHashExtension extension{
                layout.setLayout->GetEntries()
            };
            const auto extensions = effect == PostProcessEffect::WeightedOITComposite
                ? std::span<const GraphicsPipelineLayoutHashExtension>(&extension, 1)
                : std::span<const GraphicsPipelineLayoutHashExtension>{};
            const uint64 hash = ComputeGraphicsPipelineStateHash(
                desc, m_device->GetBackendType(), MaterialPipelineVariant::Transparent,
                description.purpose, program.identity, extensions);

            PostProcessPipelineBinding binding;
            binding.layout = layout.layout;
            binding.setLayout = layout.setLayout;
            binding.vertexShader = program.vertex;
            binding.pixelShader = program.pixel;
            if (const RHIPipelineRef* cached = m_store->Find(hash))
            {
                binding.pipeline = *cached;
                Report(effect, PostProcessLookupOutcome::Hit, hash, nullptr);
                return binding;
            }

            binding.pipeline = m_device->CreateGraphicsPipeline(desc);
            if (!binding.pipeline)
            {
                const std::string error = std::string("Backend failed to create ") +
                    description.effectName + " pipeline";
                Report(effect, PostProcessLookupOutcome::CreationFailed, hash, error.c_str());
                return {};
            }
            m_store->Store(hash, binding.pipeline);
            Report(effect, PostProcessLookupOutcome::Created, hash, nullptr);
            return binding;
        }

        void Report(PostProcessEffect effect, PostProcessLookupOutcome outcome,
                    uint64 hash, const char* error)
        {
            if (m_onLookup)
            {
                m_onLookup({effect, outcome, hash, error});
            }
        }

        RenderShaderProgramLoader* m_loader = nullptr;
        std::string m_shaderDirectory;
        std::function<void(const PostProcessAuxiliaryEvent&)> m_onAuxiliary;
        RHIShaderRef m_exposureHistogramClearComputeShader;
        RHIShaderRef m_exposureHistogramBuildComputeShader;
        RHIShaderRef m_exposureAdaptationComputeShader;
        RHIShaderRef m_transmissionDepthPyramidPixelShader;
        std::unique_ptr<ShaderProgramMetadata> m_transmissionDepthPyramidMetadata;
        RHIPipelineRef m_transmissionDepthPyramidPipeline;
        RHIShaderRef m_transparentTemporalResolvePixelShader;
        RHIPipelineLayoutRef m_transparentTemporalCandidateLayout;
        RHIDescriptorSetLayoutRef m_transparentTemporalCandidateSetLayout;
        std::unique_ptr<ShaderProgramMetadata> m_transparentTemporalResolveMetadata;
        RHIDescriptorSetLayoutRef m_transparentTemporalResolveSetLayout;
        RHIPipelineLayoutRef m_transparentTemporalResolveLayout;
        RHIPipelineRef m_transparentTemporalResolvePipeline;
        RHIShaderRef m_transparentTemporalResolveNoHistoryPixelShader;
        std::unique_ptr<ShaderProgramMetadata> m_transparentTemporalResolveNoHistoryMetadata;
        RHIPipelineRef m_transparentTemporalResolveNoHistoryPipeline;
        RHIDescriptorSetLayoutRef m_exposureComputeSetLayout;
        RHIPipelineLayoutRef m_exposureComputePipelineLayout;
        RHIPipelineRef m_exposureHistogramClearPipeline;
        RHIPipelineRef m_exposureHistogramBuildPipeline;
        RHIPipelineRef m_exposureAdaptationPipeline;
        RHIShaderRef m_transparentTemporalCandidateShader;
        std::unique_ptr<ShaderProgramMetadata> m_transparentTemporalCandidateMetadata;
        IRHIDevice* m_device = nullptr;
        PipelineStateStore* m_store = nullptr;
        std::function<void(const PostProcessLookupEvent&)> m_onLookup;
        std::array<ProgramPair, static_cast<size_t>(PostProcessEffect::Count)> m_programs;
        std::array<PostProcessLayoutBinding, static_cast<size_t>(PostProcessLayout::Count)> m_layouts;
        std::array<PostProcessPipelineBinding, static_cast<size_t>(PostProcessEffect::Count)> m_defaults;
        std::array<RHIFormat, static_cast<size_t>(PostProcessEffect::Count)> m_defaultFormats{};
        bool m_ready = false;
    };
} // namespace

bool PostProcessPipelineBinding::RetainForSubmission(RenderGraphPassContext& context) const
{
    return IsComplete() &&
        context.RetainSubmissionResource(Ref<RefCounted>(pipeline)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(layout)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(setLayout)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(vertexShader)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(pixelShader));
}

bool ExposureComputeBinding::RetainForSubmission(RenderGraphPassContext& context) const
{
    return IsComplete() &&
        context.RetainSubmissionResource(Ref<RefCounted>(pipeline)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(layout)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(setLayout)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(computeShader));
}

std::unique_ptr<IPostProcessPipelines> CreatePostProcessPipelines()
{
    return std::make_unique<PostProcessPipelines>();
}
} // namespace RVX
