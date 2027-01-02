#include "Render/Pipelines/LightingEffectPipelines.h"

#include "Render/Graph/RenderGraph.h"
#include "Render/Pipelines/GraphicsPipelineStateHash.h"
#include "Render/Pipelines/PipelineStateStore.h"
#include "Render/Pipelines/RenderShaderProgramLoader.h"

#include <array>
#include <utility>

namespace RVX
{
namespace
{
    struct StageDescription
    {
        const char* entryPoint;
        const char* diagnostic;
        const char* pipelineName;
    };

    constexpr std::array<StageDescription, 5> GTAOStages{{
        {"PSSurface", "surface reconstruction", "GTAOSurfacePipeline"},
        {"PSHorizon", "horizon integration", "GTAOHorizonPipeline"},
        {"PSBilateralHorizontal", "bilateral horizontal", "GTAOBilateralHorizontalPipeline"},
        {"PSBilateralVertical", "bilateral vertical", "GTAOBilateralVerticalPipeline"},
        {"PSTemporal", "temporal resolve", "GTAOTemporalPipeline"},
    }};
    constexpr std::array<StageDescription, 4> FroxelStages{{
        {"CSInjectFroxels", "froxel volumetric injection compute shader", "FroxelVolumetricInjectionPipeline"},
        {"CSIntegrateFroxels", "froxel volumetric integration compute shader", "FroxelVolumetricIntegrationPipeline"},
        {"CSTemporalResolveFroxels", "froxel volumetric temporal compute shader", "FroxelVolumetricTemporalPipeline"},
        {"CSCompositeFroxels", "froxel volumetric composite compute shader", "FroxelVolumetricCompositePipeline"},
    }};

    constexpr size_t GTAOStageCount = GTAOStages.size();
    constexpr size_t FroxelStageCount = FroxelStages.size();
    constexpr uint32 RVX_LIGHTING_PIPELINE_PURPOSE = 0x50445354u;

    template <typename GraphContext>
    bool RetainBinding(const LightingEffectPipelineBinding& binding, GraphContext& context)
    {
        return binding.IsComplete() &&
            context.RetainSubmissionResource(Ref<RefCounted>(binding.pipeline)) &&
            context.RetainSubmissionResource(Ref<RefCounted>(binding.layout)) &&
            context.RetainSubmissionResource(Ref<RefCounted>(binding.setLayout)) &&
            context.RetainSubmissionResource(Ref<RefCounted>(binding.shader)) &&
            (!binding.pixelShader ||
             context.RetainSubmissionResource(Ref<RefCounted>(binding.pixelShader)));
    }

    class LightingEffectPipelines final : public ILightingEffectPipelines
    {
    public:
        void Configure(IRHIDevice& device, PipelineStateStore& store,
            std::function<void(const LightingEffectPipelineFeedback&)> feedback) override
        {
            Reset();
            m_device = &device;
            m_store = &store;
            m_feedback = std::move(feedback);
        }

        bool LoadFroxelPrograms(RenderShaderProgramLoader& loader,
                                const RenderShaderLoadDesc& request) override
        {
            for (size_t i = 0; i < FroxelStages.size(); ++i)
            {
                RenderShaderLoadResult loaded;
                if (!LoadShader(loader, request, FroxelStages[i].entryPoint,
                                FroxelStages[i].diagnostic, loaded))
                {
                    return false;
                }
                m_froxelShaders[i] = std::move(loaded.shader);
            }
            return true;
        }

        bool LoadGTAOPrograms(RenderShaderProgramLoader& loader,
                              const RenderShaderLoadDesc& request,
                              const RHIShaderRef& fullscreenVertex, uint64 vertexHash) override
        {
            m_fullscreenVertex = fullscreenVertex;
            m_fullscreenVertexHash = vertexHash;
            for (size_t i = 0; i < GTAOStages.size(); ++i)
            {
                RenderShaderLoadResult loaded;
                if (!LoadShader(loader, request, GTAOStages[i].entryPoint,
                    std::string("GTAO ") + GTAOStages[i].diagnostic + " pixel shader",
                    loaded))
                {
                    return false;
                }
                m_gtaoProgramHashes[i] = ComputeShaderProgramHash(&loaded.compileResult);
                m_gtaoShaders[i] = std::move(loaded.shader);
            }
            return true;
        }

        bool CreateGTAOLayout() override
        {
            RHIDescriptorSetLayoutDesc setLayoutDesc;
            setLayoutDesc.debugName = "GTAOSetLayout";
            setLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
            // depth, optional normal, intermediate AO, committed AO history,
            // optional velocity, committed depth history, and the shared sampler.
            for (uint32 binding = 1; binding <= 6; ++binding)
            {
                setLayoutDesc.AddBinding(binding, RHIBindingType::SampledTexture,
                                         RHIShaderStage::Pixel);
            }
            setLayoutDesc.AddBinding(7, RHIBindingType::Sampler, RHIShaderStage::Pixel);

            m_gtaoSetLayout = m_device->CreateDescriptorSetLayout(setLayoutDesc);
            if (!m_gtaoSetLayout)
            {
                ReportError("Failed to create GTAO descriptor set layout");
                return false;
            }

            RHIPipelineLayoutDesc layoutDesc;
            layoutDesc.debugName = "GTAOPipelineLayout";
            layoutDesc.setLayouts.push_back(m_gtaoSetLayout.Get());
            m_gtaoPipelineLayout = m_device->CreatePipelineLayout(layoutDesc);
            if (!m_gtaoPipelineLayout)
            {
                ReportError("Failed to create GTAO pipeline layout");
                return false;
            }

            return true;
        }

        bool PrewarmGTAO() override
        {
            bool complete = true;
            for (size_t i = 0; i < GTAOStages.size(); ++i)
            {
                const RHIFormat format = i == 0 ? RHIFormat::R32_FLOAT : RHIFormat::R8_UNORM;
                m_gtaoPipelines[i] = CreateGTAOPipeline(i, format);
                complete = complete && static_cast<bool>(m_gtaoPipelines[i]);
            }
            return complete;
        }

        void SetReady() noexcept override
        {
            m_ready = true;
        }

        void Reset() noexcept override
        {
            m_gtaoPipelines = {};
            m_froxelPipelines = {};
            m_gtaoPipelineLayout.Reset();
            m_gtaoSetLayout.Reset();
            m_froxelLayout.Reset();
            m_froxelSetLayout.Reset();
            m_gtaoShaders = {};
            m_froxelShaders = {};
            m_fullscreenVertex.Reset();
            m_fullscreenVertexHash = 0;
            m_gtaoProgramHashes = {};
            m_gtaoPipelineHashes = {};
            m_device = nullptr;
            m_store = nullptr;
            m_feedback = {};
            m_ready = false;
        }

        bool IsGTAOReady() const noexcept override
        {
            return m_ready && m_gtaoPipelineLayout && m_gtaoSetLayout &&
                EveryStageAvailable(m_gtaoPipelines);
        }

        LightingEffectPipelineBinding GetGTAOBinding(GTAOPipelineStage stage) const override
        {
            const auto index = static_cast<size_t>(stage);
            if (!IsGTAOReady() || index >= GTAOStageCount)
            {
                return {};
            }
            return {m_gtaoPipelines[index], m_gtaoPipelineLayout, m_gtaoSetLayout,
                m_fullscreenVertex, m_gtaoShaders[index]};
        }

        RHIPipeline* GetGTAOPipeline(GTAOPipelineStage stage) const noexcept override
        {
            return m_gtaoPipelines[static_cast<size_t>(stage)].Get();
        }
        RHIPipelineLayout* GetGTAOLayout() const noexcept override
        {
            return m_gtaoPipelineLayout.Get();
        }
        RHIDescriptorSetLayout* GetGTAOSetLayout() const noexcept override
        {
            return m_gtaoSetLayout.Get();
        }
        uint64 GetGTAOProgramHash(GTAOPipelineStage stage) const noexcept override
        {
            return m_gtaoProgramHashes[static_cast<size_t>(stage)];
        }
        uint64 GetGTAOPipelineHash(GTAOPipelineStage stage) const noexcept override
        {
            return m_gtaoPipelineHashes[static_cast<size_t>(stage)];
        }

        bool IsFroxelReady() const noexcept override
        {
            return m_ready && m_froxelLayout && m_froxelSetLayout &&
                EveryStageAvailable(m_froxelPipelines);
        }

        LightingEffectPipelineBinding GetFroxelBinding(FroxelPipelineStage stage) const override
        {
            const auto index = static_cast<size_t>(stage);
            if (!IsFroxelReady() || index >= FroxelStageCount)
            {
                return {};
            }
            return {m_froxelPipelines[index], m_froxelLayout, m_froxelSetLayout,
                m_froxelShaders[index], {}};
        }

        RHIPipeline* AcquireFroxelPipeline(FroxelPipelineStage stage) override
        {
            return EnsureFroxelPipelines()
                ? m_froxelPipelines[static_cast<size_t>(stage)].Get() : nullptr;
        }
        RHIPipelineLayout* GetFroxelLayout() const noexcept override
        {
            return m_froxelLayout.Get();
        }
        RHIDescriptorSetLayout* GetFroxelSetLayout() const noexcept override
        {
            return m_froxelSetLayout.Get();
        }

    private:
        template <typename T, size_t N>
        static bool EveryStageAvailable(const std::array<T, N>& entries)
        {
            for (const auto& entry : entries)
            {
                if (!entry)
                {
                    return false;
                }
            }
            return true;
        }

        bool LoadShader(RenderShaderProgramLoader& loader, const RenderShaderLoadDesc& request,
                        const char* entryPoint, const std::string& diagnostic,
                        RenderShaderLoadResult& out)
        {
            RenderShaderLoadDesc stageRequest = request;
            stageRequest.entryPoint = entryPoint;
            out = loader.LoadFromFile(m_device, stageRequest);
            if (!out.compileResult.success)
            {
                ReportError("Failed to compile " + diagnostic + ": " +
                    out.compileResult.errorMessage);
                return false;
            }
            if (!out.shader)
            {
                ReportError("Failed to create " + diagnostic);
                return false;
            }
            return true;
        }

        void Report(const LightingEffectPipelineFeedback& feedback) const
        {
            if (m_feedback)
            {
                m_feedback(feedback);
            }
        }

        void ReportError(std::string error, bool onlyIfNoError = false) const
        {
            LightingEffectPipelineFeedback feedback;
            feedback.error = std::move(error);
            feedback.onlyIfNoError = onlyIfNoError;
            Report(feedback);
        }

        RHIPipelineRef CreateGTAOPipeline(size_t stage, RHIFormat format)
        {
            const StageDescription& description = GTAOStages[stage];
            if (!m_fullscreenVertex || !m_gtaoShaders[stage] || !m_gtaoPipelineLayout)
            {
                ReportError(std::string("Cannot create GTAO ") + description.diagnostic +
                    " pipeline from incomplete expected output-format state");
                return {};
            }

            RHIGraphicsPipelineDesc desc;
            desc.vertexShader = m_fullscreenVertex.Get();
            desc.pixelShader = m_gtaoShaders[stage].Get();
            desc.pipelineLayout = m_gtaoPipelineLayout.Get();
            desc.debugName = description.pipelineName;
            desc.rasterizerState = RHIRasterizerState::Default();
            desc.rasterizerState.cullMode = RHICullMode::None;
            desc.depthStencilState = RHIDepthStencilState::Disabled();
            desc.blendState = RHIBlendState::Default();
            desc.numRenderTargets = 1;
            desc.renderTargetFormats[0] = format;
            desc.depthStencilFormat = RHIFormat::Unknown;
            desc.primitiveTopology = RHIPrimitiveTopology::TriangleList;

            const uint64 stateHash = ComputeGraphicsPipelineStateHash(
                desc, m_device->GetBackendType(), MaterialPipelineVariant::Transparent,
                RVX_LIGHTING_PIPELINE_PURPOSE,
                {m_fullscreenVertexHash, m_gtaoProgramHashes[stage]});
            m_gtaoPipelineHashes[stage] = stateHash;
            LightingEffectPipelineFeedback feedback;
            feedback.stateHash = stateHash;
            if (const RHIPipelineRef* cached = m_store->Find(stateHash))
            {
                feedback.cacheHits = 1;
                Report(feedback);
                return *cached;
            }

            feedback.cacheMisses = 1;
            RHIPipelineRef pipeline = m_device->CreateGraphicsPipeline(desc);
            if (!pipeline)
            {
                feedback.error = std::string("Backend failed to create GTAO ") +
                    description.diagnostic + " pipeline";
            }
            else
            {
                m_store->Store(stateHash, pipeline);
                feedback.created = 1;
            }
            Report(feedback);
            return pipeline;
        }

        bool EnsureFroxelPipelines()
        {
            if (IsFroxelReady())
            {
                return true;
            }
            if (!m_ready || m_device == nullptr ||
                !m_device->GetCapabilities().supportsComputePipeline ||
                !EveryStageAvailable(m_froxelShaders) || !CreateFroxelVolumetricLayout())
            {
                ReportError(
                    "Froxel volumetric lighting requires cooked compute programs and a native compute pipeline",
                    true);
                return false;
            }

            std::array<RHIPipelineRef, FroxelStages.size()> pipelines;
            for (size_t i = 0; i < FroxelStages.size(); ++i)
            {
                RHIComputePipelineDesc desc;
                desc.computeShader = m_froxelShaders[i].Get();
                desc.pipelineLayout = m_froxelLayout.Get();
                desc.debugName = FroxelStages[i].pipelineName;
                pipelines[i] = m_device->CreateComputePipeline(desc);
                if (!pipelines[i])
                {
                    ReportError(std::string("Backend failed to create ") + desc.debugName);
                }
            }
            if (!EveryStageAvailable(pipelines))
            {
                return false;
            }

            m_froxelPipelines = std::move(pipelines);
            LightingEffectPipelineFeedback feedback;
            feedback.created = static_cast<uint32>(FroxelStages.size());
            Report(feedback);
            return true;
        }

        bool CreateFroxelVolumetricLayout()
        {
            if (!m_device || !m_device->GetCapabilities().supportsComputePipeline)
            {
                return false;
            }
            if (m_froxelSetLayout && m_froxelLayout)
            {
                return true;
            }

            // One closed descriptor ABI is deliberately shared by injection,
            // integration, temporal resolve, and HDR composite.  Stage-specific
            // inputs are bound at stable slots; a stage never reinterprets an SRV as
            // a UAV.  This keeps DX12/Vulkan/Metal reflection and graph lifetime
            // rules identical for the complete primitive.
            RHIDescriptorSetLayoutDesc setLayoutDesc;
            setLayoutDesc.debugName = "FroxelVolumetricLightingSetLayout";
            setLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(1, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute); // device depth
            setLayoutDesc.AddBinding(2, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute); // directional CSM
            setLayoutDesc.AddBinding(3, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute); // local shadow atlas
            setLayoutDesc.AddBinding(4, RHIBindingType::UniformBuffer,
                                     RHIShaderStage::Compute); // light constants
            setLayoutDesc.AddBinding(5, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Compute); // point lights
            setLayoutDesc.AddBinding(6, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Compute); // spot lights
            setLayoutDesc.AddBinding(7, RHIBindingType::UniformBuffer,
                                     RHIShaderStage::Compute); // clustered constants
            setLayoutDesc.AddBinding(8, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Compute); // clusters
            setLayoutDesc.AddBinding(9, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Compute); // cluster indices
            setLayoutDesc.AddBinding(10, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute); // current froxel input
            setLayoutDesc.AddBinding(11, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute); // committed history
            setLayoutDesc.AddBinding(12, RHIBindingType::StorageTexture,
                                     RHIShaderStage::Compute); // froxel output
            setLayoutDesc.AddBinding(13, RHIBindingType::StorageTexture,
                                     RHIShaderStage::Compute); // HDR output
            setLayoutDesc.AddBinding(14, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute); // HDR input
            setLayoutDesc.AddBinding(15, RHIBindingType::Sampler,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(16, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Compute); // committed HDR producer exposure

            RHIDescriptorSetLayoutRef setLayout =
                m_device->CreateDescriptorSetLayout(setLayoutDesc);
            if (!setLayout)
            {
                ReportError("Failed to create froxel-volumetric descriptor set layout");
                return false;
            }

            RHIPipelineLayoutDesc layoutDesc;
            layoutDesc.debugName = "FroxelVolumetricLightingPipelineLayout";
            layoutDesc.setLayouts.push_back(setLayout.Get());
            RHIPipelineLayoutRef pipelineLayout = m_device->CreatePipelineLayout(layoutDesc);
            if (!pipelineLayout)
            {
                ReportError("Failed to create froxel-volumetric pipeline layout");
                return false;
            }

            m_froxelSetLayout = std::move(setLayout);
            m_froxelLayout = std::move(pipelineLayout);
            return true;
        }

        IRHIDevice* m_device = nullptr;
        PipelineStateStore* m_store = nullptr;
        std::function<void(const LightingEffectPipelineFeedback&)> m_feedback;
        RHIShaderRef m_fullscreenVertex;
        uint64 m_fullscreenVertexHash = 0;
        std::array<RHIShaderRef, GTAOStageCount> m_gtaoShaders;
        std::array<uint64, GTAOStageCount> m_gtaoProgramHashes{};
        std::array<uint64, GTAOStageCount> m_gtaoPipelineHashes{};
        std::array<RHIPipelineRef, GTAOStageCount> m_gtaoPipelines;
        RHIPipelineLayoutRef m_gtaoPipelineLayout;
        RHIDescriptorSetLayoutRef m_gtaoSetLayout;
        std::array<RHIShaderRef, FroxelStageCount> m_froxelShaders;
        std::array<RHIPipelineRef, FroxelStageCount> m_froxelPipelines;
        RHIPipelineLayoutRef m_froxelLayout;
        RHIDescriptorSetLayoutRef m_froxelSetLayout;
        bool m_ready = false;
    };
} // namespace

bool LightingEffectPipelineBinding::RetainForSubmission(RenderGraphBuilder& builder) const
{
    return RetainBinding(*this, builder);
}

bool LightingEffectPipelineBinding::RetainForSubmission(RenderGraphPassContext& context) const
{
    return RetainBinding(*this, context);
}

std::unique_ptr<ILightingEffectPipelines> CreateLightingEffectPipelines()
{
    return std::make_unique<LightingEffectPipelines>();
}
} // namespace RVX
