#include "Render/Pipelines/RasterPipelines.h"

#include "Render/Graph/RenderGraph.h"
#include "Render/Pipelines/GraphicsPipelineStateHash.h"
#include "Render/Pipelines/PipelineStateStore.h"

#include <algorithm>
#include <array>
#include <unordered_map>
#include <utility>

namespace RVX
{
namespace
{
    constexpr uint32 RVX_PIPELINE_PURPOSE_DEFAULT = 0x50445354u; // PDST
    constexpr uint32 RVX_PIPELINE_PURPOSE_GPU_DRIVEN_DEFAULT = 0x47444546u; // GDEF
    constexpr uint32 RVX_PIPELINE_PURPOSE_GPU_DRIVEN_DEPTH = 0x47444550u; // GDEP
    constexpr uint32 RVX_PIPELINE_PURPOSE_GPU_SCENE_DEFAULT = 0x47534446u; // GSDF
    constexpr uint32 RVX_PIPELINE_PURPOSE_GPU_SCENE_DEPTH = 0x47534450u; // GSDP
    constexpr uint32 RVX_PIPELINE_PURPOSE_GPU_SCENE_INSTANCED_MATERIAL = 0x4753494Du; // GSIM
    constexpr uint32 RVX_PIPELINE_PURPOSE_INSTANCED_MATERIAL = 0x494D4154u; // IMAT
    constexpr uint32 RVX_PIPELINE_PURPOSE_MASKED_DEPTH = 0x4D444550u; // MDEP
    constexpr uint32 RVX_PIPELINE_PURPOSE_RIGID_DEPTH = 0x52444550u; // RDEP

    constexpr uint32 RVX_PIPELINE_PURPOSE_INSTANCED_LOCAL_SHADOW_DEPTH = 0x4C495348u; // LISH
    constexpr uint32 RVX_PIPELINE_PURPOSE_INSTANCED_SHADOW_DEPTH = 0x49534844u; // ISHD
    constexpr uint32 RVX_PIPELINE_PURPOSE_LOCAL_SHADOW_DEPTH = 0x4C534844u; // LSHD
    constexpr uint32 RVX_PIPELINE_PURPOSE_MASKED_LOCAL_SHADOW_DEPTH = 0x4C4D5348u; // LMSH
    constexpr uint32 RVX_PIPELINE_PURPOSE_MASKED_SHADOW_DEPTH = 0x4D534844u; // MSHD
    constexpr uint32 RVX_PIPELINE_PURPOSE_OBJECT_VELOCITY = 0x4F56454Cu; // OVEL
    constexpr uint32 RVX_PIPELINE_PURPOSE_RIGID_LOCAL_SHADOW_DEPTH = 0x4C525348u; // LRSH
    constexpr uint32 RVX_PIPELINE_PURPOSE_RIGID_SHADOW_DEPTH = 0x52534844u; // RSHD
    constexpr uint32 RVX_PIPELINE_PURPOSE_SHADOW_DEPTH = 0x53484457u; // SHDW
    constexpr uint32 RVX_PIPELINE_PURPOSE_UI = 0x5549504Cu; // UIPL
    constexpr uint32 RVX_PIPELINE_PURPOSE_WEIGHTED_OIT_ACCUMULATION = 0x574F4143u; // WOAC
    constexpr uint32 RVX_PIPELINE_PURPOSE_TRANSPORT_MAIN = 0x54563350u; // TV3P
    constexpr uint32 RVX_PIPELINE_PURPOSE_TRANSPORT_SURFACE = 0x54563353u; // TV3S
    constexpr uint32 RVX_PIPELINE_PURPOSE_TRANSPORT_MRT = 0x54563354u; // TV3T

    [[nodiscard]] bool IsProductionDeferredBackend(
        RHIBackendType backend) noexcept
    {
        return backend == RHIBackendType::DX12 ||
               backend == RHIBackendType::Vulkan ||
               backend == RHIBackendType::Metal;
    }

    [[nodiscard]] RHICullMode ToRHICullMode(MaterialCullMode cullMode) noexcept
    {
        return cullMode == MaterialCullMode::NoCull
            ? RHICullMode::None
            : RHICullMode::Back;
    }

    [[nodiscard]] RHIFrontFace ToRHIFrontFace(
        RHIBackendType backend,
        bool reverseWinding) noexcept
    {
        // Engine mesh assets use counter-clockwise object-space winding. The
        // RHI convention remains counter-clockwise on every backend. Vulkan's
        // positive-height viewport would classify an unadjusted clip-space CCW
        // triangle as clockwise, but ApplyBackendClipConvention() negates clip
        // Y before rasterization and restores the canonical RHI classification.
        // Invert it only for a negative world-space determinant. This remains
        // observable for no-cull materials because surface shaders consume
        // SV_IsFrontFace for double-sided lighting.
        (void)backend;
        const RHIFrontFace canonical = RHIFrontFace::CounterClockwise;
        if (!reverseWinding)
        {
            return canonical;
        }
        return canonical == RHIFrontFace::Clockwise
            ? RHIFrontFace::CounterClockwise
            : RHIFrontFace::Clockwise;
    }

    [[nodiscard]] bool IsValidSurfaceCullMode(MaterialCullMode cullMode) noexcept
    {
        return cullMode == MaterialCullMode::Back ||
               cullMode == MaterialCullMode::NoCull;
    }

    RHIDepthStencilState BuildDepthStencilState(bool reverseZ, bool depthWrite)
    {
        RHIDepthStencilState state = RHIDepthStencilState::Default();
        state.depthWriteEnable = depthWrite;
        state.depthCompareOp = reverseZ ? RHICompareOp::GreaterEqual : RHICompareOp::Less;
        return state;
    }

    void SetError(RasterPipelineFeedback& feedback, std::string error)
    {
        feedback.error = std::move(error);
    }

    uint64 ComputePipelineStateHash(
        const RasterPipelineInputs& inputs,
        const RHIGraphicsPipelineDesc& desc,
        MaterialPipelineVariant variant,
        uint32 purposeSalt = RVX_PIPELINE_PURPOSE_DEFAULT)
    {
        const auto shaderHash = [&inputs](const RHIShader* shader)
        {
            return inputs.getProgramHash
                ? inputs.getProgramHash(shader)
                : ComputeShaderProgramHash(nullptr);
        };
        const GraphicsPipelineShaderIdentity shaderIdentity{
            shaderHash(desc.vertexShader), shaderHash(desc.pixelShader)};
        std::array<GraphicsPipelineLayoutHashExtension, 3> extensions{};
        size_t extensionCount = 0;
        if (desc.pipelineLayout == inputs.skyboxLayout && inputs.skyboxSetLayout)
        {
            extensions[extensionCount++].entries = inputs.skyboxSetLayout->GetEntries();
        }
        if (desc.pipelineLayout == inputs.gpuSceneLayout && inputs.gpuSceneObjectLayout)
        {
            auto& extension = extensions[extensionCount++];
            extension.entries = inputs.gpuSceneObjectLayout->GetEntries();
            extension.includeResourceDataVolatility = true;
        }
        if (desc.pipelineLayout == inputs.uiLayout && inputs.uiSetLayout)
        {
            auto& extension = extensions[extensionCount++];
            extension.entries = inputs.uiSetLayout->GetEntries();
            extension.includePushConstants = true;
            extension.pushConstantSize = 16;
            extension.pushConstantStages =
                static_cast<uint32>(RHIShaderStage::Vertex | RHIShaderStage::Pixel);
        }
        return ComputeGraphicsPipelineStateHash(
            desc, inputs.device ? inputs.device->GetBackendType() : RHIBackendType::None,
            variant, purposeSalt, shaderIdentity,
            std::span{extensions.data(), extensionCount});
    }

    class RasterPipelines final : public IRasterPipelines
    {
    public:
        RasterPipelineBinding FindBinding(const RHIPipeline* pipeline) const override
        {
            const auto found = m_bindings.find(pipeline);
            return found == m_bindings.end() ? RasterPipelineBinding{} : found->second;
        }

        void ForgetLayout(
            const RHIPipelineLayout* layout, PipelineStateStore& stateStore) override
        {
            if (layout != nullptr)
            {
                const auto belongsToLayout = [layout](const auto& entry)
                {
                    return entry.second.layout.Get() == layout;
                };
                stateStore.RemoveMatching([this, &belongsToLayout](const RHIPipelineRef& pipeline)
                {
                    const auto found = m_bindings.find(pipeline.Get());
                    return found != m_bindings.end() && belongsToLayout(*found);
                });
                std::erase_if(m_bindings, belongsToLayout);
            }
        }

        void Reset() noexcept override
        {
            m_bindings.clear();
        }

        RHIGraphicsPipelineDesc BuildDefaultLitPipelineDesc(
            const RasterPipelineInputs& inputs,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) const override;

        RHIGraphicsPipelineDesc BuildGPUDrivenDefaultLitPipelineDesc(
            const RasterPipelineInputs& inputs,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode,
            bool reverseWinding) const override;

        RHIGraphicsPipelineDesc BuildDepthOnlyPipelineDesc(
            const RasterPipelineInputs& inputs,
            MaterialCullMode cullMode,
            bool reverseWinding) const override;

        RHIGraphicsPipelineDesc BuildInstancedMaterialDefaultLitPipelineDesc(
            const RasterPipelineInputs& inputs,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode,
            bool reverseWinding) const override;

        RHIGraphicsPipelineDesc BuildRigidDepthOnlyPipelineDesc(
            const RasterPipelineInputs& inputs,
            MaterialCullMode cullMode,
            bool reverseWinding) const override;

        RHIGraphicsPipelineDesc BuildGPUSceneDefaultLitPipelineDesc(
            const RasterPipelineInputs& inputs,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            bool instancedMaterial,
            MaterialCullMode cullMode,
            bool reverseWinding) const override;

        RHIGraphicsPipelineDesc BuildMaskedDepthOnlyPipelineDesc(
            const RasterPipelineInputs& inputs,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) const override;

        RHIGraphicsPipelineDesc BuildGPUDrivenDepthOnlyPipelineDesc(
            const RasterPipelineInputs& inputs,
            MaterialCullMode cullMode,
            bool reverseWinding) const override;

        RHIGraphicsPipelineDesc BuildGPUSceneDepthOnlyPipelineDesc(
            const RasterPipelineInputs& inputs,
            MaterialCullMode cullMode,
            bool reverseWinding) const override;

        RHIGraphicsPipelineDesc MakeForwardSurfaceDataPipelineDesc(
            const RasterPipelineInputs& inputs,
            RHIGraphicsPipelineDesc pipelineDesc,
            const char* debugName) const override;

        RHIGraphicsPipelineDesc MakeGBufferPipelineDesc(
            const RasterPipelineInputs& inputs,
            RHIGraphicsPipelineDesc pipelineDesc,
            const char* debugName) const override;

        RHIPipelineRef GetOrCreateDefaultLitPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialPipelineVariant variant,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            bool updatePrimaryStats,
            RHIShader* pixelShaderOverride,
            bool reactiveMaskMrt) override;

        RHIPipelineRef GetOrCreateGPUDrivenDefaultLitPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialPipelineVariant variant,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode,
            bool reverseWinding) override;

        RHIPipelineRef GetOrCreateDepthOnlyPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialCullMode cullMode,
            bool reverseWinding) override;

        RHIPipelineRef GetOrCreateInstancedMaterialDefaultLitPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialPipelineVariant variant,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode,
            bool reverseWinding) override;

        RHIPipelineRef GetOrCreateRigidDepthOnlyPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialCullMode cullMode,
            bool reverseWinding) override;

        RHIPipelineRef GetOrCreateGPUSceneDefaultLitPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialPipelineVariant variant,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            bool instancedMaterial,
            MaterialCullMode cullMode,
            bool reverseWinding) override;

        RHIPipelineRef GetOrCreateMaskedDepthOnlyPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) override;

        RHIPipelineRef GetOrCreateGPUDrivenDepthOnlyPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialCullMode cullMode,
            bool reverseWinding) override;

        RHIPipelineRef GetOrCreateGPUSceneDepthOnlyPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialCullMode cullMode,
            bool reverseWinding) override;

        RHIPipelineRef GetOrCreateForwardSurfaceDataPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIGraphicsPipelineDesc pipelineDesc,
            MaterialPipelineVariant variant,
            uint32 purposeSalt,
            const char* debugName) override;

        RHIPipelineRef GetOrCreateGBufferPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIGraphicsPipelineDesc pipelineDesc,
            MaterialPipelineVariant variant,
            uint32 purposeSalt,
            const char* debugName) override;

        RHIGraphicsPipelineDesc BuildShadowDepthPipelineDesc(
            const RasterPipelineInputs& inputs,
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) const override;

        RHIGraphicsPipelineDesc BuildMaskedShadowDepthPipelineDesc(
            const RasterPipelineInputs& inputs,
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) const override;

        RHIGraphicsPipelineDesc BuildInstancedShadowDepthPipelineDesc(
            const RasterPipelineInputs& inputs,
            const ShadowDepthBiasState& biasState,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) const override;

        RHIGraphicsPipelineDesc BuildSkyboxPipelineDesc(
            const RasterPipelineInputs& inputs,
            RHIFormat outputFormat,
            bool depthTest) const override;

        RHIGraphicsPipelineDesc BuildObjectVelocityPipelineDesc(
            const RasterPipelineInputs& inputs,
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) const override;

        RHIGraphicsPipelineDesc BuildMaskedObjectVelocityPipelineDesc(
            const RasterPipelineInputs& inputs,
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) const override;

        RHIGraphicsPipelineDesc BuildUIPipelineDesc(
            const RasterPipelineInputs& inputs,
            RHIFormat outputFormat) const override;

        RHIPipelineRef GetOrCreateShadowDepthPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) override;

        RHIPipelineRef GetOrCreateMaskedShadowDepthPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) override;

        RHIPipelineRef GetOrCreateInstancedShadowDepthPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            const ShadowDepthBiasState& biasState,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) override;

        RHIPipelineRef GetOrCreateSkyboxPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIFormat outputFormat,
            bool depthTest) override;

        RHIPipelineRef GetOrCreateObjectVelocityPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) override;

        RHIPipelineRef GetOrCreateMaskedObjectVelocityPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) override;

        RHIPipelineRef GetOrCreateUIPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIFormat outputFormat) override;

        RHIPipelineRef GetOrCreateWeightedBlendedOITAccumulationPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) override;

        RHIPipelineRef GetOrCreateTransparentTemporalRasterPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIShader* vertexShader,
            RHIShader* pixelShader,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            bool weighted) override;

        bool CreateUIPipelineLayout(
            IRHIDevice& device,
            RHIDescriptorSetLayoutRef& outSetLayout,
            RHIPipelineLayoutRef& outLayout,
            std::string& error) override;

        bool CreateSkyboxPipelineLayout(
            IRHIDevice& device,
            RHIDescriptorSetLayoutRef& outSetLayout,
            RHIPipelineLayoutRef& outLayout,
            uint32 exposureStateBinding,
            std::string& error) override;

        bool CreateGPUSceneRasterPipelineLayout(
            IRHIDevice& device,
            RHIDescriptorSetLayoutRef& outSetLayout,
            RHIPipelineLayoutRef& outLayout,
            std::span<const RHIDescriptorSetLayoutRef> materialSetLayouts,
            std::string& error) override;

    private:
        RHIPipelineRef Remember(
            const RHIGraphicsPipelineDesc& descriptor, const RHIPipelineRef& pipeline)
        {
            const auto [entry, inserted] = m_bindings.try_emplace(pipeline.Get());
            if (inserted)
            {
                RasterPipelineBinding& binding = entry->second;
                binding.pipeline = pipeline;
                binding.layout = RHIPipelineLayoutRef(descriptor.pipelineLayout);
                binding.vertexShader = RHIShaderRef(descriptor.vertexShader);
                binding.pixelShader = RHIShaderRef(descriptor.pixelShader);
                for (auto* setLayout : binding.layout->GetDescriptorSetLayouts())
                {
                    binding.setLayouts.emplace_back(setLayout);
                }
            }
            return pipeline;
        }

        std::unordered_map<const RHIPipeline*, RasterPipelineBinding> m_bindings;
    };

RHIGraphicsPipelineDesc RasterPipelines::BuildDefaultLitPipelineDesc(
    const RasterPipelineInputs& inputs,
    const char* debugName,
    const RHIDepthStencilState& depthStencilState,
    const RHIBlendState& blendState,
    RHIFormat renderTargetFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    RHIGraphicsPipelineDesc pipelineDesc;

    pipelineDesc.vertexShader = inputMode == DefaultLitDirectVertexInputMode::Rigid
        ? inputs.rigidVertex
        : inputs.vertex;
    pipelineDesc.pixelShader = inputs.pixel;
    pipelineDesc.pipelineLayout = inputs.materialLayout;
    pipelineDesc.debugName = debugName;

    pipelineDesc.inputLayout.AddElement("POSITION", RHIFormat::RGB32_FLOAT, 0);
    pipelineDesc.inputLayout.AddElement("NORMAL", RHIFormat::RGB32_FLOAT, 1);
    pipelineDesc.inputLayout.AddElement("TEXCOORD", RHIFormat::RG32_FLOAT, 2);
    pipelineDesc.inputLayout.AddElement("TANGENT", RHIFormat::RGBA32_FLOAT, 3);
    if (inputMode == DefaultLitDirectVertexInputMode::Skinned)
    {
        pipelineDesc.inputLayout.AddElement("BLENDINDICES", RHIFormat::RGBA32_UINT, 4);
        pipelineDesc.inputLayout.AddElement("BLENDWEIGHT", RHIFormat::RGBA32_FLOAT, 5);
    }
    pipelineDesc.inputLayout.AddElementAtLocation(
        inputMode == DefaultLitDirectVertexInputMode::Skinned ? 6u : 4u,
        "TEXCOORD",
        1,
        RHIFormat::RG32_FLOAT,
        7);

    pipelineDesc.rasterizerState = RHIRasterizerState::Default();
    pipelineDesc.rasterizerState.frontFace = ToRHIFrontFace(
        inputs.device ? inputs.device->GetBackendType() : RHIBackendType::None,
        reverseWinding);
    pipelineDesc.rasterizerState.cullMode = ToRHICullMode(cullMode);

    pipelineDesc.depthStencilState = depthStencilState;
    pipelineDesc.blendState = blendState;

    pipelineDesc.numRenderTargets = 1;
    pipelineDesc.renderTargetFormats[0] = renderTargetFormat;
    pipelineDesc.depthStencilFormat = inputs.depthStencilFormat;
    pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;

    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildGPUDrivenDefaultLitPipelineDesc(
    const RasterPipelineInputs& inputs,
    const char* debugName,
    const RHIDepthStencilState& depthStencilState,
    const RHIBlendState& blendState,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildDefaultLitPipelineDesc(inputs, debugName,
                                    depthStencilState,
                                    blendState,
                                     renderTargetFormat,
                                     DefaultLitDirectVertexInputMode::Rigid,
                                     cullMode,
                                     reverseWinding);
    pipelineDesc.vertexShader = inputs.gpuDrivenVertex;
    std::erase_if(pipelineDesc.inputLayout.elements,
                  [](const RHIInputElement& element)
                  {
                      return element.inputSlot == 4 || element.inputSlot == 5;
                  });
    pipelineDesc.inputLayout.AddElement("INSTANCE_INDEX", RHIFormat::R32_UINT, 6);
    RHIInputElement& instanceIndexElement = pipelineDesc.inputLayout.elements.back();
    instanceIndexElement.perInstance = true;
    instanceIndexElement.instanceDataStepRate = 1;
    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildDepthOnlyPipelineDesc(
    const RasterPipelineInputs& inputs,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    RHIGraphicsPipelineDesc pipelineDesc;

    pipelineDesc.vertexShader = inputs.depthVertex;
    pipelineDesc.pixelShader = nullptr;
    pipelineDesc.pipelineLayout = inputs.materialLayout;
    pipelineDesc.debugName = "DepthOnlyPipeline";

    pipelineDesc.inputLayout.AddElement("POSITION", RHIFormat::RGB32_FLOAT, 0);
    pipelineDesc.inputLayout.AddElement("BLENDINDICES", RHIFormat::RGBA32_UINT, 4);
    pipelineDesc.inputLayout.AddElement("BLENDWEIGHT", RHIFormat::RGBA32_FLOAT, 5);

    pipelineDesc.rasterizerState = RHIRasterizerState::Default();
    pipelineDesc.rasterizerState.frontFace = ToRHIFrontFace(
        inputs.device ? inputs.device->GetBackendType() : RHIBackendType::None,
        reverseWinding);
    pipelineDesc.rasterizerState.cullMode = ToRHICullMode(cullMode);

    pipelineDesc.depthStencilState = BuildDepthStencilState(inputs.reverseZ, true);
    pipelineDesc.blendState = RHIBlendState::Default();
    pipelineDesc.numRenderTargets = 0;
    for (RHIFormat& format : pipelineDesc.renderTargetFormats)
    {
        format = RHIFormat::Unknown;
    }
    pipelineDesc.depthStencilFormat = inputs.depthStencilFormat;
    pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;

    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildInstancedMaterialDefaultLitPipelineDesc(
    const RasterPipelineInputs& inputs,
    const char* debugName,
    const RHIDepthStencilState& depthStencilState,
    const RHIBlendState& blendState,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildGPUDrivenDefaultLitPipelineDesc(inputs, debugName,
            depthStencilState,
            blendState,
            renderTargetFormat,
            cullMode,
            reverseWinding);
    pipelineDesc.vertexShader = inputs.instancedMaterialVertex;
    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildRigidDepthOnlyPipelineDesc(
    const RasterPipelineInputs& inputs,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    RHIGraphicsPipelineDesc pipelineDesc = BuildDepthOnlyPipelineDesc(inputs, cullMode, reverseWinding);
    pipelineDesc.vertexShader = inputs.rigidDepthVertex;
    pipelineDesc.debugName = "RigidDepthOnlyPipeline";
    std::erase_if(pipelineDesc.inputLayout.elements,
                  [](const RHIInputElement& element)
                  {
                      return element.inputSlot == 4 || element.inputSlot == 5;
                  });
    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildGPUSceneDefaultLitPipelineDesc(
    const RasterPipelineInputs& inputs,
    const char* debugName,
    const RHIDepthStencilState& depthStencilState,
    const RHIBlendState& blendState,
    RHIFormat renderTargetFormat,
    bool instancedMaterial,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    RHIGraphicsPipelineDesc pipelineDesc = BuildGPUDrivenDefaultLitPipelineDesc(inputs, debugName,
        depthStencilState,
        blendState,
        renderTargetFormat,
        cullMode,
        reverseWinding);
    pipelineDesc.vertexShader = instancedMaterial
        ? inputs.gpuSceneInstancedMaterialVertex
        : inputs.gpuSceneVertex;
    pipelineDesc.pipelineLayout = inputs.gpuSceneLayout;
    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildMaskedDepthOnlyPipelineDesc(
    const RasterPipelineInputs& inputs,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    RHIGraphicsPipelineDesc pipelineDesc = BuildDepthOnlyPipelineDesc(inputs, cullMode, reverseWinding);
    pipelineDesc.vertexShader =
        inputMode == DefaultLitDirectVertexInputMode::Rigid
            ? inputs.rigidMaskedDepthVertex
            : inputs.maskedDepthVertex;
    pipelineDesc.pixelShader = inputs.maskedDepthPixel;
    pipelineDesc.debugName = "MaskedDepthOnlyPipeline";
    pipelineDesc.inputLayout.elements.clear();
    pipelineDesc.inputLayout.AddElementAtLocation(
        0, "POSITION", 0, RHIFormat::RGB32_FLOAT, 0);
    pipelineDesc.inputLayout.AddElementAtLocation(
        1, "TEXCOORD", 0, RHIFormat::RG32_FLOAT, 2);
    pipelineDesc.inputLayout.AddElementAtLocation(
        2, "TEXCOORD", 1, RHIFormat::RG32_FLOAT, 7);
    if (inputMode == DefaultLitDirectVertexInputMode::Skinned)
    {
        pipelineDesc.inputLayout.AddElementAtLocation(
            3, "BLENDINDICES", 0, RHIFormat::RGBA32_UINT, 4);
        pipelineDesc.inputLayout.AddElementAtLocation(
            4, "BLENDWEIGHT", 0, RHIFormat::RGBA32_FLOAT, 5);
    }
    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildGPUDrivenDepthOnlyPipelineDesc(
    const RasterPipelineInputs& inputs,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    RHIGraphicsPipelineDesc pipelineDesc = BuildDepthOnlyPipelineDesc(inputs, cullMode, reverseWinding);
    pipelineDesc.vertexShader = inputs.gpuDrivenDepthVertex;
    pipelineDesc.debugName = "GPUDrivenDepthOnlyPipeline";
    std::erase_if(pipelineDesc.inputLayout.elements,
                  [](const RHIInputElement& element)
                  {
                      return element.inputSlot == 4 || element.inputSlot == 5;
                  });
    pipelineDesc.inputLayout.AddElement("INSTANCE_INDEX", RHIFormat::R32_UINT, 6);
    RHIInputElement& instanceIndexElement = pipelineDesc.inputLayout.elements.back();
    instanceIndexElement.perInstance = true;
    instanceIndexElement.instanceDataStepRate = 1;
    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildGPUSceneDepthOnlyPipelineDesc(
    const RasterPipelineInputs& inputs,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildGPUDrivenDepthOnlyPipelineDesc(inputs, cullMode, reverseWinding);
    pipelineDesc.vertexShader = inputs.gpuSceneDepthVertex;
    pipelineDesc.pipelineLayout = inputs.gpuSceneLayout;
    pipelineDesc.debugName = "GPUSceneDepthOnlyPipeline";
    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::MakeForwardSurfaceDataPipelineDesc(
    const RasterPipelineInputs& inputs,
    RHIGraphicsPipelineDesc pipelineDesc,
    const char* debugName) const
{
    const RHIFormat sceneFormat = pipelineDesc.numRenderTargets != 0
        ? pipelineDesc.renderTargetFormats[0]
        : inputs.defaultRenderTargetFormat;
    pipelineDesc.pixelShader = inputs.forwardSurfaceDataPixel;
    pipelineDesc.debugName = debugName;
    pipelineDesc.blendState = RHIBlendState::Default();
    pipelineDesc.numRenderTargets = 6;
    for (RHIFormat& format : pipelineDesc.renderTargetFormats)
    {
        format = RHIFormat::Unknown;
    }
    pipelineDesc.renderTargetFormats[0] = sceneFormat != RHIFormat::Unknown
        ? sceneFormat : inputs.defaultRenderTargetFormat;
    pipelineDesc.renderTargetFormats[1] = RHIFormat::RGBA8_UNORM;
    pipelineDesc.renderTargetFormats[2] = RHIFormat::R32_UINT;
    pipelineDesc.renderTargetFormats[3] = RHIFormat::RGBA16_FLOAT;
    pipelineDesc.renderTargetFormats[4] = RHIFormat::RGBA16_FLOAT;
    pipelineDesc.renderTargetFormats[5] = RHIFormat::RGBA16_FLOAT;
    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::MakeGBufferPipelineDesc(
    const RasterPipelineInputs& inputs,
    RHIGraphicsPipelineDesc pipelineDesc,
    const char* debugName) const
{
    pipelineDesc.pixelShader = inputs.gBufferPixel;
    pipelineDesc.debugName = debugName;
    pipelineDesc.blendState = RHIBlendState::Default();
    pipelineDesc.numRenderTargets = 4;
    for (RHIFormat& format : pipelineDesc.renderTargetFormats)
    {
        format = RHIFormat::Unknown;
    }
    pipelineDesc.renderTargetFormats[0] = RHIFormat::RGBA8_UNORM_SRGB;
    pipelineDesc.renderTargetFormats[1] = RHIFormat::RGBA8_UNORM;
    pipelineDesc.renderTargetFormats[2] = RHIFormat::RGBA16_FLOAT;
    pipelineDesc.renderTargetFormats[3] = RHIFormat::R32_UINT;
    return pipelineDesc;
}

RHIPipelineRef RasterPipelines::GetOrCreateDefaultLitPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    MaterialPipelineVariant variant,
    const char* debugName,
    const RHIDepthStencilState& depthStencilState,
    const RHIBlendState& blendState,
    RHIFormat renderTargetFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding,
    bool updatePrimaryStats,
    RHIShader* pixelShaderOverride,
    bool reactiveMaskMrt)
{
    if (inputs.materialTransport && !pixelShaderOverride)
    {
        SetError(feedback, "Direct material transport requires a dedicated pixel program");
        return {};
    }
    RHIGraphicsPipelineDesc pipelineDesc = BuildDefaultLitPipelineDesc(inputs, debugName,
                                                                       depthStencilState,
                                                                       blendState,
                                                                        renderTargetFormat,
                                                                       inputMode,
                                                                       cullMode,
                                                                       reverseWinding);
    if (pixelShaderOverride != nullptr)
    {
        pipelineDesc.pixelShader = pixelShaderOverride;
    }
    if (reactiveMaskMrt)
    {
        pipelineDesc.numRenderTargets = 2;
        pipelineDesc.renderTargetFormats[1] = RHIFormat::R8_UNORM;
    }
    if (!pipelineDesc.vertexShader)
    {
        SetError(feedback, "Cannot create pipeline without vertex shader");
        return {};
    }
    if (!pipelineDesc.pixelShader)
    {
        SetError(feedback, "Cannot create pipeline without pixel shader");
        return {};
    }
    if (!pipelineDesc.pipelineLayout)
    {
        SetError(feedback, "Cannot create pipeline without pipeline layout");
        return {};
    }
    if (pipelineDesc.numRenderTargets == 0 || pipelineDesc.renderTargetFormats[0] == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create pipeline with invalid render target format");
        return {};
    }
    if (pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create pipeline with invalid depth stencil format");
        return {};
    }

    const uint32 purpose = inputs.materialTransport
        ? (reactiveMaskMrt ? RVX_PIPELINE_PURPOSE_TRANSPORT_MRT : RVX_PIPELINE_PURPOSE_TRANSPORT_MAIN)
        : RVX_PIPELINE_PURPOSE_DEFAULT;
    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc, variant, purpose);
    if (updatePrimaryStats)
    {
        feedback.primaryVariantUpdated = true;
    }
    feedback.stateHash = stateHash;

    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create pipeline '" + std::string(debugName ? debugName : "") + "'");
        return {};
    }

    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateGPUDrivenDefaultLitPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    MaterialPipelineVariant variant,
    const char* debugName,
    const RHIDepthStencilState& depthStencilState,
    const RHIBlendState& blendState,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    RHIGraphicsPipelineDesc pipelineDesc = BuildGPUDrivenDefaultLitPipelineDesc(inputs, debugName,
                                                                               depthStencilState,
                                                                                blendState,
                                                                                renderTargetFormat,
                                                                                cullMode,
                                                                                reverseWinding);
    if (!pipelineDesc.vertexShader)
    {
        SetError(feedback, "Cannot create GPU-driven pipeline without vertex shader");
        return {};
    }
    if (!pipelineDesc.pixelShader)
    {
        SetError(feedback, "Cannot create GPU-driven pipeline without pixel shader");
        return {};
    }
    if (!pipelineDesc.pipelineLayout)
    {
        SetError(feedback, "Cannot create GPU-driven pipeline without pipeline layout");
        return {};
    }
    if (pipelineDesc.numRenderTargets == 0 || pipelineDesc.renderTargetFormats[0] == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create GPU-driven pipeline with invalid render target format");
        return {};
    }
    if (pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create GPU-driven pipeline with invalid depth stencil format");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc,
                                                      variant,
                                                      RVX_PIPELINE_PURPOSE_GPU_DRIVEN_DEFAULT);
    feedback.stateHash = stateHash;

    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create GPU-driven pipeline '" +
                     std::string(debugName ? debugName : "") + "'");
        return {};
    }

    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateDepthOnlyPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    RHIGraphicsPipelineDesc pipelineDesc = BuildDepthOnlyPipelineDesc(inputs, cullMode, reverseWinding);
    if (!pipelineDesc.vertexShader)
    {
        SetError(feedback, "Cannot create depth-only pipeline without vertex shader");
        return {};
    }
    if (!pipelineDesc.pipelineLayout)
    {
        SetError(feedback, "Cannot create depth-only pipeline without pipeline layout");
        return {};
    }
    if (pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create depth-only pipeline with invalid depth stencil format");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc, MaterialPipelineVariant::Opaque);
    feedback.stateHash = stateHash;

    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create depth-only pipeline");
        return {};
    }

    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateInstancedMaterialDefaultLitPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    MaterialPipelineVariant variant,
    const char* debugName,
    const RHIDepthStencilState& depthStencilState,
    const RHIBlendState& blendState,
    RHIFormat renderTargetFormat,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildInstancedMaterialDefaultLitPipelineDesc(inputs, debugName,
            depthStencilState,
            blendState,
            renderTargetFormat,
            cullMode,
            reverseWinding);
    if (!pipelineDesc.vertexShader || !pipelineDesc.pixelShader ||
        !pipelineDesc.pipelineLayout || pipelineDesc.numRenderTargets == 0 ||
        pipelineDesc.renderTargetFormats[0] == RHIFormat::Unknown ||
        pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create instanced-material pipeline from incomplete state");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc, variant, RVX_PIPELINE_PURPOSE_INSTANCED_MATERIAL);
    feedback.stateHash = stateHash;
    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create instanced-material pipeline '" +
                     std::string(debugName ? debugName : "") + "'");
        return {};
    }
    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateRigidDepthOnlyPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    RHIGraphicsPipelineDesc pipelineDesc = BuildRigidDepthOnlyPipelineDesc(inputs, cullMode, reverseWinding);
    if (!pipelineDesc.vertexShader)
    {
        SetError(feedback,
            "Cannot create rigid depth-only pipeline without vertex shader");
        return {};
    }
    if (!pipelineDesc.pipelineLayout)
    {
        SetError(feedback,
            "Cannot create rigid depth-only pipeline without pipeline layout");
        return {};
    }
    if (pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        SetError(feedback,
            "Cannot create rigid depth-only pipeline with invalid depth format");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc,
        MaterialPipelineVariant::Opaque,
        RVX_PIPELINE_PURPOSE_RIGID_DEPTH);
    feedback.stateHash = stateHash;
    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create rigid depth-only pipeline");
        return {};
    }
    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateGPUSceneDefaultLitPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    MaterialPipelineVariant variant,
    const char* debugName,
    const RHIDepthStencilState& depthStencilState,
    const RHIBlendState& blendState,
    RHIFormat renderTargetFormat,
    bool instancedMaterial,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    RHIGraphicsPipelineDesc pipelineDesc = BuildGPUSceneDefaultLitPipelineDesc(inputs, debugName,
        depthStencilState,
        blendState,
        renderTargetFormat,
        instancedMaterial,
        cullMode,
        reverseWinding);
    if (!pipelineDesc.vertexShader || !pipelineDesc.pixelShader ||
        !pipelineDesc.pipelineLayout || pipelineDesc.numRenderTargets == 0 ||
        pipelineDesc.renderTargetFormats[0] == RHIFormat::Unknown ||
        pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc,
        variant,
        instancedMaterial
            ? RVX_PIPELINE_PURPOSE_GPU_SCENE_INSTANCED_MATERIAL
            : RVX_PIPELINE_PURPOSE_GPU_SCENE_DEFAULT);
    feedback.stateHash = stateHash;
    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        return {};
    }

    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateMaskedDepthOnlyPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildMaskedDepthOnlyPipelineDesc(inputs, inputMode, cullMode, reverseWinding);
    if (!pipelineDesc.vertexShader || !pipelineDesc.pixelShader)
    {
        SetError(feedback,
            "Cannot create masked depth-only pipeline without shaders");
        return {};
    }
    if (!pipelineDesc.pipelineLayout)
    {
        SetError(feedback, "Cannot create masked depth-only pipeline without pipeline layout");
        return {};
    }
    if (pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create masked depth-only pipeline with invalid depth stencil format");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc,
        MaterialPipelineVariant::Masked,
        RVX_PIPELINE_PURPOSE_MASKED_DEPTH);
    feedback.stateHash = stateHash;

    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create masked depth-only pipeline");
        return {};
    }

    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateGPUDrivenDepthOnlyPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildGPUDrivenDepthOnlyPipelineDesc(inputs, cullMode, reverseWinding);
    if (!pipelineDesc.vertexShader)
    {
        SetError(feedback, "Cannot create GPU-driven depth-only pipeline without vertex shader");
        return {};
    }
    if (!pipelineDesc.pipelineLayout)
    {
        SetError(feedback, "Cannot create GPU-driven depth-only pipeline without pipeline layout");
        return {};
    }
    if (pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create GPU-driven depth-only pipeline with invalid depth stencil format");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc,
                                                      MaterialPipelineVariant::Opaque,
                                                      RVX_PIPELINE_PURPOSE_GPU_DRIVEN_DEPTH);
    feedback.stateHash = stateHash;

    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create GPU-driven depth-only pipeline");
        return {};
    }

    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateGPUSceneDepthOnlyPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildGPUSceneDepthOnlyPipelineDesc(inputs, cullMode, reverseWinding);
    if (!pipelineDesc.vertexShader || !pipelineDesc.pipelineLayout ||
        pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc,
        MaterialPipelineVariant::Opaque,
        RVX_PIPELINE_PURPOSE_GPU_SCENE_DEPTH);
    feedback.stateHash = stateHash;
    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        return {};
    }

    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateForwardSurfaceDataPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    RHIGraphicsPipelineDesc pipelineDesc,
    MaterialPipelineVariant variant,
    uint32 purposeSalt,
    const char* debugName)
{
    if (!inputs.forwardSurfaceDataPixel ||
        (variant != MaterialPipelineVariant::Opaque &&
         variant != MaterialPipelineVariant::Masked))
    {
        SetError(feedback,
            "Forward surface-data is unavailable for this material variant");
        return {};
    }

    pipelineDesc = MakeForwardSurfaceDataPipelineDesc(inputs, std::move(pipelineDesc), debugName);
    if (!pipelineDesc.vertexShader || !pipelineDesc.pixelShader ||
        !pipelineDesc.pipelineLayout || pipelineDesc.numRenderTargets != 6 ||
        pipelineDesc.renderTargetFormats[0] == RHIFormat::Unknown ||
        pipelineDesc.renderTargetFormats[1] != RHIFormat::RGBA8_UNORM ||
        pipelineDesc.renderTargetFormats[2] != RHIFormat::R32_UINT ||
        pipelineDesc.renderTargetFormats[3] != RHIFormat::RGBA16_FLOAT ||
        pipelineDesc.renderTargetFormats[4] != RHIFormat::RGBA16_FLOAT ||
        pipelineDesc.renderTargetFormats[5] != RHIFormat::RGBA16_FLOAT ||
        pipelineDesc.depthStencilFormat != RHIFormat::D32_FLOAT)
    {
        SetError(feedback,
            "Cannot create an incomplete forward surface-data pipeline");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc, variant,
        inputs.materialTransport ? RVX_PIPELINE_PURPOSE_TRANSPORT_SURFACE : purposeSalt);
    feedback.stateHash = stateHash;
    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback,
            "Backend failed to create forward surface-data pipeline '" +
            std::string(debugName ? debugName : "") + "'");
        return {};
    }
    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateGBufferPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    RHIGraphicsPipelineDesc pipelineDesc,
    MaterialPipelineVariant variant,
    uint32 purposeSalt,
    const char* debugName)
{
    if (!IsProductionDeferredBackend(
            inputs.device ? inputs.device->GetBackendType() : RHIBackendType::None) ||
        !inputs.gBufferPixel ||
        (variant != MaterialPipelineVariant::Opaque &&
         variant != MaterialPipelineVariant::Masked))
    {
        SetError(feedback,
            "Deferred GBuffer is unavailable for this backend or material variant");
        return {};
    }

    pipelineDesc = MakeGBufferPipelineDesc(inputs, std::move(pipelineDesc), debugName);
    if (!pipelineDesc.vertexShader || !pipelineDesc.pixelShader ||
        !pipelineDesc.pipelineLayout || pipelineDesc.numRenderTargets != 4 ||
        pipelineDesc.depthStencilFormat != RHIFormat::D32_FLOAT)
    {
        SetError(feedback, "Cannot create an incomplete canonical GBuffer pipeline");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc, variant, purposeSalt);
    feedback.stateHash = stateHash;
    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create canonical GBuffer pipeline '" +
                     std::string(debugName ? debugName : "") + "'");
        return {};
    }
    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}
RHIGraphicsPipelineDesc RasterPipelines::BuildShadowDepthPipelineDesc(
    const RasterPipelineInputs& inputs,
    const ShadowDepthBiasState& biasState,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding,
    ShadowDepthPipelineUsage usage) const
{
    RHIGraphicsPipelineDesc pipelineDesc =
        inputMode == DefaultLitDirectVertexInputMode::Rigid
            ? BuildRigidDepthOnlyPipelineDesc(inputs, cullMode, reverseWinding)
            : BuildDepthOnlyPipelineDesc(inputs, cullMode, reverseWinding);
    // Cascade and local light projections encode forward depth independently
    // of the camera depth convention.
    pipelineDesc.depthStencilState = BuildDepthStencilState(false, true);
    const ShadowDepthBiasState sanitizedBias = SanitizeRasterShadowDepthBias(biasState);
    if (usage == ShadowDepthPipelineUsage::LocalForwardZ)
    {
        pipelineDesc.depthStencilState.depthCompareOp =
            RHICompareOp::LessEqual;
        pipelineDesc.depthStencilFormat = RHIFormat::D32_FLOAT;
        pipelineDesc.debugName = "LocalShadowDepthPipeline";
    }
    else
    {
        pipelineDesc.debugName = "ShadowDepthPipeline";
    }
    pipelineDesc.rasterizerState.depthBias = sanitizedBias.constantBias;
    pipelineDesc.rasterizerState.slopeScaledDepthBias = sanitizedBias.slopeScaledBias;
    pipelineDesc.rasterizerState.depthBiasClamp = sanitizedBias.biasClamp;
    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildMaskedShadowDepthPipelineDesc(
    const RasterPipelineInputs& inputs,
    const ShadowDepthBiasState& biasState,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding,
    ShadowDepthPipelineUsage usage) const
{
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildMaskedDepthOnlyPipelineDesc(inputs, inputMode, cullMode, reverseWinding);
    pipelineDesc.depthStencilState = BuildDepthStencilState(false, true);
    const ShadowDepthBiasState sanitizedBias =
        SanitizeRasterShadowDepthBias(biasState);
    if (usage == ShadowDepthPipelineUsage::LocalForwardZ)
    {
        pipelineDesc.depthStencilState.depthCompareOp =
            RHICompareOp::LessEqual;
        pipelineDesc.depthStencilFormat = RHIFormat::D32_FLOAT;
        pipelineDesc.debugName = "MaskedLocalShadowDepthPipeline";
    }
    else
    {
        pipelineDesc.debugName = "MaskedShadowDepthPipeline";
    }
    pipelineDesc.rasterizerState.depthBias = sanitizedBias.constantBias;
    pipelineDesc.rasterizerState.slopeScaledDepthBias =
        sanitizedBias.slopeScaledBias;
    pipelineDesc.rasterizerState.depthBiasClamp = sanitizedBias.biasClamp;
    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildInstancedShadowDepthPipelineDesc(
    const RasterPipelineInputs& inputs,
    const ShadowDepthBiasState& biasState,
    MaterialCullMode cullMode,
    bool reverseWinding,
    ShadowDepthPipelineUsage usage) const
{
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildGPUDrivenDepthOnlyPipelineDesc(inputs, cullMode, reverseWinding);
    pipelineDesc.depthStencilState = BuildDepthStencilState(false, true);
    const ShadowDepthBiasState sanitizedBias =
        SanitizeRasterShadowDepthBias(biasState);
    if (usage == ShadowDepthPipelineUsage::LocalForwardZ)
    {
        pipelineDesc.depthStencilState.depthCompareOp =
            RHICompareOp::LessEqual;
        pipelineDesc.depthStencilFormat = RHIFormat::D32_FLOAT;
        pipelineDesc.debugName = "InstancedLocalShadowDepthPipeline";
    }
    else
    {
        pipelineDesc.debugName = "InstancedShadowDepthPipeline";
    }
    pipelineDesc.rasterizerState.depthBias = sanitizedBias.constantBias;
    pipelineDesc.rasterizerState.slopeScaledDepthBias =
        sanitizedBias.slopeScaledBias;
    pipelineDesc.rasterizerState.depthBiasClamp = sanitizedBias.biasClamp;
    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildSkyboxPipelineDesc(
    const RasterPipelineInputs& inputs,
    RHIFormat outputFormat,
    bool depthTest) const
{
    RHIGraphicsPipelineDesc pipelineDesc;

    pipelineDesc.vertexShader = inputs.skyboxVertex;
    pipelineDesc.pixelShader = inputs.skyboxPixel;
    pipelineDesc.pipelineLayout = inputs.skyboxLayout;
    pipelineDesc.debugName = depthTest ? "SkyboxPipeline" : "SkyboxNoDepthPipeline";

    pipelineDesc.rasterizerState = RHIRasterizerState::Default();
    pipelineDesc.rasterizerState.cullMode = RHICullMode::None;

    pipelineDesc.depthStencilState = depthTest ? BuildDepthStencilState(inputs.reverseZ, false)
                                               : RHIDepthStencilState::Disabled();
    if (depthTest)
    {
        // The sky draws at the clear depth and must pass on equality.
        pipelineDesc.depthStencilState.depthCompareOp = inputs.reverseZ
            ? RHICompareOp::GreaterEqual
            : RHICompareOp::LessEqual;
    }
    pipelineDesc.blendState = RHIBlendState::Default();
    pipelineDesc.numRenderTargets = 1;
    pipelineDesc.renderTargetFormats[0] = outputFormat;
    pipelineDesc.depthStencilFormat = depthTest ? inputs.depthStencilFormat : RHIFormat::Unknown;
    pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;

    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildObjectVelocityPipelineDesc(
    const RasterPipelineInputs& inputs,
    RHIFormat outputFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    RHIGraphicsPipelineDesc pipelineDesc;

    pipelineDesc.vertexShader =
        inputMode == DefaultLitDirectVertexInputMode::Rigid
            ? inputs.rigidObjectVelocityVertex
            : inputs.objectVelocityVertex;
    pipelineDesc.pixelShader = inputs.objectVelocityPixel;
    pipelineDesc.pipelineLayout = inputs.materialLayout;
    pipelineDesc.debugName = "ObjectVelocityPipeline";

    pipelineDesc.inputLayout.AddElement("POSITION", RHIFormat::RGB32_FLOAT, 0);
    if (inputMode == DefaultLitDirectVertexInputMode::Skinned)
    {
        pipelineDesc.inputLayout.AddElement(
            "BLENDINDICES", RHIFormat::RGBA32_UINT, 4);
        pipelineDesc.inputLayout.AddElement(
            "BLENDWEIGHT", RHIFormat::RGBA32_FLOAT, 5);
    }

    pipelineDesc.rasterizerState = RHIRasterizerState::Default();
    pipelineDesc.rasterizerState.frontFace = ToRHIFrontFace(
        inputs.device ? inputs.device->GetBackendType() : RHIBackendType::None,
        reverseWinding);
    pipelineDesc.rasterizerState.cullMode = ToRHICullMode(cullMode);

    pipelineDesc.depthStencilState = BuildDepthStencilState(inputs.reverseZ, false);
    pipelineDesc.depthStencilState.depthCompareOp = inputs.reverseZ ? RHICompareOp::GreaterEqual
                                                                       : RHICompareOp::LessEqual;
    pipelineDesc.blendState = RHIBlendState::Default();
    pipelineDesc.numRenderTargets = 1;
    pipelineDesc.renderTargetFormats[0] = outputFormat;
    pipelineDesc.depthStencilFormat = inputs.depthStencilFormat;
    pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;

    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildMaskedObjectVelocityPipelineDesc(
    const RasterPipelineInputs& inputs,
    RHIFormat outputFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding) const
{
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildObjectVelocityPipelineDesc(inputs, outputFormat, inputMode, cullMode, reverseWinding);
    pipelineDesc.vertexShader =
        inputMode == DefaultLitDirectVertexInputMode::Rigid
            ? inputs.rigidMaskedObjectVelocityVertex
            : inputs.maskedObjectVelocityVertex;
    pipelineDesc.pixelShader = inputs.maskedObjectVelocityPixel;
    pipelineDesc.debugName = "MaskedObjectVelocityPipeline";
    pipelineDesc.inputLayout.elements.clear();
    pipelineDesc.inputLayout.AddElementAtLocation(
        0, "POSITION", 0, RHIFormat::RGB32_FLOAT, 0);
    pipelineDesc.inputLayout.AddElementAtLocation(
        1, "TEXCOORD", 0, RHIFormat::RG32_FLOAT, 2);
    pipelineDesc.inputLayout.AddElementAtLocation(
        2, "TEXCOORD", 1, RHIFormat::RG32_FLOAT, 7);
    if (inputMode == DefaultLitDirectVertexInputMode::Skinned)
    {
        pipelineDesc.inputLayout.AddElementAtLocation(
            3, "BLENDINDICES", 0, RHIFormat::RGBA32_UINT, 4);
        pipelineDesc.inputLayout.AddElementAtLocation(
            4, "BLENDWEIGHT", 0, RHIFormat::RGBA32_FLOAT, 5);
    }
    return pipelineDesc;
}

RHIGraphicsPipelineDesc RasterPipelines::BuildUIPipelineDesc(
    const RasterPipelineInputs& inputs,
    RHIFormat outputFormat) const
{
    RHIGraphicsPipelineDesc pipelineDesc;

    pipelineDesc.vertexShader = inputs.uiVertex;
    pipelineDesc.pixelShader = inputs.uiPixel;
    pipelineDesc.pipelineLayout = inputs.uiLayout;
    pipelineDesc.debugName = "UIPipeline";

    pipelineDesc.inputLayout.AddElement("POSITION", RHIFormat::RG32_FLOAT, 0);
    pipelineDesc.inputLayout.AddElement("TEXCOORD", RHIFormat::RG32_FLOAT, 0);
    pipelineDesc.inputLayout.AddElement("COLOR", RHIFormat::RGBA32_FLOAT, 0);

    pipelineDesc.rasterizerState = RHIRasterizerState::Default();
    pipelineDesc.rasterizerState.cullMode = RHICullMode::None;

    pipelineDesc.depthStencilState = RHIDepthStencilState::Disabled();
    pipelineDesc.blendState = RHIBlendState::Default();
    pipelineDesc.blendState.renderTargets[0] = RHIRenderTargetBlendState::AlphaBlend();
    pipelineDesc.numRenderTargets = 1;
    pipelineDesc.renderTargetFormats[0] = outputFormat;
    pipelineDesc.depthStencilFormat = RHIFormat::Unknown;
    pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;

    return pipelineDesc;
}

RHIPipelineRef RasterPipelines::GetOrCreateShadowDepthPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    const ShadowDepthBiasState& biasState,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding,
    ShadowDepthPipelineUsage usage)
{
    const ShadowDepthBiasState sanitizedBias = SanitizeRasterShadowDepthBias(biasState);
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildShadowDepthPipelineDesc(inputs, sanitizedBias, inputMode, cullMode, reverseWinding, usage);
    if (!pipelineDesc.vertexShader)
    {
        SetError(feedback, "Cannot create shadow depth pipeline without vertex shader");
        return {};
    }
    if (!pipelineDesc.pipelineLayout)
    {
        SetError(feedback, "Cannot create shadow depth pipeline without pipeline layout");
        return {};
    }
    if (pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create shadow depth pipeline with invalid depth stencil format");
        return {};
    }

    const bool localForwardZ =
        usage == ShadowDepthPipelineUsage::LocalForwardZ;
    const uint32 purposeSalt = localForwardZ
        ? (inputMode == DefaultLitDirectVertexInputMode::Rigid
               ? RVX_PIPELINE_PURPOSE_RIGID_LOCAL_SHADOW_DEPTH
               : RVX_PIPELINE_PURPOSE_LOCAL_SHADOW_DEPTH)
        : (inputMode == DefaultLitDirectVertexInputMode::Rigid
               ? RVX_PIPELINE_PURPOSE_RIGID_SHADOW_DEPTH
               : RVX_PIPELINE_PURPOSE_SHADOW_DEPTH);
    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc, MaterialPipelineVariant::Opaque, purposeSalt);
    feedback.stateHash = stateHash;

    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create shadow depth pipeline");
        return {};
    }

    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateMaskedShadowDepthPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    const ShadowDepthBiasState& biasState,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding,
    ShadowDepthPipelineUsage usage)
{
    const ShadowDepthBiasState sanitizedBias =
        SanitizeRasterShadowDepthBias(biasState);
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildMaskedShadowDepthPipelineDesc(inputs, sanitizedBias, inputMode, cullMode, reverseWinding, usage);
    if (!pipelineDesc.vertexShader || !pipelineDesc.pixelShader ||
        !pipelineDesc.pipelineLayout ||
        pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create masked shadow depth pipeline");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc,
        MaterialPipelineVariant::Masked,
        usage == ShadowDepthPipelineUsage::LocalForwardZ
            ? RVX_PIPELINE_PURPOSE_MASKED_LOCAL_SHADOW_DEPTH
            : RVX_PIPELINE_PURPOSE_MASKED_SHADOW_DEPTH);
    feedback.stateHash = stateHash;
    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create masked shadow depth pipeline");
        return {};
    }
    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateInstancedShadowDepthPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    const ShadowDepthBiasState& biasState,
    MaterialCullMode cullMode,
    bool reverseWinding,
    ShadowDepthPipelineUsage usage)
{
    const ShadowDepthBiasState sanitizedBias =
        SanitizeRasterShadowDepthBias(biasState);
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildInstancedShadowDepthPipelineDesc(inputs, sanitizedBias, cullMode, reverseWinding, usage);
    if (!pipelineDesc.vertexShader || !pipelineDesc.pipelineLayout ||
        pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create instanced shadow depth pipeline");
        return {};
    }
    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc,
        MaterialPipelineVariant::Opaque,
        usage == ShadowDepthPipelineUsage::LocalForwardZ
            ? RVX_PIPELINE_PURPOSE_INSTANCED_LOCAL_SHADOW_DEPTH
            : RVX_PIPELINE_PURPOSE_INSTANCED_SHADOW_DEPTH);
    feedback.stateHash = stateHash;
    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }
    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create instanced shadow depth pipeline");
        return {};
    }
    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateSkyboxPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    RHIFormat outputFormat,
    bool depthTest)
{
    RHIGraphicsPipelineDesc pipelineDesc = BuildSkyboxPipelineDesc(inputs, outputFormat, depthTest);
    if (!pipelineDesc.vertexShader)
    {
        SetError(feedback, "Cannot create Skybox pipeline without vertex shader");
        return {};
    }
    if (!pipelineDesc.pixelShader)
    {
        SetError(feedback, "Cannot create Skybox pipeline without pixel shader");
        return {};
    }
    if (!pipelineDesc.pipelineLayout)
    {
        SetError(feedback, "Cannot create Skybox pipeline without pipeline layout");
        return {};
    }
    if (pipelineDesc.numRenderTargets != 1 || pipelineDesc.renderTargetFormats[0] == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create Skybox pipeline with invalid render target format");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc, MaterialPipelineVariant::Opaque);
    feedback.stateHash = stateHash;

    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create Skybox pipeline");
        return {};
    }

    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateObjectVelocityPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    RHIFormat outputFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildObjectVelocityPipelineDesc(inputs, outputFormat, inputMode, cullMode, reverseWinding);
    if (!pipelineDesc.vertexShader)
    {
        SetError(feedback, "Cannot create ObjectVelocity pipeline without vertex shader");
        return {};
    }
    if (!pipelineDesc.pixelShader)
    {
        SetError(feedback, "Cannot create ObjectVelocity pipeline without pixel shader");
        return {};
    }
    if (!pipelineDesc.pipelineLayout)
    {
        SetError(feedback, "Cannot create ObjectVelocity pipeline without pipeline layout");
        return {};
    }
    if (pipelineDesc.numRenderTargets != 1 || pipelineDesc.renderTargetFormats[0] == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create ObjectVelocity pipeline with invalid render target format");
        return {};
    }
    if (pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create ObjectVelocity pipeline with invalid depth stencil format");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc,
                                                      MaterialPipelineVariant::Opaque,
                                                      RVX_PIPELINE_PURPOSE_OBJECT_VELOCITY);
    feedback.stateHash = stateHash;

    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create ObjectVelocity pipeline");
        return {};
    }

    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateMaskedObjectVelocityPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    RHIFormat outputFormat,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    RHIGraphicsPipelineDesc pipelineDesc =
        BuildMaskedObjectVelocityPipelineDesc(inputs, outputFormat, inputMode, cullMode, reverseWinding);
    if (!pipelineDesc.vertexShader)
    {
        SetError(feedback, "Cannot create masked ObjectVelocity pipeline without vertex shader");
        return {};
    }
    if (!pipelineDesc.pixelShader)
    {
        SetError(feedback, "Cannot create masked ObjectVelocity pipeline without pixel shader");
        return {};
    }
    if (!pipelineDesc.pipelineLayout)
    {
        SetError(feedback, "Cannot create masked ObjectVelocity pipeline without pipeline layout");
        return {};
    }
    if (pipelineDesc.numRenderTargets != 1 || pipelineDesc.renderTargetFormats[0] == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create masked ObjectVelocity pipeline with invalid render target format");
        return {};
    }
    if (pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create masked ObjectVelocity pipeline with invalid depth stencil format");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc,
                                                      MaterialPipelineVariant::Masked,
                                                      RVX_PIPELINE_PURPOSE_OBJECT_VELOCITY);
    feedback.stateHash = stateHash;

    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create masked ObjectVelocity pipeline");
        return {};
    }

    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateUIPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    RHIFormat outputFormat)
{
    RHIGraphicsPipelineDesc pipelineDesc = BuildUIPipelineDesc(inputs, outputFormat);
    if (!pipelineDesc.vertexShader)
    {
        SetError(feedback, "Cannot create UI pipeline without vertex shader");
        return {};
    }
    if (!pipelineDesc.pixelShader)
    {
        SetError(feedback, "Cannot create UI pipeline without pixel shader");
        return {};
    }
    if (!pipelineDesc.pipelineLayout)
    {
        SetError(feedback, "Cannot create UI pipeline without pipeline layout");
        return {};
    }
    if (pipelineDesc.numRenderTargets != 1 || pipelineDesc.renderTargetFormats[0] == RHIFormat::Unknown)
    {
        SetError(feedback, "Cannot create UI pipeline with invalid render target format");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc,
                                                      MaterialPipelineVariant::Transparent,
                                                      RVX_PIPELINE_PURPOSE_UI);
    feedback.stateHash = stateHash;

    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback, "Backend failed to create UI pipeline");
        return {};
    }

    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateWeightedBlendedOITAccumulationPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding)
{
    if (!inputs.weightedOITAccumulationPixel ||
        (inputMode != DefaultLitDirectVertexInputMode::Rigid &&
         inputMode != DefaultLitDirectVertexInputMode::Skinned) ||
        !IsValidSurfaceCullMode(cullMode))
    {
        SetError(feedback,
            "Weighted-blended OIT accumulation received an invalid shader, vertex mode, or cull mode");
        return {};
    }

    const char* debugName =
        inputMode == DefaultLitDirectVertexInputMode::Rigid
            ? "WeightedBlendedOITAccumulationRigidPipeline"
            : "WeightedBlendedOITAccumulationPipeline";
    RHIGraphicsPipelineDesc pipelineDesc = BuildDefaultLitPipelineDesc(inputs, debugName,
        BuildDepthStencilState(inputs.reverseZ, false),
        MakeRasterOITAccumulationBlendState(),
        inputs.weightedAccumulationFormat,
        inputMode,
        cullMode,
        reverseWinding);
    pipelineDesc.pixelShader =
        inputs.weightedOITAccumulationPixel;
    pipelineDesc.numRenderTargets = 2;
    pipelineDesc.renderTargetFormats[0] =
        inputs.weightedAccumulationFormat;
    pipelineDesc.renderTargetFormats[1] =
        inputs.weightedRevealageFormat;

    if (!pipelineDesc.vertexShader || !pipelineDesc.pixelShader ||
        !pipelineDesc.pipelineLayout ||
        pipelineDesc.depthStencilFormat == RHIFormat::Unknown)
    {
        SetError(feedback,
            "Cannot create an incomplete weighted-blended OIT accumulation pipeline");
        return {};
    }

    const uint64 stateHash = ComputePipelineStateHash(inputs, pipelineDesc,
        MaterialPipelineVariant::Transparent,
        RVX_PIPELINE_PURPOSE_WEIGHTED_OIT_ACCUMULATION);
    feedback.stateHash = stateHash;
    const RHIPipelineRef* const cached = stateStore.Find(stateHash);
    if (cached != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(pipelineDesc, *cached);
    }

    feedback.cacheMiss = true;
    RHIPipelineRef pipeline = inputs.device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        SetError(feedback,
            "Backend failed to create weighted-blended OIT accumulation pipeline");
        return {};
    }
    feedback.created = true;
    stateStore.Store(stateHash, pipeline);
    return Remember(pipelineDesc, pipeline);
}

RHIPipelineRef RasterPipelines::GetOrCreateTransparentTemporalRasterPipeline(
    const RasterPipelineInputs& inputs,
    PipelineStateStore& stateStore,
    RasterPipelineFeedback& feedback,
    RHIShader* vertexShader,
    RHIShader* pixelShader,
    DefaultLitDirectVertexInputMode inputMode,
    MaterialCullMode cullMode,
    bool reverseWinding,
    bool weighted)
{
    auto desc = BuildMaskedObjectVelocityPipelineDesc(inputs,
        RHIFormat::RGBA16_FLOAT, inputMode, cullMode, reverseWinding);
    desc.vertexShader = vertexShader;
    desc.pixelShader = pixelShader;
    desc.debugName = "TransparentTemporalRaster";
    desc.numRenderTargets = 3;
    desc.renderTargetFormats[1] = RHIFormat::R32_UINT;
    desc.renderTargetFormats[2] = RHIFormat::R16_FLOAT;
    desc.blendState.independentBlendEnable = true;
    auto& layers = desc.blendState.renderTargets[2];
    layers.blendEnable = true;
    layers.srcColorBlend = RHIBlendFactor::One;
    layers.dstColorBlend = RHIBlendFactor::One;
    layers.colorBlendOp = RHIBlendOp::Add;
    layers.srcAlphaBlend = RHIBlendFactor::One;
    layers.dstAlphaBlend = RHIBlendFactor::One;
    layers.alphaBlendOp = RHIBlendOp::Add;
    const size_t vertex = inputMode == DefaultLitDirectVertexInputMode::Skinned ? 1u : 0u;
    const size_t pixel = weighted ? 3u : 2u;
    constexpr uint32 RVX_TEMPORAL_RASTER_PURPOSE = 0x54525000u;
    const uint64 hash = ComputePipelineStateHash(inputs, desc, MaterialPipelineVariant::Transparent,
        RVX_TEMPORAL_RASTER_PURPOSE | static_cast<uint32>(vertex * 4u + pixel));
    if (const RHIPipelineRef* const found = stateStore.Find(hash); found != nullptr)
    {
        feedback.cacheHit = true;
        return Remember(desc, *found);
    }
    feedback.cacheMiss = true;
    auto pipeline = inputs.device->CreateGraphicsPipeline(desc);
    if (!pipeline)
    {
        SetError(feedback, "Transparent temporal raster pipeline creation failed");
        return {};
    }
    feedback.created = true;
    stateStore.Store(hash, pipeline);
    return Remember(desc, pipeline);
}

bool RasterPipelines::CreateUIPipelineLayout(
    IRHIDevice& device,
    RHIDescriptorSetLayoutRef& outSetLayout,
    RHIPipelineLayoutRef& outLayout,
    std::string& error)
{
    RHIDescriptorSetLayoutDesc setLayoutDesc;
    setLayoutDesc.debugName = "UITextureSetLayout";
    setLayoutDesc.AddBinding(
        0,
        RHIBindingType::SampledTexture,
        RHIShaderStage::Pixel);
    setLayoutDesc.AddBinding(
        1,
        RHIBindingType::Sampler,
        RHIShaderStage::Pixel);

    outSetLayout = device.CreateDescriptorSetLayout(setLayoutDesc);
    if (!outSetLayout)
    {
        error = "Failed to create UI texture descriptor set layout";
        return false;
    }

    RHIPipelineLayoutDesc layoutDesc;
    layoutDesc.debugName = "UIPipelineLayout";
    layoutDesc.setLayouts.push_back(outSetLayout.Get());
    layoutDesc.pushConstantSize = 16;
    layoutDesc.pushConstantStages = RHIShaderStage::Vertex | RHIShaderStage::Pixel;

    outLayout = device.CreatePipelineLayout(layoutDesc);
    if (!outLayout)
    {
        error = "Failed to create UI pipeline layout";
        return false;
    }

    return true;
}

bool RasterPipelines::CreateSkyboxPipelineLayout(
    IRHIDevice& device,
    RHIDescriptorSetLayoutRef& outSetLayout,
    RHIPipelineLayoutRef& outLayout,
    uint32 exposureStateBinding,
    std::string& error)
{
    RHIDescriptorSetLayoutDesc setLayoutDesc;
    setLayoutDesc.debugName = "SkyboxSetLayout";
    setLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Vertex | RHIShaderStage::Pixel);
    setLayoutDesc.AddBinding(1, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
    setLayoutDesc.AddBinding(2, RHIBindingType::Sampler, RHIShaderStage::Pixel);
    setLayoutDesc.AddBinding(exposureStateBinding,
                             RHIBindingType::ShaderResourceBuffer,
                             RHIShaderStage::Pixel);

    outSetLayout = device.CreateDescriptorSetLayout(setLayoutDesc);
    if (!outSetLayout)
    {
        error = "Failed to create skybox descriptor set layout";
        return false;
    }

    RHIPipelineLayoutDesc layoutDesc;
    layoutDesc.debugName = "SkyboxPipelineLayout";
    layoutDesc.setLayouts.push_back(outSetLayout.Get());

    outLayout = device.CreatePipelineLayout(layoutDesc);
    if (!outLayout)
    {
        error = "Failed to create skybox pipeline layout";
        return false;
    }

    return true;
}

bool RasterPipelines::CreateGPUSceneRasterPipelineLayout(
    IRHIDevice& device,
    RHIDescriptorSetLayoutRef& outSetLayout,
    RHIPipelineLayoutRef& outLayout,
    std::span<const RHIDescriptorSetLayoutRef> materialSetLayouts,
    std::string& error)
{
    if (materialSetLayouts.size() != 3 || !materialSetLayouts[0] || !materialSetLayouts[2])
    {
        error = "Cannot create GPU-scene raster layout without frame/material layouts";
        return false;
    }

    RHIDescriptorSetLayoutDesc objectSetDesc;
    objectSetDesc.debugName = "GPUSceneRasterObjectSetLayout";
    // b0 deliberately preserves the complete ObjectConstants prefix for the
    // DefaultLit pixel shader. The three VS SRVs remain stable for one bound
    // execution but can be updated or transition between later submissions.
    objectSetDesc
        .AddDynamicBinding(0, RHIBindingType::UniformBuffer,
                           RHIShaderStage::Vertex | RHIShaderStage::Pixel)
        .AddBinding(1, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex,
                    1, RHIResourceDataVolatility::StableWhileBound)
        .AddBinding(2, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex,
                    1, RHIResourceDataVolatility::StableWhileBound)
        .AddBinding(3, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::Vertex,
                    1, RHIResourceDataVolatility::StableWhileBound);
    outSetLayout =
        device.CreateDescriptorSetLayout(objectSetDesc);
    if (!outSetLayout)
    {
        error = "Failed to create GPU-scene raster object descriptor layout";
        return false;
    }

    RHIPipelineLayoutDesc layoutDesc;
    layoutDesc.debugName = "GPUSceneRasterPipelineLayout";
    layoutDesc.setLayouts = {
        materialSetLayouts[0].Get(),
        outSetLayout.Get(),
        materialSetLayouts[2].Get()};
    outLayout = device.CreatePipelineLayout(layoutDesc);
    if (!outLayout)
    {
        error = "Failed to create GPU-scene raster pipeline layout";
        return false;
    }

    return true;
}

} // namespace

bool RasterPipelineBinding::RetainForSubmission(RenderGraphPassContext& context) const
{
    if (!pipeline || !layout || !vertexShader ||
        !context.RetainSubmissionResource(Ref<RefCounted>(pipeline)) ||
        !context.RetainSubmissionResource(Ref<RefCounted>(layout)) ||
        !context.RetainSubmissionResource(Ref<RefCounted>(vertexShader)) ||
        (pixelShader && !context.RetainSubmissionResource(Ref<RefCounted>(pixelShader))))
    {
        return false;
    }

    for (const auto& setLayout : setLayouts)
    {
        if (setLayout && !context.RetainSubmissionResource(Ref<RefCounted>(setLayout)))
        {
            return false;
        }
    }
    return true;
}

std::unique_ptr<IRasterPipelines> CreateRasterPipelines()
{
    return std::make_unique<RasterPipelines>();
}
} // namespace RVX
