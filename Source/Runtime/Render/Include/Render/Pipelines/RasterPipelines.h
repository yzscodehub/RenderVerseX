#pragma once

#include "Core/Types.h"
#include "Render/Material/MaterialClassification.h"
#include "Render/Pipelines/RasterBindingTypes.h"
#include "RHI/RHI.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <span>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace RVX
{
    class PipelineStateStore;
    class RenderGraphPassContext;

    // The programs overlap shadow and velocity. The caller supplies the current
    // committed shader and layout generation for each synchronous request.
    struct RasterPipelineInputs
    {
        IRHIDevice* device = nullptr;
        RHIFormat defaultRenderTargetFormat = RHIFormat::Unknown;
        RHIFormat depthStencilFormat = RHIFormat::Unknown;
        bool reverseZ = false;
        RHIPipelineLayout* materialLayout = nullptr;
        RHIPipelineLayout* gpuSceneLayout = nullptr;
        const RHIDescriptorSetLayout* gpuSceneObjectLayout = nullptr;
        std::function<uint64(const RHIShader*)> getProgramHash;
        RHIShader* vertex = nullptr;
        RHIShader* rigidVertex = nullptr;
        RHIShader* pixel = nullptr;
        RHIShader* gpuDrivenVertex = nullptr;
        RHIShader* instancedMaterialVertex = nullptr;
        RHIShader* gpuSceneInstancedMaterialVertex = nullptr;
        RHIShader* gpuSceneVertex = nullptr;
        RHIShader* depthVertex = nullptr;
        RHIShader* rigidDepthVertex = nullptr;
        RHIShader* maskedDepthVertex = nullptr;
        RHIShader* rigidMaskedDepthVertex = nullptr;
        RHIShader* maskedDepthPixel = nullptr;
        RHIShader* gpuDrivenDepthVertex = nullptr;
        RHIShader* gpuSceneDepthVertex = nullptr;
        RHIShader* forwardSurfaceDataPixel = nullptr;
        RHIShader* gBufferPixel = nullptr;
        RHIPipelineLayout* skyboxLayout = nullptr;
        RHIShader* skyboxVertex = nullptr;
        RHIShader* skyboxPixel = nullptr;
        RHIPipelineLayout* uiLayout = nullptr;
        RHIShader* uiVertex = nullptr;
        RHIShader* uiPixel = nullptr;
        RHIShader* rigidObjectVelocityVertex = nullptr;
        RHIShader* objectVelocityVertex = nullptr;
        RHIShader* objectVelocityPixel = nullptr;
        RHIShader* rigidMaskedObjectVelocityVertex = nullptr;
        RHIShader* maskedObjectVelocityVertex = nullptr;
        RHIShader* maskedObjectVelocityPixel = nullptr;
        RHIShader* weightedOITAccumulationPixel = nullptr;
        const RHIDescriptorSetLayout* skyboxSetLayout = nullptr;
        const RHIDescriptorSetLayout* uiSetLayout = nullptr;
        RHIFormat weightedAccumulationFormat = RHIFormat::Unknown;
        RHIFormat weightedRevealageFormat = RHIFormat::Unknown;
        // The direct transport PS reads a longer material constant block.
        // Its pipeline domain stays distinct even for identical shader hashes.
        bool materialTransport = false;
    };

    enum class ShadowDepthPipelineUsage : uint8
    {
        Directional = 0,
        LocalForwardZ,
    };

    struct RasterPipelineFeedback
    {
        std::optional<uint64> stateHash;
        std::string error;
        bool primaryVariantUpdated = false;
        bool cacheHit = false;
        bool cacheMiss = false;
        bool created = false;
    };

    struct RasterPipelineBinding
    {
        RHIPipelineRef pipeline;
        RHIPipelineLayoutRef layout;
        RHIShaderRef vertexShader;
        RHIShaderRef pixelShader;
        std::vector<RHIDescriptorSetLayoutRef> setLayouts;

        [[nodiscard]] bool RetainForSubmission(RenderGraphPassContext& context) const;
    };

    inline ShadowDepthBiasState SanitizeRasterShadowDepthBias(const ShadowDepthBiasState& biasState)
    {
        const auto sanitize = [](float value, float maxValue)
        {
            if (!std::isfinite(value) || value <= 0.0f)
            {
                return 0.0f;
            }
            return std::min(value, maxValue);
        };

        ShadowDepthBiasState sanitized;
        sanitized.constantBias = sanitize(biasState.constantBias, 10000.0f);
        sanitized.slopeScaledBias = sanitize(biasState.slopeScaledBias, 16.0f);
        sanitized.biasClamp = 0.0f;
        return sanitized;
    }

    inline RHIBlendState MakeRasterOITAccumulationBlendState()
    {
        RHIBlendState blend = RHIBlendState::Default();
        blend.independentBlendEnable = true;

        RHIRenderTargetBlendState& accumulation = blend.renderTargets[0];
        accumulation.blendEnable = true;
        accumulation.srcColorBlend = RHIBlendFactor::One;
        accumulation.dstColorBlend = RHIBlendFactor::One;
        accumulation.colorBlendOp = RHIBlendOp::Add;
        accumulation.srcAlphaBlend = RHIBlendFactor::One;
        accumulation.dstAlphaBlend = RHIBlendFactor::One;
        accumulation.alphaBlendOp = RHIBlendOp::Add;
        accumulation.colorWriteMask = 0xFu;

        RHIRenderTargetBlendState& revealage = blend.renderTargets[1];
        revealage.blendEnable = true;
        revealage.srcColorBlend = RHIBlendFactor::Zero;
        revealage.dstColorBlend = RHIBlendFactor::InvSrcColor;
        revealage.colorBlendOp = RHIBlendOp::Add;
        revealage.srcAlphaBlend = RHIBlendFactor::Zero;
        revealage.dstAlphaBlend = RHIBlendFactor::One;
        revealage.alphaBlendOp = RHIBlendOp::Add;
        revealage.colorWriteMask = 0x1u;
        return blend;
    }

    class IRasterPipelines
    {
    public:
        virtual ~IRasterPipelines() = default;
        [[nodiscard]] virtual RasterPipelineBinding FindBinding(
            const RHIPipeline* pipeline) const = 0;
        virtual void ForgetLayout(
            const RHIPipelineLayout* layout, PipelineStateStore& stateStore) = 0;
        virtual void Reset() noexcept = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildDefaultLitPipelineDesc(
            const RasterPipelineInputs& inputs,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildGPUDrivenDefaultLitPipelineDesc(
            const RasterPipelineInputs& inputs,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode,
            bool reverseWinding) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildDepthOnlyPipelineDesc(
            const RasterPipelineInputs& inputs,
            MaterialCullMode cullMode,
            bool reverseWinding) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildInstancedMaterialDefaultLitPipelineDesc(
            const RasterPipelineInputs& inputs,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode,
            bool reverseWinding) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildRigidDepthOnlyPipelineDesc(
            const RasterPipelineInputs& inputs,
            MaterialCullMode cullMode,
            bool reverseWinding) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildGPUSceneDefaultLitPipelineDesc(
            const RasterPipelineInputs& inputs,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            bool instancedMaterial,
            MaterialCullMode cullMode,
            bool reverseWinding) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildMaskedDepthOnlyPipelineDesc(
            const RasterPipelineInputs& inputs,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildGPUDrivenDepthOnlyPipelineDesc(
            const RasterPipelineInputs& inputs,
            MaterialCullMode cullMode,
            bool reverseWinding) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildGPUSceneDepthOnlyPipelineDesc(
            const RasterPipelineInputs& inputs,
            MaterialCullMode cullMode,
            bool reverseWinding) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc MakeForwardSurfaceDataPipelineDesc(
            const RasterPipelineInputs& inputs,
            RHIGraphicsPipelineDesc pipelineDesc,
            const char* debugName) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc MakeGBufferPipelineDesc(
            const RasterPipelineInputs& inputs,
            RHIGraphicsPipelineDesc pipelineDesc,
            const char* debugName) const = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateDefaultLitPipeline(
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
            bool reactiveMaskMrt) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateGPUDrivenDefaultLitPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialPipelineVariant variant,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode,
            bool reverseWinding) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateDepthOnlyPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialCullMode cullMode,
            bool reverseWinding) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateInstancedMaterialDefaultLitPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialPipelineVariant variant,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode,
            bool reverseWinding) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateRigidDepthOnlyPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialCullMode cullMode,
            bool reverseWinding) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateGPUSceneDefaultLitPipeline(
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
            bool reverseWinding) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateMaskedDepthOnlyPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateGPUDrivenDepthOnlyPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialCullMode cullMode,
            bool reverseWinding) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateGPUSceneDepthOnlyPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            MaterialCullMode cullMode,
            bool reverseWinding) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateForwardSurfaceDataPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIGraphicsPipelineDesc pipelineDesc,
            MaterialPipelineVariant variant,
            uint32 purposeSalt,
            const char* debugName) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateGBufferPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIGraphicsPipelineDesc pipelineDesc,
            MaterialPipelineVariant variant,
            uint32 purposeSalt,
            const char* debugName) = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildShadowDepthPipelineDesc(
            const RasterPipelineInputs& inputs,
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildMaskedShadowDepthPipelineDesc(
            const RasterPipelineInputs& inputs,
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildInstancedShadowDepthPipelineDesc(
            const RasterPipelineInputs& inputs,
            const ShadowDepthBiasState& biasState,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildSkyboxPipelineDesc(
            const RasterPipelineInputs& inputs,
            RHIFormat outputFormat,
            bool depthTest) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildObjectVelocityPipelineDesc(
            const RasterPipelineInputs& inputs,
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildMaskedObjectVelocityPipelineDesc(
            const RasterPipelineInputs& inputs,
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) const = 0;

        [[nodiscard]] virtual RHIGraphicsPipelineDesc BuildUIPipelineDesc(
            const RasterPipelineInputs& inputs,
            RHIFormat outputFormat) const = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateShadowDepthPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateMaskedShadowDepthPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateInstancedShadowDepthPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            const ShadowDepthBiasState& biasState,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateSkyboxPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIFormat outputFormat,
            bool depthTest) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateObjectVelocityPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateMaskedObjectVelocityPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateUIPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIFormat outputFormat) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateWeightedBlendedOITAccumulationPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) = 0;

        [[nodiscard]] virtual RHIPipelineRef GetOrCreateTransparentTemporalRasterPipeline(
            const RasterPipelineInputs& inputs,
            PipelineStateStore& stateStore,
            RasterPipelineFeedback& feedback,
            RHIShader* vertexShader,
            RHIShader* pixelShader,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            bool weighted) = 0;

        [[nodiscard]] virtual bool CreateUIPipelineLayout(
            IRHIDevice& device,
            RHIDescriptorSetLayoutRef& outSetLayout,
            RHIPipelineLayoutRef& outLayout,
            std::string& error) = 0;

        [[nodiscard]] virtual bool CreateSkyboxPipelineLayout(
            IRHIDevice& device,
            RHIDescriptorSetLayoutRef& outSetLayout,
            RHIPipelineLayoutRef& outLayout,
            uint32 exposureStateBinding,
            std::string& error) = 0;

        [[nodiscard]] virtual bool CreateGPUSceneRasterPipelineLayout(
            IRHIDevice& device,
            RHIDescriptorSetLayoutRef& outSetLayout,
            RHIPipelineLayoutRef& outLayout,
            std::span<const RHIDescriptorSetLayoutRef> materialSetLayouts,
            std::string& error) = 0;
    };

    [[nodiscard]] std::unique_ptr<IRasterPipelines> CreateRasterPipelines();
} // namespace RVX
