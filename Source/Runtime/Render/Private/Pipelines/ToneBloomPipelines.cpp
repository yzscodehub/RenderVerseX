#include "Render/Pipelines/ToneBloomPipelines.h"

#include "Render/Graph/RenderGraph.h"
#include "Render/Pipelines/GraphicsPipelineStateHash.h"
#include "Render/Pipelines/PipelineStateStore.h"
#include "Render/Pipelines/RenderShaderProgramLoader.h"

#include <utility>

namespace RVX
{
namespace
{
    constexpr uint32 RVX_TONE_BLOOM_PIPELINE_PURPOSE = 0x50445354u;

    bool LoadShader(
        RenderShaderProgramLoader& loader, IRHIDevice& device,
        const RenderShaderLoadDesc& desc, const char* name,
        RenderShaderLoadResult& out, std::string& error)
    {
        RenderShaderLoadResult result = loader.LoadFromFile(&device, desc);
        if (!result.compileResult.success)
        {
            error = std::string("Failed to compile ") + name + ": " +
                result.compileResult.errorMessage;
            return false;
        }
        if (!result.shader)
        {
            error = std::string("Failed to create ") + name;
            return false;
        }
        out = std::move(result);
        return true;
    }

    class ToneBloomPipelines final : public IToneBloomPipelines
    {
    public:
        void Configure(
            IRHIDevice& device, PipelineStateStore& store,
            std::function<void(const ToneBloomLookupEvent&)> onLookup) override
        {
            m_device = &device;
            m_store = &store;
            m_onLookup = std::move(onLookup);
        }

        bool LoadPrograms(
            RenderShaderProgramLoader& loader, const RenderShaderLoadDesc& fullscreenVertex,
            const RHIShaderRef& sharedVertex, uint64 sharedVertexHash,
            const std::string& bloomPath, std::string& error) override
        {
            m_fullscreenVertex = sharedVertex;
            m_fullscreenVertexHash = sharedVertexHash;
            RenderShaderLoadDesc pixel = fullscreenVertex;
            pixel.entryPoint = "PSMain";
            pixel.stage = RHIShaderStage::Pixel;
            if (pixel.backend == RHIBackendType::DX11)
            {
                pixel.targetProfile = "ps_5_0";
            }
            if (!LoadShader(loader, *m_device, pixel, "ToneMapping pixel shader",
                            m_tonePixel, error))
            {
                return false;
            }

            RenderShaderLoadDesc bloomVertex = fullscreenVertex;
            bloomVertex.path = bloomPath;
            pixel.path = bloomPath;
            return LoadShader(loader, *m_device, bloomVertex, "Bloom vertex shader",
                              m_bloomVertex, error) &&
                LoadShader(loader, *m_device, pixel, "Bloom pixel shader",
                           m_bloomPixel, error);
        }

        bool CreateLayout(ToneBloomEffect effect, std::string& error) override
        {
            const bool bloom = effect == ToneBloomEffect::Bloom;
            auto& binding = Default(effect);
            RHIDescriptorSetLayoutDesc setDesc;
            setDesc.debugName = bloom ? "BloomSetLayout" : "ExposurePostProcessSetLayout";
            setDesc.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
            setDesc.AddBinding(1, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
            setDesc.AddBinding(2, RHIBindingType::Sampler, RHIShaderStage::Pixel);
            setDesc.AddBinding(3, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
            if (bloom)
            {
                setDesc.AddBinding(4, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
                setDesc.AddBinding(5, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
            }
            setDesc.AddBinding(bloom ? 6u : 4u, RHIBindingType::ShaderResourceBuffer,
                               RHIShaderStage::Pixel);

            binding.setLayout = m_device->CreateDescriptorSetLayout(setDesc);
            if (!binding.setLayout)
            {
                error = bloom ? "Failed to create Bloom descriptor set layout" :
                    "Failed to create exposure post-process descriptor set layout";
                return false;
            }

            RHIPipelineLayoutDesc desc;
            desc.debugName = bloom ? "BloomPipelineLayout" : "ExposurePostProcessPipelineLayout";
            desc.setLayouts.push_back(binding.setLayout.Get());
            binding.layout = m_device->CreatePipelineLayout(desc);
            if (!binding.layout)
            {
                error = bloom ? "Failed to create Bloom pipeline layout" :
                    "Failed to create exposure post-process pipeline layout";
                return false;
            }
            return true;
        }

        bool Prewarm(ToneBloomEffect effect, RHIFormat outputFormat) override
        {
            auto& binding = Default(effect);
            const bool bloom = effect == ToneBloomEffect::Bloom;
            binding.vertexShader = bloom ? m_bloomVertex.shader : m_fullscreenVertex;
            binding.pixelShader = bloom ? m_bloomPixel.shader : m_tonePixel.shader;
            binding.pipeline = CreatePipeline(effect, binding, outputFormat);
            return static_cast<bool>(binding.pipeline);
        }

        bool IsReady() const noexcept override { return m_ready; }
        void SetReady() noexcept override { m_ready = true; }

        ToneBloomPipelineBinding GetDefault(ToneBloomEffect effect) const override
        {
            return effect == ToneBloomEffect::Bloom ? m_bloom : m_tone;
        }

        ToneBloomPipelineBinding Acquire(ToneBloomEffect effect, RHIFormat outputFormat) override
        {
            ToneBloomPipelineBinding binding = Default(effect);
            if (outputFormat != RHIFormat::Unknown)
            {
                binding.pipeline = CreatePipeline(effect, binding, outputFormat);
            }
            return binding;
        }

        uint64 GetVertexProgramHash(ToneBloomEffect effect) const override
        {
            return effect == ToneBloomEffect::Bloom
                ? ComputeShaderProgramHash(m_bloomVertex.shader ? &m_bloomVertex.compileResult : nullptr)
                : m_fullscreenVertexHash;
        }

        uint64 GetPixelProgramHash(ToneBloomEffect effect) const override
        {
            const auto& program = effect == ToneBloomEffect::Bloom ? m_bloomPixel : m_tonePixel;
            return ComputeShaderProgramHash(program.shader ? &program.compileResult : nullptr);
        }

        void Reset() noexcept override
        {
            m_ready = false;
            m_tone.pipeline.Reset();
            m_bloom.pipeline.Reset();
            m_tone.layout.Reset();
            m_bloom.layout.Reset();
            m_tone = {};
            m_bloom = {};
            m_fullscreenVertex.Reset();
            m_fullscreenVertexHash = ComputeShaderProgramHash(nullptr);
            m_tonePixel = {};
            m_bloomVertex = {};
            m_bloomPixel = {};
            m_device = nullptr;
            m_store = nullptr;
            m_onLookup = {};
        }

    private:
        ToneBloomPipelineBinding& Default(ToneBloomEffect effect) noexcept
        {
            return effect == ToneBloomEffect::Bloom ? m_bloom : m_tone;
        }

        RHIPipelineRef CreatePipeline(
            ToneBloomEffect effect, const ToneBloomPipelineBinding& binding,
            RHIFormat outputFormat)
        {
            const bool bloom = effect == ToneBloomEffect::Bloom;
            const char* error = nullptr;
            if (!binding.vertexShader)
            {
                error = bloom ? "Cannot create Bloom pipeline without vertex shader" :
                    "Cannot create ToneMapping pipeline without vertex shader";
            }
            else if (!binding.pixelShader)
            {
                error = bloom ? "Cannot create Bloom pipeline without pixel shader" :
                    "Cannot create ToneMapping pipeline without pixel shader";
            }
            else if (!binding.layout)
            {
                error = bloom ? "Cannot create Bloom pipeline without pipeline layout" :
                    "Cannot create ToneMapping pipeline without pipeline layout";
            }
            else if (outputFormat == RHIFormat::Unknown)
            {
                error = bloom ? "Cannot create Bloom pipeline with invalid render target format" :
                    "Cannot create ToneMapping pipeline with invalid render target format";
            }
            if (error)
            {
                Report({effect, ToneBloomLookupOutcome::Invalid, 0, error});
                return {};
            }

            RHIGraphicsPipelineDesc desc;
            desc.vertexShader = binding.vertexShader.Get();
            desc.pixelShader = binding.pixelShader.Get();
            desc.pipelineLayout = binding.layout.Get();
            desc.debugName = bloom ? "BloomPipeline" : "ToneMappingPipeline";
            desc.rasterizerState = RHIRasterizerState::Default();
            desc.rasterizerState.cullMode = RHICullMode::None;
            desc.depthStencilState = RHIDepthStencilState::Disabled();
            desc.blendState = RHIBlendState::Default();
            desc.numRenderTargets = 1;
            desc.renderTargetFormats[0] = outputFormat;
            desc.depthStencilFormat = RHIFormat::Unknown;
            desc.primitiveTopology = RHIPrimitiveTopology::TriangleList;

            const uint64 stateHash = ComputeGraphicsPipelineStateHash(
                desc, m_device->GetBackendType(), MaterialPipelineVariant::Transparent,
                RVX_TONE_BLOOM_PIPELINE_PURPOSE,
                {GetVertexProgramHash(effect), GetPixelProgramHash(effect)});
            if (const RHIPipelineRef* cached = m_store->Find(stateHash))
            {
                Report({effect, ToneBloomLookupOutcome::Hit, stateHash});
                return *cached;
            }
            RHIPipelineRef pipeline = m_device->CreateGraphicsPipeline(desc);
            if (!pipeline)
            {
                Report({effect, ToneBloomLookupOutcome::CreationFailed, stateHash,
                        bloom ? "Backend failed to create Bloom pipeline" :
                            "Backend failed to create ToneMapping pipeline"});
                return {};
            }
            m_store->Store(stateHash, pipeline);
            Report({effect, ToneBloomLookupOutcome::Created, stateHash});
            return pipeline;
        }

        void Report(const ToneBloomLookupEvent& event) const
        {
            if (m_onLookup)
            {
                m_onLookup(event);
            }
        }

        IRHIDevice* m_device = nullptr;
        PipelineStateStore* m_store = nullptr;
        std::function<void(const ToneBloomLookupEvent&)> m_onLookup;
        RHIShaderRef m_fullscreenVertex;
        uint64 m_fullscreenVertexHash = ComputeShaderProgramHash(nullptr);
        RenderShaderLoadResult m_tonePixel;
        RenderShaderLoadResult m_bloomVertex;
        RenderShaderLoadResult m_bloomPixel;
        ToneBloomPipelineBinding m_tone;
        ToneBloomPipelineBinding m_bloom;
        bool m_ready = false;
    };
}

bool ToneBloomPipelineBinding::RetainForSubmission(RenderGraphPassContext& context) const
{
    return context.RetainSubmissionResource(Ref<RefCounted>(pipeline)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(layout)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(setLayout)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(vertexShader)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(pixelShader));
}

std::unique_ptr<IToneBloomPipelines> CreateToneBloomPipelines()
{
    return std::make_unique<ToneBloomPipelines>();
}
} // namespace RVX
