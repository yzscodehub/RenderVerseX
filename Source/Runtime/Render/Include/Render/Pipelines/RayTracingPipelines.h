#pragma once

#include "RHI/RHI.h"

#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace RVX
{
    class PipelineStateStore;
    class RenderGraphBuilder;
    class RenderGraphPassContext;
    class RenderShaderProgramLoader;
    struct RenderShaderLoadDesc;
    struct ShaderMacro;

    enum class RayTracingLookupOutcome : uint8
    {
        Hit,
        Created,
        CreationFailed,
    };

    struct RayTracingLookupEvent
    {
        RayTracingLookupOutcome outcome;
        // Lazy ray-tracing and compute entries do not use a graphics key.
        std::optional<uint64> graphicsStateHash{};
    };

    enum class RayTracingPipelineKind : uint8
    {
        Shadow,
        Reflection,
        ReflectionComposite,
        ReflectionDenoise,
        DiffuseGI,
        DiffuseGISpatial,
        DiffuseGIComposite,
    };

    /** Layout and shaders used by the pipeline for the selected recording. */
    struct RayTracingPipelineDependencies
    {
        RHIPipelineLayoutRef layout;
        std::array<RHIShaderRef, 4> shaders{};

        [[nodiscard]] bool RetainForSubmission(RenderGraphBuilder& builder) const;
        [[nodiscard]] bool RetainForSubmission(RenderGraphPassContext& context) const;
    };

    /** Typed access to the ray-tracing and reflection pipeline family. */
    class IRayTracingPipelineProvider
    {
    public:
        virtual ~IRayTracingPipelineProvider() = default;
        [[nodiscard]] virtual bool IsReady() const noexcept = 0;
        [[nodiscard]] virtual IRHIDevice* GetDevice() const noexcept = 0;
        [[nodiscard]] virtual RayTracingPipelineDependencies GetDependencies(
            RayTracingPipelineKind kind) const = 0;
        [[nodiscard]] virtual RHIPipeline* GetDiffuseGIPipeline() = 0;
        [[nodiscard]] virtual RHIPipeline* GetDiffuseGICompositePipeline() = 0;
        [[nodiscard]] virtual RHIPipeline* GetDiffuseGISpatialPipeline() = 0;
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetDiffuseGISpatialSetLayout() const = 0;
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetDiffuseGICompositeSetLayout() const = 0;
        [[nodiscard]] virtual RHIShaderTable* GetDiffuseGIShaderTable() const = 0;
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetDiffuseGISetLayout() const = 0;
        [[nodiscard]] virtual RHIPipeline* GetRayTracedReflectionCompositePipeline() const = 0;
        [[nodiscard]] virtual RHIPipeline* GetRayTracedReflectionCompositePipeline(RHIFormat outputFormat) = 0;
        [[nodiscard]] virtual RHIPipeline* GetRayTracedReflectionDenoisePipeline() const = 0;
        [[nodiscard]] virtual RHIPipeline* GetRayTracedReflectionDenoisePipeline(RHIFormat outputFormat) = 0;
        [[nodiscard]] virtual RHIPipeline* GetRayTracedShadowPipeline() const = 0;
        [[nodiscard]] virtual RHIPipeline* GetRayTracedReflectionPipeline() const = 0;
        [[nodiscard]] virtual RHIShaderTable* GetRayTracedShadowShaderTable() const = 0;
        [[nodiscard]] virtual RHIShaderTable* GetRayTracedReflectionShaderTable() const = 0;
        [[nodiscard]] virtual RHIPipelineLayout* GetRayTracedReflectionDenoiseLayout() const = 0;
        [[nodiscard]] virtual RHIPipelineLayout* GetRayTracedShadowLayout() const = 0;
        [[nodiscard]] virtual RHIPipelineLayout* GetRayTracedReflectionLayout() const = 0;
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetRayTracedReflectionDenoiseSetLayout() const = 0;
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetRayTracedShadowSetLayout() const = 0;
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetRayTracedReflectionSetLayout() const = 0;
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetRayTracedReflectionCompositeSetLayout() const = 0;
    };

    /** Stages follow the renderer's established shader and PSO initialization order. */
    class IRayTracingPipelines : public IRayTracingPipelineProvider
    {
    public:
        virtual void Configure(IRHIDevice& device, RenderShaderProgramLoader& loader,
                       PipelineStateStore& store, std::string shaderDirectory,
                       RHIFormat intermediateFormat, std::function<void(std::string)> onError,
                       std::function<void(const RayTracingLookupEvent&)> onLookup) = 0;
        virtual bool LoadReflectionPostPrograms(const RenderShaderLoadDesc& vsDesc, const ShaderMacro& fullscreenUVYMappingDefine) = 0;
        virtual bool LoadRayTracingPrograms() = 0;
        virtual bool CreateRayTracedReflectionDenoisePipelineLayout() = 0;
        virtual bool CreateRayTracedShadowPipelineLayout() = 0;
        virtual bool CreateRayTracedReflectionPipelineLayout() = 0;
        virtual bool CreateRayTracedShadowPipeline() = 0;
        virtual bool CreateRayTracedReflectionPipeline() = 0;
        virtual bool PrewarmReflectionComposite() = 0;
        virtual bool PrewarmReflectionDenoise() = 0;
        virtual void BindReflectionCompositeLayout(RHIPipelineLayout* layout, RHIDescriptorSetLayout* setLayout) = 0;
        virtual void SetReady() noexcept = 0;
        virtual void Reset() noexcept = 0;
    };

    [[nodiscard]] std::unique_ptr<IRayTracingPipelines> CreateRayTracingPipelines();
} // namespace RVX
