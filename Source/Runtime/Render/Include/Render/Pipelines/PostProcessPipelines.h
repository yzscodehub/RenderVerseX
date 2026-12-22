#pragma once

#include "Render/Pipelines/GraphicsPipelineStateHash.h"
#include "RHI/RHI.h"

#include <functional>
#include <memory>
#include <string>

namespace RVX
{
    class PipelineStateStore;
    class RenderGraphPassContext;
    class RenderShaderProgramLoader;

    enum class PostProcessLayout : uint8
    {
        Fullscreen,
        TAA,
        SSR,
        Outline,
        OutlineVerifier,
        OpaqueSceneColorPyramid,
        WeightedOITComposite,
        Count
    };

    enum class PostProcessEffect : uint8
    {
        ColorGrading,
        ChromaticAberration,
        FXAA,
        TAA,
        FilmGrain,
        Vignette,
        SSRHiZBase,
        SSRHiZReduce,
        SSRTrace,
        SSRResolve,
        Outline,
        OutlineVerifier,
        OpaqueSceneColorPyramid,
        WeightedOITComposite,
        CameraVelocity,
        Count
    };

    struct PostProcessLayoutBinding
    {
        RHIPipelineLayoutRef layout;
        RHIDescriptorSetLayoutRef setLayout;
    };

    struct PostProcessPipelineBinding : PostProcessLayoutBinding
    {
        RHIPipelineRef pipeline;
        RHIShaderRef vertexShader;
        RHIShaderRef pixelShader;

        [[nodiscard]] bool IsComplete() const noexcept
        {
            return pipeline && layout && setLayout && vertexShader && pixelShader;
        }

        [[nodiscard]] bool RetainForSubmission(RenderGraphPassContext& context) const;
    };

    enum class ExposureComputeStage : uint8
    {
        HistogramClear,
        HistogramBuild,
        Adaptation
    };

    struct ExposureComputeBinding : PostProcessLayoutBinding
    {
        RHIPipelineRef pipeline;
        RHIShaderRef computeShader;

        [[nodiscard]] bool IsComplete() const noexcept
        {
            return pipeline && layout && setLayout && computeShader;
        }

        [[nodiscard]] bool RetainForSubmission(RenderGraphPassContext& context) const;
    };

    enum class TransparentTemporalResolveVariant : uint8
    {
        Candidates,
        WithHistory,
        WithoutHistory
    };

    enum class PostProcessLookupOutcome : uint8
    {
        Invalid,
        Hit,
        Created,
        CreationFailed
    };

    struct PostProcessLookupEvent
    {
        PostProcessEffect effect;
        PostProcessLookupOutcome outcome;
        uint64 stateHash = 0;
        const char* error = nullptr;
    };

    class IPostProcessPipelineProvider
    {
    public:
        virtual ~IPostProcessPipelineProvider() = default;

        [[nodiscard]] virtual IRHIDevice* GetDevice() const noexcept = 0;
        [[nodiscard]] virtual PostProcessPipelineBinding GetDefault(
            PostProcessEffect effect) const = 0;
        [[nodiscard]] virtual PostProcessPipelineBinding Acquire(
            PostProcessEffect effect, RHIFormat outputFormat) = 0;
        [[nodiscard]] virtual ExposureComputeBinding AcquireExposure(ExposureComputeStage stage) = 0;
        [[nodiscard]] virtual PostProcessPipelineBinding AcquireTransparentTemporalResolve(
            TransparentTemporalResolveVariant variant) = 0;
    };

    enum class PostProcessAuxiliaryOutcome : uint8
    {
        Hit,
        Miss,
        Created,
        DefaultError,
        Error
    };

    struct PostProcessAuxiliaryEvent
    {
        PostProcessAuxiliaryOutcome outcome;
        uint32 pipelineCount = 0;
        const char* error = nullptr;
    };

    class IPostProcessPipelines : public IPostProcessPipelineProvider
    {
    public:
        virtual void Configure(IRHIDevice& device, PipelineStateStore& store,
            std::function<void(const PostProcessLookupEvent&)> onLookup) = 0;
        [[nodiscard]] virtual bool CreateLayout(PostProcessLayout layout, std::string& error) = 0;
        [[nodiscard]] virtual PostProcessLayoutBinding GetLayout(PostProcessLayout layout) const = 0;
        virtual void ConfigureProgram(PostProcessEffect effect, RHIShaderRef vertex,
            RHIShaderRef pixel, GraphicsPipelineShaderIdentity identity) = 0;
        [[nodiscard]] virtual bool Prewarm(PostProcessEffect effect, RHIFormat outputFormat) = 0;
        virtual void ConfigureAuxiliary(RenderShaderProgramLoader& loader, std::string shaderDirectory,
            RHIShaderRef exposureClear, RHIShaderRef exposureBuild, RHIShaderRef exposureAdaptation,
            std::function<void(const PostProcessAuxiliaryEvent&)> onAuxiliary) = 0;
        [[nodiscard]] virtual bool IsExposureComputePipelineReady() const noexcept = 0;
        [[nodiscard]] virtual RHIPipeline* GetExposureHistogramClearPipeline() = 0;
        [[nodiscard]] virtual RHIPipeline* GetExposureHistogramBuildPipeline() = 0;
        [[nodiscard]] virtual RHIPipeline* GetExposureAdaptationPipeline() = 0;
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetExposureComputeSetLayout() const noexcept = 0;
        [[nodiscard]] virtual RHIPipeline* GetTransmissionDepthPyramidPipeline() = 0;
        [[nodiscard]] virtual RHIPipeline* GetTransparentTemporalCandidateResolvePipeline() = 0;
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetTransparentTemporalCandidateResolveSetLayout() const noexcept = 0;
        [[nodiscard]] virtual RHIPipeline* GetTransparentTemporalResolvePipeline(bool allowHistory) = 0;
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetTransparentTemporalResolveSetLayout() const noexcept = 0;
        virtual void SetReady() noexcept = 0;
        virtual void Reset() noexcept = 0;
    };

    [[nodiscard]] std::unique_ptr<IPostProcessPipelines> CreatePostProcessPipelines();
} // namespace RVX
