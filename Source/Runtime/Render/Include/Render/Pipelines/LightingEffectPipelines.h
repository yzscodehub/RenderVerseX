#pragma once

#include "RHI/RHI.h"

#include <functional>
#include <memory>
#include <string>

namespace RVX
{
    class PipelineStateStore;
    class RenderGraphBuilder;
    class RenderGraphPassContext;
    class RenderShaderProgramLoader;
    struct RenderShaderLoadDesc;

    enum class GTAOPipelineStage : uint8
    {
        Surface = 0,
        Horizon,
        BilateralHorizontal,
        BilateralVertical,
        Temporal,
    };

    enum class FroxelPipelineStage : uint8
    {
        Injection = 0,
        Integration,
        Temporal,
        Composite,
    };

    struct LightingEffectPipelineFeedback
    {
        uint32 created = 0;
        uint32 cacheHits = 0;
        uint32 cacheMisses = 0;
        uint64 stateHash = 0;
        bool onlyIfNoError = false;
        std::string error;
    };

    /** Exact pipeline dependencies frozen into one graph recording. */
    struct LightingEffectPipelineBinding
    {
        RHIPipelineRef pipeline;
        RHIPipelineLayoutRef layout;
        RHIDescriptorSetLayoutRef setLayout;
        RHIShaderRef shader;
        RHIShaderRef pixelShader;

        [[nodiscard]] bool IsComplete() const noexcept
        {
            return pipeline && layout && setLayout && shader &&
                (pipeline->IsCompute() || pixelShader);
        }

        [[nodiscard]] bool RetainForSubmission(RenderGraphBuilder& builder) const;
        [[nodiscard]] bool RetainForSubmission(RenderGraphPassContext& context) const;
    };

    /** Owns GTAO raster stages and the optional froxel compute stages. */
    class ILightingEffectPipelines
    {
    public:
        virtual ~ILightingEffectPipelines() = default;
        virtual void Configure(IRHIDevice& device, PipelineStateStore& store,
            std::function<void(const LightingEffectPipelineFeedback&)> feedback) = 0;
        [[nodiscard]] virtual bool LoadFroxelPrograms(
            RenderShaderProgramLoader& loader, const RenderShaderLoadDesc& request) = 0;
        [[nodiscard]] virtual bool LoadGTAOPrograms(
            RenderShaderProgramLoader& loader, const RenderShaderLoadDesc& request,
            const RHIShaderRef& fullscreenVertex, uint64 vertexHash) = 0;
        [[nodiscard]] virtual bool CreateGTAOLayout() = 0;
        [[nodiscard]] virtual bool PrewarmGTAO() = 0;
        virtual void SetReady() noexcept = 0;
        virtual void Reset() noexcept = 0;

        [[nodiscard]] virtual bool IsGTAOReady() const noexcept = 0;
        [[nodiscard]] virtual LightingEffectPipelineBinding GetGTAOBinding(GTAOPipelineStage stage) const = 0;
        [[nodiscard]] virtual RHIPipeline* GetGTAOPipeline(GTAOPipelineStage stage) const noexcept = 0;
        [[nodiscard]] virtual RHIPipelineLayout* GetGTAOLayout() const noexcept = 0;
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetGTAOSetLayout() const noexcept = 0;
        [[nodiscard]] virtual uint64 GetGTAOProgramHash(GTAOPipelineStage stage) const noexcept = 0;
        [[nodiscard]] virtual uint64 GetGTAOPipelineHash(GTAOPipelineStage stage) const noexcept = 0;

        [[nodiscard]] virtual bool IsFroxelReady() const noexcept = 0;
        [[nodiscard]] virtual LightingEffectPipelineBinding GetFroxelBinding(FroxelPipelineStage stage) const = 0;
        [[nodiscard]] virtual RHIPipeline* AcquireFroxelPipeline(FroxelPipelineStage stage) = 0;
        [[nodiscard]] virtual RHIPipelineLayout* GetFroxelLayout() const noexcept = 0;
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetFroxelSetLayout() const noexcept = 0;
    };

    [[nodiscard]] std::unique_ptr<ILightingEffectPipelines> CreateLightingEffectPipelines();
} // namespace RVX
