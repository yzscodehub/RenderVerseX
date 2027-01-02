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
        LayeredDiffuseGI,
        LayeredDiffuseGIComposite,
        SceneDiffuseGI,
        ScreenDiffuseGI,
        GatherDiffuseGI,
        SceneGIProbePlan8,
        SceneGIProbeGather8,
        SurfaceDiffuseGI,
        RadianceDiffuseGI,
        AdaptiveDiffuseGI,
        SceneGIAdaptivePlan8,
    };

    /** Layout and shaders used by the pipeline for the selected recording. */
    struct RayTracingPipelineDependencies
    {
        RHIPipelineLayoutRef layout;
        std::array<RHIShaderRef, 4> shaders{};
        // Scene GI owns its trace or compute layouts. RHIPipelineLayout borrows them.
        std::array<RHIDescriptorSetLayoutRef, 3> setLayouts{};

        [[nodiscard]] bool RetainForSubmission(RenderGraphBuilder& builder) const;
        [[nodiscard]] bool RetainForSubmission(RenderGraphPassContext& context) const;
    };

    /** A matched pair. Keep both stages and their submission dependencies together. */
    struct CoatPipelines
    {
        RHIPipelineRef trace;
        RHIShaderTableRef table;
        RHIDescriptorSetLayoutRef traceLayout;
        RayTracingPipelineDependencies traceDependencies;
        RHIPipelineRef filter;
        RHIDescriptorSetLayoutRef filterLayout;
        RayTracingPipelineDependencies filterDependencies;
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
        /** Explicit wide-table variant. No legacy pipeline is substituted. */
        [[nodiscard]] virtual RHIPipeline* GetSceneDiffuseGIPipeline() { return nullptr; }
        [[nodiscard]] virtual RHIShaderTable* GetSceneDiffuseGIShaderTable() const { return nullptr; }
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetSceneDiffuseGISetLayout(uint32) const { return nullptr; }
        // Only providers with the layered programs expose this optional pipeline family.
        [[nodiscard]] virtual RHIPipeline* GetLayeredDiffuseGIPipeline() { return nullptr; }
        [[nodiscard]] virtual RHIShaderTable* GetLayeredDiffuseGIShaderTable() const { return nullptr; }
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetLayeredDiffuseGISetLayout() const { return nullptr; }
        [[nodiscard]] virtual RHIPipeline* GetLayeredDiffuseGICompositePipeline() { return nullptr; }
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetLayeredDiffuseGICompositeSetLayout() const { return nullptr; }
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
        /** Optional cooked programs. A failed request never returns a partial pair. */
        [[nodiscard]] virtual bool GetCoatPipelines(CoatPipelines& out)
        {
            out = {};
            return false;
        }
        /** Screen first-hit transport requires its own frame layout and shader table. */
        [[nodiscard]] virtual RHIPipeline* GetScreenDiffuseGIPipeline() { return nullptr; }
        [[nodiscard]] virtual RHIShaderTable* GetScreenDiffuseGIShaderTable() const { return nullptr; }
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetScreenDiffuseGISetLayout(uint32) const { return nullptr; }
        /** Optional probe transport programs are loaded independently on demand. */
        [[nodiscard]] virtual RHIPipeline* GetGatherDiffuseGIPipeline() { return nullptr; }
        [[nodiscard]] virtual RHIShaderTable* GetGatherDiffuseGIShaderTable() const { return nullptr; }
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetGatherDiffuseGISetLayout(uint32) const { return nullptr; }
        [[nodiscard]] virtual RHIPipeline* GetSceneGIProbePlan8Pipeline() { return nullptr; }
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetSceneGIProbePlan8SetLayout() const { return nullptr; }
        [[nodiscard]] virtual RHIPipeline* GetSceneGIProbeGather8Pipeline() { return nullptr; }
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetSceneGIProbeGather8SetLayout() const { return nullptr; }
        /** Compact gather with a read-only previous surface table and a new writable table. */
        [[nodiscard]] virtual RHIPipeline* GetSurfaceDiffuseGIPipeline() { return nullptr; }
        [[nodiscard]] virtual RHIShaderTable* GetSurfaceDiffuseGIShaderTable() const { return nullptr; }
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetSurfaceDiffuseGISetLayout(uint32) const { return nullptr; }
        /** The world-space tail cache is queried and updated in ray generation. */
        [[nodiscard]] virtual RHIPipeline* GetRadianceDiffuseGIPipeline() { return nullptr; }
        [[nodiscard]] virtual RHIShaderTable* GetRadianceDiffuseGIShaderTable() const { return nullptr; }
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetRadianceDiffuseGISetLayout(uint32) const { return nullptr; }
        /** Adaptive tracing reads a two-plane plan. The planner alone binds geometry history. */
        [[nodiscard]] virtual RHIPipeline* GetAdaptiveDiffuseGIPipeline() { return nullptr; }
        [[nodiscard]] virtual RHIShaderTable* GetAdaptiveDiffuseGIShaderTable() const { return nullptr; }
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetAdaptiveDiffuseGISetLayout(uint32) const { return nullptr; }
        [[nodiscard]] virtual RHIPipeline* GetSceneGIAdaptivePlan8Pipeline() { return nullptr; }
        [[nodiscard]] virtual RHIDescriptorSetLayout* GetSceneGIAdaptivePlan8SetLayout() const { return nullptr; }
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
