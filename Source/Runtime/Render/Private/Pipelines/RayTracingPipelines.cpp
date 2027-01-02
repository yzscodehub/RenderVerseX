#include "Render/Pipelines/RayTracingPipelines.h"

#include "Core/Log.h"
#include "Core/MathTypes.h"
#include "RayTracing/CoatFilter.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Pipelines/GraphicsPipelineStateHash.h"
#include "Render/Pipelines/PipelineStateStore.h"
#include "Render/Pipelines/RenderShaderProgramLoader.h"
#include "Render/RayTracing/RayTracingResourceBindings.h"
#include "Render/RayTracing/SceneGIRequirements.h"

#include <algorithm>
#include <array>
#include <span>
#include <utility>

namespace RVX
{
namespace
{
    namespace RTShadowBindings = RayTracingResourceBindings::Shadow;
    namespace RTReflectionBindings = RayTracingResourceBindings::Reflection;
    constexpr uint32 RVX_PIPELINE_PURPOSE_DEFAULT = 0x50445354u;
    constexpr std::array<const char*, 4> RVX_GI_ENTRIES{
        "DiffuseGIRayGen", "DiffuseGIMiss", "DiffuseGIAnyHit", "DiffuseGIClosestHit"};
    constexpr std::array<RHIShaderStage, 4> RVX_GI_STAGES{
        RHIShaderStage::RayGeneration, RHIShaderStage::Miss, RHIShaderStage::AnyHit, RHIShaderStage::ClosestHit};

    // Each program uses the same contract for validating normalized DXIL/
    // SPIR-V reflection and creating its three physical layouts.
    constexpr std::array<RHIShaderInterfaceBinding, 23> RVX_SCENE_GI_BINDINGS{{
        {0, 0, RHIBindingType::AccelerationStructure},
        {0, 1, RHIBindingType::StorageTexture},
        {0, 2, RHIBindingType::SampledTexture},
        {0, 3, RHIBindingType::SampledTexture},
        {0, 4, RHIBindingType::SampledTexture},
        {0, 5, RHIBindingType::Sampler},
        {0, 6, RHIBindingType::UniformBuffer},
        {0, 7, RHIBindingType::ShaderResourceBuffer},
        {0, 8, RHIBindingType::ShaderResourceBuffer},
        {0, 9, RHIBindingType::ShaderResourceBuffer},
        {0, 10, RHIBindingType::StorageBuffer},
        {0, 11, RHIBindingType::SampledTexture},
        {0, 12, RHIBindingType::SampledTexture},
        {0, 13, RHIBindingType::SampledTexture},
        {0, 14, RHIBindingType::UniformBuffer},
        {0, 15, RHIBindingType::ShaderResourceBuffer},
        {0, 16, RHIBindingType::ShaderResourceBuffer},
        {0, 17, RHIBindingType::ShaderResourceBuffer},
        {1, 0, RHIBindingType::SampledTexture, RVX_SCENE_GI_TABLE_CAPACITY},
        {2, 0, RHIBindingType::ShaderResourceBuffer, RVX_SCENE_GI_TABLE_CAPACITY},
        {2, RVX_SCENE_GI_TABLE_CAPACITY, RHIBindingType::ShaderResourceBuffer, RVX_SCENE_GI_TABLE_CAPACITY},
        {2, 2 * RVX_SCENE_GI_TABLE_CAPACITY, RHIBindingType::ShaderResourceBuffer, RVX_SCENE_GI_TABLE_CAPACITY},
        {2, 3 * RVX_SCENE_GI_TABLE_CAPACITY, RHIBindingType::ShaderResourceBuffer, RVX_SCENE_GI_TABLE_CAPACITY},
    }};

    constexpr auto RVX_SCREEN_SCENE_GI_BINDINGS = []
    {
        std::array<RHIShaderInterfaceBinding, RVX_SCENE_GI_BINDINGS.size() + 4> bindings{};
        auto next = std::copy(RVX_SCENE_GI_BINDINGS.begin(), RVX_SCENE_GI_BINDINGS.end(), bindings.begin());
        for (uint32 slot = 18; slot <= 20; ++slot)
            *next++ = {0, slot, RHIBindingType::SampledTexture};
        *next = {0, 21, RHIBindingType::ShaderResourceBuffer};
        return bindings;
    }();

    constexpr auto RVX_CACHE_SCENE_GI_BINDINGS = []
    {
        std::array<RHIShaderInterfaceBinding, RVX_SCENE_GI_BINDINGS.size() + 2> bindings{};
        auto next = std::copy(RVX_SCENE_GI_BINDINGS.begin(), RVX_SCENE_GI_BINDINGS.end(), bindings.begin());
        *next++ = {0, 18, RHIBindingType::ShaderResourceBuffer};
        *next = {0, 19, RHIBindingType::StorageBuffer};
        return bindings;
    }();

    std::string BindingLocation(const RHIShaderInterfaceBinding& binding)
    {
        return "set " + std::to_string(binding.set) + " binding " + std::to_string(binding.binding);
    }

    using SceneGIContract = std::span<const RHIShaderInterfaceBinding>;
    using SceneGICoverage = std::array<bool, RVX_SCREEN_SCENE_GI_BINDINGS.size()>;
    static_assert(RVX_CACHE_SCENE_GI_BINDINGS.size() <= SceneGICoverage{}.size());

    enum class SceneGICacheAccess : uint8
    {
        None,
        RayGenerationAndClosestHit,
        RayGenerationOnly,
    };

    struct SceneGITraceProgram
    {
        const char* name;
        const char* layoutName;
        const char* pipelineName;
        const char* frameLayoutName = "SceneGIFrameLayout";
        SceneGIContract contract{RVX_SCENE_GI_BINDINGS};
        bool (*supports)(const RHICapabilities&) noexcept = SupportsSceneGI;
        SceneGICacheAccess cacheAccess = SceneGICacheAccess::None;
        bool requireRayGenPlan = false;
    };

    enum class SceneGIProbePass : uint8
    {
        Plan8,
        Gather8,
        AdaptivePlan8,
    };

    std::string ValidateSceneGIStage(const RenderShaderLoadResult& loaded,
                                     const RenderShaderLoadDesc& request,
                                     SceneGIContract contract, SceneGICoverage& coverage)
    {
        const auto& shader = *loaded.shader.Get();
        const auto& actual = shader.GetInterface();
        if (shader.GetStage() != request.stage || shader.GetEntryPoint() != request.entryPoint ||
            !actual.available || actual.schemaVersion != RVX_RHI_SHADER_INTERFACE_SCHEMA_VERSION ||
            actual.stage != request.stage || !actual.pushConstants.empty())
            return "invalid stage, entry point or shader interface";

        for (const auto& binding : actual.bindings)
        {
            const auto it = std::find_if(contract.begin(), contract.end(),
                [&](const auto& row) { return row.set == binding.set && row.binding == binding.binding; });
            if (it == contract.end())
                return "unexpected " + BindingLocation(binding);
            const auto index = static_cast<size_t>(it - contract.begin());
            if (coverage[index])
                return "duplicate " + BindingLocation(binding);
            if (it->type != binding.type)
                return BindingLocation(binding) + " type mismatch, expected " +
                    std::to_string(static_cast<uint32>(it->type)) + ", got " +
                    std::to_string(static_cast<uint32>(binding.type));
            if (it->count != binding.count)
                return BindingLocation(binding) + " count mismatch, expected " +
                    std::to_string(it->count) + ", got " + std::to_string(binding.count);
            coverage[index] = true;
        }
        const auto reflected = BuildRHIShaderInterface(request.stage, loaded.compileResult.reflection);
        const auto mismatch = std::mismatch(actual.bindings.begin(), actual.bindings.end(),
            reflected.bindings.begin(), reflected.bindings.end(),
            [](const auto& a, const auto& b)
            {
                return a.set == b.set && a.binding == b.binding && a.type == b.type && a.count == b.count;
            });
        if (mismatch.first != actual.bindings.end())
            return "provider reflection mismatch at " + BindingLocation(*mismatch.first);
        if (mismatch.second != reflected.bindings.end())
            return "provider reflection has extra " + BindingLocation(*mismatch.second);
        if (!reflected.available || reflected.hash != actual.hash)
            return "provider reflection does not match the RHI shader interface";
        return {};
    }

    enum class DiffuseGIVariant : uint8
    {
        Single,
        Layered,
    };

    struct DiffuseGIPipelineEntry
    {
        RHIDescriptorSetLayoutRef setLayout;
        RayTracingPipelineDependencies dependencies;
        RHIPipelineRef pipeline;

        void Reset() noexcept
        {
            pipeline.Reset();
            dependencies = {};
            setLayout.Reset();
        }
    };

    struct DiffuseGITraceEntry
    {
        DiffuseGIPipelineEntry state;
        RHIShaderTableRef table;

        void Reset() noexcept
        {
            table.Reset();
            state.Reset();
        }
    };

    class RayTracingPipelines final : public IRayTracingPipelines
    {
    public:
        void Configure(IRHIDevice& device, RenderShaderProgramLoader& loader,
                       PipelineStateStore& store, std::string shaderDirectory,
                       RHIFormat intermediateFormat, std::function<void(std::string)> onError,
                       std::function<void(const RayTracingLookupEvent&)> onLookup) override
        {
            Reset();
            m_device = &device;
            m_shaderProgramLoader = &loader;
            m_pipelineStateStore = &store;
            m_shaderDir = std::move(shaderDirectory);
            m_postProcessIntermediateFormat = intermediateFormat;
            m_onError = std::move(onError);
            m_onLookup = std::move(onLookup);
        }

        bool LoadReflectionPostPrograms(const RenderShaderLoadDesc& vsDesc, const ShaderMacro& fullscreenUVYMappingDefine) override;
        bool LoadRayTracingPrograms() override;
        bool CreateRayTracedReflectionDenoisePipelineLayout() override;
        bool CreateRayTracedShadowPipelineLayout() override;
        bool CreateRayTracedReflectionPipelineLayout() override;
        bool CreateRayTracedShadowPipeline() override;
        bool CreateRayTracedReflectionPipeline() override;
        bool PrewarmReflectionComposite() override
        {
            m_rayTracedReflectionCompositePipeline =
                GetOrCreateRayTracedReflectionCompositePipeline(m_postProcessIntermediateFormat);
            return static_cast<bool>(m_rayTracedReflectionCompositePipeline);
        }
        bool PrewarmReflectionDenoise() override
        {
            m_rayTracedReflectionDenoisePipeline =
                GetOrCreateRayTracedReflectionDenoisePipeline(m_postProcessIntermediateFormat);
            return static_cast<bool>(m_rayTracedReflectionDenoisePipeline);
        }
        void BindReflectionCompositeLayout(RHIPipelineLayout* layout, RHIDescriptorSetLayout* setLayout) override
        {
            m_compositeLayout = RHIPipelineLayoutRef(layout);
            m_compositeSetLayout = RHIDescriptorSetLayoutRef(setLayout);
        }
        void SetReady() noexcept override { m_ready = true; }
        bool IsReady() const noexcept override { return m_ready; }
        IRHIDevice* GetDevice() const noexcept override { return m_device; }
        RayTracingPipelineDependencies GetDependencies(
            RayTracingPipelineKind kind) const override;
        void Reset() noexcept override;
        bool GetCoatPipelines(CoatPipelines& out) override;
        RHIPipeline* GetDiffuseGIPipeline() override
        {
            return GetOrCreateDiffuseGIPipeline(DiffuseGIVariant::Single);
        }
        RHIPipeline* GetDiffuseGICompositePipeline() override
        {
            return GetOrCreateDiffuseGICompositePipeline(DiffuseGIVariant::Single);
        }
        RHIPipeline* GetDiffuseGISpatialPipeline() override;
        RHIDescriptorSetLayout* GetDiffuseGISpatialSetLayout() const override { return m_diffuseGISpatialSetLayout.Get(); }
        RHIDescriptorSetLayout* GetDiffuseGICompositeSetLayout() const override { return m_diffuseGIComposite.setLayout.Get(); }
        RHIShaderTable* GetDiffuseGIShaderTable() const override { return m_diffuseGI.table.Get(); }
        RHIDescriptorSetLayout* GetDiffuseGISetLayout() const override { return m_diffuseGI.state.setLayout.Get(); }
        RHIPipeline* GetSceneDiffuseGIPipeline() override
        {
            return GetOrCreateSceneDiffuseGI(m_sceneDiffuseGI,
                {"SceneDiffuseGI", "SceneDiffuseGIPipelineLayout", "SceneDiffuseGIPipeline"});
        }
        RHIShaderTable* GetSceneDiffuseGIShaderTable() const override { return m_sceneDiffuseGI.table.Get(); }
        RHIDescriptorSetLayout* GetSceneDiffuseGISetLayout(uint32 set) const override
        {
            const auto& layouts = m_sceneDiffuseGI.state.dependencies.setLayouts;
            return set < layouts.size() ? layouts[set].Get() : nullptr;
        }
        RHIPipeline* GetScreenDiffuseGIPipeline() override
        {
            return GetOrCreateSceneDiffuseGI(m_screenDiffuseGI,
                {"ScreenDiffuseGI", "ScreenDiffuseGIPipelineLayout", "ScreenDiffuseGIPipeline",
                 "ScreenGIFrameLayout", RVX_SCREEN_SCENE_GI_BINDINGS, SupportsScreenSceneGI});
        }
        RHIShaderTable* GetScreenDiffuseGIShaderTable() const override { return m_screenDiffuseGI.table.Get(); }
        RHIDescriptorSetLayout* GetScreenDiffuseGISetLayout(uint32 set) const override
        {
            const auto& layouts = m_screenDiffuseGI.state.dependencies.setLayouts;
            return set < layouts.size() ? layouts[set].Get() : nullptr;
        }
        RHIPipeline* GetGatherDiffuseGIPipeline() override
        {
            return GetOrCreateSceneDiffuseGI(m_gatherDiffuseGI,
                {"GatherDiffuseGI", "GatherDiffuseGIPipelineLayout", "GatherDiffuseGIPipeline"});
        }
        RHIShaderTable* GetGatherDiffuseGIShaderTable() const override { return m_gatherDiffuseGI.table.Get(); }
        RHIDescriptorSetLayout* GetGatherDiffuseGISetLayout(uint32 set) const override
        {
            const auto& layouts = m_gatherDiffuseGI.state.dependencies.setLayouts;
            return set < layouts.size() ? layouts[set].Get() : nullptr;
        }
        RHIPipeline* GetSurfaceDiffuseGIPipeline() override
        {
            return GetOrCreateSceneDiffuseGI(m_surfaceDiffuseGI,
                {"SurfaceDiffuseGI", "SurfaceDiffuseGIPipelineLayout", "SurfaceDiffuseGIPipeline",
                 "SurfaceGIFrameLayout", RVX_CACHE_SCENE_GI_BINDINGS, SupportsSurfaceSceneGI,
                 SceneGICacheAccess::RayGenerationAndClosestHit});
        }
        RHIShaderTable* GetSurfaceDiffuseGIShaderTable() const override { return m_surfaceDiffuseGI.table.Get(); }
        RHIDescriptorSetLayout* GetSurfaceDiffuseGISetLayout(uint32 set) const override
        {
            const auto& layouts = m_surfaceDiffuseGI.state.dependencies.setLayouts;
            return set < layouts.size() ? layouts[set].Get() : nullptr;
        }
        RHIPipeline* GetRadianceDiffuseGIPipeline() override
        {
            return GetOrCreateSceneDiffuseGI(m_radianceDiffuseGI,
                {"RadianceDiffuseGI", "RadianceDiffuseGIPipelineLayout", "RadianceDiffuseGIPipeline",
                 "RadianceGIFrameLayout", RVX_CACHE_SCENE_GI_BINDINGS, SupportsRadianceSceneGI,
                 SceneGICacheAccess::RayGenerationOnly});
        }
        RHIShaderTable* GetRadianceDiffuseGIShaderTable() const override { return m_radianceDiffuseGI.table.Get(); }
        RHIDescriptorSetLayout* GetRadianceDiffuseGISetLayout(uint32 set) const override
        {
            const auto& layouts = m_radianceDiffuseGI.state.dependencies.setLayouts;
            return set < layouts.size() ? layouts[set].Get() : nullptr;
        }
        RHIPipeline* GetAdaptiveDiffuseGIPipeline() override
        {
            return GetOrCreateSceneDiffuseGI(m_adaptiveDiffuseGI,
                {.name = "AdaptiveDiffuseGI",
                 .layoutName = "AdaptiveDiffuseGIPipelineLayout",
                 .pipelineName = "AdaptiveDiffuseGIPipeline",
                 .frameLayoutName = "AdaptiveGIFrameLayout",
                 .supports = SupportsAdaptiveSceneGI,
                 .requireRayGenPlan = true});
        }
        RHIShaderTable* GetAdaptiveDiffuseGIShaderTable() const override { return m_adaptiveDiffuseGI.table.Get(); }
        RHIDescriptorSetLayout* GetAdaptiveDiffuseGISetLayout(uint32 set) const override
        {
            const auto& layouts = m_adaptiveDiffuseGI.state.dependencies.setLayouts;
            return set < layouts.size() ? layouts[set].Get() : nullptr;
        }
        RHIPipeline* GetSceneGIAdaptivePlan8Pipeline() override
        {
            return GetOrCreateSceneGIProbe(SceneGIProbePass::AdaptivePlan8);
        }
        RHIDescriptorSetLayout* GetSceneGIAdaptivePlan8SetLayout() const override
        {
            return m_sceneGIAdaptivePlan8.setLayout.Get();
        }
        RHIPipeline* GetSceneGIProbePlan8Pipeline() override
        {
            return GetOrCreateSceneGIProbe(SceneGIProbePass::Plan8);
        }
        RHIDescriptorSetLayout* GetSceneGIProbePlan8SetLayout() const override
        {
            return m_sceneGIProbePlan8.setLayout.Get();
        }
        RHIPipeline* GetSceneGIProbeGather8Pipeline() override
        {
            return GetOrCreateSceneGIProbe(SceneGIProbePass::Gather8);
        }
        RHIDescriptorSetLayout* GetSceneGIProbeGather8SetLayout() const override
        {
            return m_sceneGIProbeGather8.setLayout.Get();
        }
        RHIPipeline* GetLayeredDiffuseGIPipeline() override
        {
            return GetOrCreateDiffuseGIPipeline(DiffuseGIVariant::Layered);
        }
        RHIPipeline* GetLayeredDiffuseGICompositePipeline() override
        {
            return GetOrCreateDiffuseGICompositePipeline(DiffuseGIVariant::Layered);
        }
        RHIDescriptorSetLayout* GetLayeredDiffuseGICompositeSetLayout() const override
        {
            return m_layeredDiffuseGIComposite.setLayout.Get();
        }
        RHIShaderTable* GetLayeredDiffuseGIShaderTable() const override { return m_layeredDiffuseGI.table.Get(); }
        RHIDescriptorSetLayout* GetLayeredDiffuseGISetLayout() const override { return m_layeredDiffuseGI.state.setLayout.Get(); }
        RHIPipeline* GetRayTracedReflectionCompositePipeline() const override { return m_rayTracedReflectionCompositePipeline.Get(); }
        RHIPipeline* GetRayTracedReflectionCompositePipeline(RHIFormat outputFormat) override;
        RHIPipeline* GetRayTracedReflectionDenoisePipeline() const override { return m_rayTracedReflectionDenoisePipeline.Get(); }
        RHIPipeline* GetRayTracedReflectionDenoisePipeline(RHIFormat outputFormat) override;
        RHIPipeline* GetRayTracedShadowPipeline() const override { return m_rayTracedShadowPipeline.Get(); }
        RHIPipeline* GetRayTracedReflectionPipeline() const override { return m_rayTracedReflectionPipeline.Get(); }
        RHIShaderTable* GetRayTracedShadowShaderTable() const override { return m_rayTracedShadowShaderTable.Get(); }
        RHIShaderTable* GetRayTracedReflectionShaderTable() const override { return m_rayTracedReflectionShaderTable.Get(); }
        RHIPipelineLayout* GetRayTracedReflectionDenoiseLayout() const override { return m_rayTracedReflectionDenoisePipelineLayout.Get(); }
        RHIPipelineLayout* GetRayTracedShadowLayout() const override { return m_rayTracedShadowPipelineLayout.Get(); }
        RHIPipelineLayout* GetRayTracedReflectionLayout() const override { return m_rayTracedReflectionPipelineLayout.Get(); }
        RHIDescriptorSetLayout* GetRayTracedReflectionDenoiseSetLayout() const override { return m_rayTracedReflectionDenoiseSetLayout.Get(); }
        RHIDescriptorSetLayout* GetRayTracedShadowSetLayout() const override { return m_rayTracedShadowSetLayout.Get(); }
        RHIDescriptorSetLayout* GetRayTracedReflectionSetLayout() const override { return m_rayTracedReflectionSetLayout.Get(); }
        RHIDescriptorSetLayout* GetRayTracedReflectionCompositeSetLayout() const override
        {
            return m_compositeSetLayout.Get();
        }

    private:
        RHIPipeline* CreateGITrace(DiffuseGITraceEntry& entry, RHIDescriptorSetLayoutRef setLayout,
                                   RayTracingPipelineDependencies dependencies, const char* debugName,
                                   uint32 payloadSize = 80);
        RHIPipeline* CreateGICompute(DiffuseGIPipelineEntry& entry, const RHIDescriptorSetLayoutDesc& bindings,
                                     RHIShaderRef shader, const char* debugName, bool sceneProbe = false);
        RHIPipeline* GetOrCreateDiffuseGIPipeline(DiffuseGIVariant variant);
        RHIPipeline* GetOrCreateSceneDiffuseGI(DiffuseGITraceEntry& entry, SceneGITraceProgram program);
        RHIPipeline* GetOrCreateSceneGIProbe(SceneGIProbePass pass);
        RHIPipeline* GetOrCreateDiffuseGICompositePipeline(DiffuseGIVariant variant);
        RHIGraphicsPipelineDesc BuildRayTracedReflectionCompositePipelineDesc(RHIFormat outputFormat) const;
        RHIGraphicsPipelineDesc BuildRayTracedReflectionDenoisePipelineDesc(RHIFormat outputFormat) const;
        RHIPipelineRef GetOrCreateRayTracedReflectionCompositePipeline(RHIFormat outputFormat);
        RHIPipelineRef GetOrCreateRayTracedReflectionDenoisePipeline(RHIFormat outputFormat);

        void SetLastError(std::string error)
        {
            if (m_onError)
            {
                m_onError(std::move(error));
            }
        }

        void ReportLookup(const RayTracingLookupEvent& event)
        {
            if (m_onLookup)
            {
                m_onLookup(event);
            }
        }

        IRHIDevice* m_device = nullptr;
        RenderShaderProgramLoader* m_shaderProgramLoader = nullptr;
        PipelineStateStore* m_pipelineStateStore = nullptr;
        std::string m_shaderDir;
        RHIFormat m_postProcessIntermediateFormat = RHIFormat::Unknown;
        std::function<void(std::string)> m_onError;
        std::function<void(const RayTracingLookupEvent&)> m_onLookup;
        bool m_ready = false;

        RHIPipelineLayoutRef m_compositeLayout;
        RHIDescriptorSetLayoutRef m_compositeSetLayout;
        DiffuseGITraceEntry m_diffuseGI;
        DiffuseGITraceEntry m_sceneDiffuseGI;
        DiffuseGITraceEntry m_screenDiffuseGI;
        DiffuseGITraceEntry m_gatherDiffuseGI;
        DiffuseGITraceEntry m_surfaceDiffuseGI;
        DiffuseGITraceEntry m_radianceDiffuseGI;
        DiffuseGITraceEntry m_adaptiveDiffuseGI;
        DiffuseGIPipelineEntry m_sceneGIAdaptivePlan8;
        DiffuseGIPipelineEntry m_sceneGIProbePlan8;
        DiffuseGIPipelineEntry m_sceneGIProbeGather8;
        DiffuseGITraceEntry m_layeredDiffuseGI;
        DiffuseGITraceEntry m_coatTrace;
        DiffuseGIPipelineEntry m_coatFilter;
        DiffuseGIPipelineEntry m_diffuseGIComposite;
        DiffuseGIPipelineEntry m_layeredDiffuseGIComposite;
        RHIShaderRef m_diffuseGISpatialShader;
        RHIPipelineRef m_diffuseGISpatialPipeline;
        RHIDescriptorSetLayoutRef m_diffuseGISpatialSetLayout;
        RHIPipelineLayoutRef m_diffuseGISpatialLayout;
        RHIShaderRef m_rayTracedReflectionCompositeVertexShader;
        RHIShaderRef m_rayTracedReflectionCompositePixelShader;
        RHIShaderRef m_rayTracedReflectionDenoiseVertexShader;
        RHIShaderRef m_rayTracedReflectionDenoisePixelShader;
        RHIShaderRef m_rayTracedShadowRayGenShader;
        RHIShaderRef m_rayTracedShadowMissShader;
        RHIShaderRef m_rayTracedShadowClosestHitShader;
        RHIShaderRef m_rayTracedShadowAnyHitShader;
        RHIShaderRef m_rayTracedReflectionRayGenShader;
        RHIShaderRef m_rayTracedReflectionMissShader;
        RHIShaderRef m_rayTracedReflectionClosestHitShader;
        RHIShaderRef m_rayTracedReflectionAnyHitShader;
        std::unique_ptr<ShaderProgramMetadata> m_rayTracedReflectionCompositeVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rayTracedReflectionCompositePsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rayTracedReflectionDenoiseVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rayTracedReflectionDenoisePsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rayTracedShadowRayGenCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rayTracedShadowMissCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rayTracedShadowClosestHitCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rayTracedShadowAnyHitCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rayTracedReflectionRayGenCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rayTracedReflectionMissCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rayTracedReflectionClosestHitCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rayTracedReflectionAnyHitCompileResult;
        RHIDescriptorSetLayoutRef m_rayTracedReflectionDenoiseSetLayout;
        RHIPipelineLayoutRef m_rayTracedReflectionDenoisePipelineLayout;
        RHIDescriptorSetLayoutRef m_rayTracedShadowSetLayout;
        RHIPipelineLayoutRef m_rayTracedShadowPipelineLayout;
        RHIDescriptorSetLayoutRef m_rayTracedReflectionSetLayout;
        RHIPipelineLayoutRef m_rayTracedReflectionPipelineLayout;
        RHIPipelineRef m_rayTracedReflectionCompositePipeline;
        RHIPipelineRef m_rayTracedReflectionDenoisePipeline;
        RHIPipelineRef m_rayTracedShadowPipeline;
        RHIShaderTableRef m_rayTracedShadowShaderTable;
        RHIPipelineRef m_rayTracedReflectionPipeline;
        RHIShaderTableRef m_rayTracedReflectionShaderTable;
    };

bool RayTracingPipelines::LoadReflectionPostPrograms(
    const RenderShaderLoadDesc& vsDesc, const ShaderMacro& fullscreenUVYMappingDefine)
{
    const RHIBackendType backend = m_device->GetBackendType();
    const std::string rayTracedReflectionCompositeShaderPath =
        m_shaderDir + "/PostProcess/RayTracedReflectionComposite.hlsl";
    const std::string rayTracedReflectionDenoiseShaderPath =
        m_shaderDir + "/PostProcess/RayTracedReflectionDenoise.hlsl";
    RenderShaderLoadDesc reflectionCompositeVsDesc = vsDesc;
    reflectionCompositeVsDesc.path = rayTracedReflectionCompositeShaderPath;
    reflectionCompositeVsDesc.entryPoint = "VSMain";
    reflectionCompositeVsDesc.stage = RHIShaderStage::Vertex;
    reflectionCompositeVsDesc.defines.push_back(fullscreenUVYMappingDefine);
    if (backend == RHIBackendType::DX11)
    {
        reflectionCompositeVsDesc.targetProfile = "vs_5_0";
    }

    auto reflectionCompositeVsResult = m_shaderProgramLoader->LoadFromFile(m_device, reflectionCompositeVsDesc);
    if (!reflectionCompositeVsResult.compileResult.success)
    {
        SetLastError("Failed to compile RayTracedReflectionComposite vertex shader: " +
                     reflectionCompositeVsResult.compileResult.errorMessage);
        return false;
    }
    if (!reflectionCompositeVsResult.shader)
    {
        SetLastError("Failed to create RayTracedReflectionComposite vertex shader");
        return false;
    }
    m_rayTracedReflectionCompositeVertexShader = reflectionCompositeVsResult.shader;
    m_rayTracedReflectionCompositeVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(reflectionCompositeVsResult.compileResult));

    RenderShaderLoadDesc reflectionCompositePsDesc = reflectionCompositeVsDesc;
    reflectionCompositePsDesc.entryPoint = "PSMain";
    reflectionCompositePsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        reflectionCompositePsDesc.targetProfile = "ps_5_0";
    }

    auto reflectionCompositePsResult = m_shaderProgramLoader->LoadFromFile(m_device, reflectionCompositePsDesc);
    if (!reflectionCompositePsResult.compileResult.success)
    {
        SetLastError("Failed to compile RayTracedReflectionComposite pixel shader: " +
                     reflectionCompositePsResult.compileResult.errorMessage);
        return false;
    }
    if (!reflectionCompositePsResult.shader)
    {
        SetLastError("Failed to create RayTracedReflectionComposite pixel shader");
        return false;
    }
    m_rayTracedReflectionCompositePixelShader = reflectionCompositePsResult.shader;
    m_rayTracedReflectionCompositePsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(reflectionCompositePsResult.compileResult));

    RenderShaderLoadDesc reflectionDenoiseVsDesc = vsDesc;
    reflectionDenoiseVsDesc.path = rayTracedReflectionDenoiseShaderPath;
    reflectionDenoiseVsDesc.entryPoint = "VSMain";
    reflectionDenoiseVsDesc.stage = RHIShaderStage::Vertex;
    reflectionDenoiseVsDesc.defines.push_back(fullscreenUVYMappingDefine);
    if (backend == RHIBackendType::DX11)
    {
        reflectionDenoiseVsDesc.targetProfile = "vs_5_0";
    }

    auto reflectionDenoiseVsResult = m_shaderProgramLoader->LoadFromFile(m_device, reflectionDenoiseVsDesc);
    if (!reflectionDenoiseVsResult.compileResult.success)
    {
        SetLastError("Failed to compile RayTracedReflectionDenoise vertex shader: " +
                     reflectionDenoiseVsResult.compileResult.errorMessage);
        return false;
    }
    if (!reflectionDenoiseVsResult.shader)
    {
        SetLastError("Failed to create RayTracedReflectionDenoise vertex shader");
        return false;
    }
    m_rayTracedReflectionDenoiseVertexShader = reflectionDenoiseVsResult.shader;
    m_rayTracedReflectionDenoiseVsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(reflectionDenoiseVsResult.compileResult));

    RenderShaderLoadDesc reflectionDenoisePsDesc = reflectionDenoiseVsDesc;
    reflectionDenoisePsDesc.entryPoint = "PSMain";
    reflectionDenoisePsDesc.stage = RHIShaderStage::Pixel;
    if (backend == RHIBackendType::DX11)
    {
        reflectionDenoisePsDesc.targetProfile = "ps_5_0";
    }

    auto reflectionDenoisePsResult = m_shaderProgramLoader->LoadFromFile(m_device, reflectionDenoisePsDesc);
    if (!reflectionDenoisePsResult.compileResult.success)
    {
        SetLastError("Failed to compile RayTracedReflectionDenoise pixel shader: " +
                     reflectionDenoisePsResult.compileResult.errorMessage);
        return false;
    }
    if (!reflectionDenoisePsResult.shader)
    {
        SetLastError("Failed to create RayTracedReflectionDenoise pixel shader");
        return false;
    }
    m_rayTracedReflectionDenoisePixelShader = reflectionDenoisePsResult.shader;
    m_rayTracedReflectionDenoisePsCompileResult =
        std::make_unique<ShaderProgramMetadata>(std::move(reflectionDenoisePsResult.compileResult));
    return true;
}

bool RayTracingPipelines::LoadRayTracingPrograms()
{
    const RHIBackendType backend = m_device->GetBackendType();
    const std::string rayTracedShadowShaderPath = m_shaderDir + "/RayTracing/RayTracedShadow.hlsl";
    const std::string rayTracedReflectionShaderPath = m_shaderDir + "/RayTracing/RayTracedReflection.hlsl";
    const bool compileRayTracingShaders =
        (backend == RHIBackendType::DX12 || backend == RHIBackendType::Vulkan) &&
        m_device->GetCapabilities().supportsRaytracingPipeline;

    if (compileRayTracingShaders)
    {
        RenderShaderLoadDesc rayGenDesc;
        rayGenDesc.path = rayTracedShadowShaderPath;
        rayGenDesc.entryPoint = "RayGen";
        rayGenDesc.stage = RHIShaderStage::RayGeneration;
        rayGenDesc.backend = backend;
        rayGenDesc.targetProfile = "lib_6_3";
        rayGenDesc.enableDebugInfo = true;

        auto rayGenResult = m_shaderProgramLoader->LoadFromFile(m_device, rayGenDesc);
        if (!rayGenResult.compileResult.success)
        {
            SetLastError("Failed to compile RayTracedShadow ray-generation shader: " +
                         rayGenResult.compileResult.errorMessage);
            return false;
        }
        if (!rayGenResult.shader)
        {
            SetLastError("Failed to create RayTracedShadow ray-generation shader");
            return false;
        }
        m_rayTracedShadowRayGenShader = rayGenResult.shader;
        m_rayTracedShadowRayGenCompileResult =
            std::make_unique<ShaderProgramMetadata>(std::move(rayGenResult.compileResult));

        RenderShaderLoadDesc missDesc = rayGenDesc;
        missDesc.entryPoint = "ShadowMiss";
        missDesc.stage = RHIShaderStage::Miss;
        auto missResult = m_shaderProgramLoader->LoadFromFile(m_device, missDesc);
        if (!missResult.compileResult.success)
        {
            SetLastError("Failed to compile RayTracedShadow miss shader: " + missResult.compileResult.errorMessage);
            return false;
        }
        if (!missResult.shader)
        {
            SetLastError("Failed to create RayTracedShadow miss shader");
            return false;
        }
        m_rayTracedShadowMissShader = missResult.shader;
        m_rayTracedShadowMissCompileResult =
            std::make_unique<ShaderProgramMetadata>(std::move(missResult.compileResult));

        RenderShaderLoadDesc closestHitDesc = rayGenDesc;
        closestHitDesc.entryPoint = "ShadowClosestHit";
        closestHitDesc.stage = RHIShaderStage::ClosestHit;
        auto closestHitResult = m_shaderProgramLoader->LoadFromFile(m_device, closestHitDesc);
        if (!closestHitResult.compileResult.success)
        {
            SetLastError("Failed to compile RayTracedShadow closest-hit shader: " +
                         closestHitResult.compileResult.errorMessage);
            return false;
        }
        if (!closestHitResult.shader)
        {
            SetLastError("Failed to create RayTracedShadow closest-hit shader");
            return false;
        }
        m_rayTracedShadowClosestHitShader = closestHitResult.shader;
        m_rayTracedShadowClosestHitCompileResult =
            std::make_unique<ShaderProgramMetadata>(std::move(closestHitResult.compileResult));

        RenderShaderLoadDesc anyHitDesc = rayGenDesc;
        anyHitDesc.entryPoint = "ShadowAnyHit";
        anyHitDesc.stage = RHIShaderStage::AnyHit;
        auto anyHitResult = m_shaderProgramLoader->LoadFromFile(m_device, anyHitDesc);
        if (!anyHitResult.compileResult.success)
        {
            SetLastError("Failed to compile RayTracedShadow any-hit shader: " +
                         anyHitResult.compileResult.errorMessage);
            return false;
        }
        if (!anyHitResult.shader)
        {
            SetLastError("Failed to create RayTracedShadow any-hit shader");
            return false;
        }
        m_rayTracedShadowAnyHitShader = anyHitResult.shader;
        m_rayTracedShadowAnyHitCompileResult =
            std::make_unique<ShaderProgramMetadata>(std::move(anyHitResult.compileResult));

        RenderShaderLoadDesc reflectionRayGenDesc = rayGenDesc;
        reflectionRayGenDesc.path = rayTracedReflectionShaderPath;
        reflectionRayGenDesc.entryPoint = "ReflectionRayGen";
        auto reflectionRayGenResult = m_shaderProgramLoader->LoadFromFile(m_device, reflectionRayGenDesc);
        if (!reflectionRayGenResult.compileResult.success)
        {
            SetLastError("Failed to compile RayTracedReflection ray-generation shader: " +
                         reflectionRayGenResult.compileResult.errorMessage);
            return false;
        }
        if (!reflectionRayGenResult.shader)
        {
            SetLastError("Failed to create RayTracedReflection ray-generation shader");
            return false;
        }
        m_rayTracedReflectionRayGenShader = reflectionRayGenResult.shader;
        m_rayTracedReflectionRayGenCompileResult =
            std::make_unique<ShaderProgramMetadata>(std::move(reflectionRayGenResult.compileResult));

        RenderShaderLoadDesc reflectionMissDesc = reflectionRayGenDesc;
        reflectionMissDesc.entryPoint = "ReflectionMiss";
        reflectionMissDesc.stage = RHIShaderStage::Miss;
        auto reflectionMissResult = m_shaderProgramLoader->LoadFromFile(m_device, reflectionMissDesc);
        if (!reflectionMissResult.compileResult.success)
        {
            SetLastError("Failed to compile RayTracedReflection miss shader: " +
                         reflectionMissResult.compileResult.errorMessage);
            return false;
        }
        if (!reflectionMissResult.shader)
        {
            SetLastError("Failed to create RayTracedReflection miss shader");
            return false;
        }
        m_rayTracedReflectionMissShader = reflectionMissResult.shader;
        m_rayTracedReflectionMissCompileResult =
            std::make_unique<ShaderProgramMetadata>(std::move(reflectionMissResult.compileResult));

        RenderShaderLoadDesc reflectionClosestHitDesc = reflectionRayGenDesc;
        reflectionClosestHitDesc.entryPoint = "ReflectionClosestHit";
        reflectionClosestHitDesc.stage = RHIShaderStage::ClosestHit;
        auto reflectionClosestHitResult = m_shaderProgramLoader->LoadFromFile(m_device, reflectionClosestHitDesc);
        if (!reflectionClosestHitResult.compileResult.success)
        {
            SetLastError("Failed to compile RayTracedReflection closest-hit shader: " +
                         reflectionClosestHitResult.compileResult.errorMessage);
            return false;
        }
        if (!reflectionClosestHitResult.shader)
        {
            SetLastError("Failed to create RayTracedReflection closest-hit shader");
            return false;
        }
        m_rayTracedReflectionClosestHitShader = reflectionClosestHitResult.shader;
        m_rayTracedReflectionClosestHitCompileResult =
            std::make_unique<ShaderProgramMetadata>(std::move(reflectionClosestHitResult.compileResult));

        RenderShaderLoadDesc reflectionAnyHitDesc = reflectionRayGenDesc;
        reflectionAnyHitDesc.entryPoint = "ReflectionAnyHit";
        reflectionAnyHitDesc.stage = RHIShaderStage::AnyHit;
        auto reflectionAnyHitResult = m_shaderProgramLoader->LoadFromFile(m_device, reflectionAnyHitDesc);
        if (!reflectionAnyHitResult.compileResult.success)
        {
            SetLastError("Failed to compile RayTracedReflection any-hit shader: " +
                         reflectionAnyHitResult.compileResult.errorMessage);
            return false;
        }
        if (!reflectionAnyHitResult.shader)
        {
            SetLastError("Failed to create RayTracedReflection any-hit shader");
            return false;
        }
        m_rayTracedReflectionAnyHitShader = reflectionAnyHitResult.shader;
        m_rayTracedReflectionAnyHitCompileResult =
            std::make_unique<ShaderProgramMetadata>(std::move(reflectionAnyHitResult.compileResult));
    }
    return true;
}

void RayTracingPipelines::Reset() noexcept
{
    m_ready = false;
    m_coatTrace.Reset();
    m_coatFilter.Reset();
    m_diffuseGI.Reset();
    m_sceneDiffuseGI.Reset();
    m_screenDiffuseGI.Reset();
    m_gatherDiffuseGI.Reset();
    m_surfaceDiffuseGI.Reset();
    m_radianceDiffuseGI.Reset();
    m_adaptiveDiffuseGI.Reset();
    m_sceneGIAdaptivePlan8.Reset();
    m_sceneGIProbePlan8.Reset();
    m_sceneGIProbeGather8.Reset();
    m_layeredDiffuseGI.Reset();
    m_diffuseGIComposite.Reset();
    m_layeredDiffuseGIComposite.Reset();
    m_rayTracedShadowShaderTable.Reset();
    m_rayTracedReflectionShaderTable.Reset();
    m_diffuseGISpatialPipeline.Reset();
    m_rayTracedReflectionCompositePipeline.Reset();
    m_rayTracedReflectionDenoisePipeline.Reset();
    m_rayTracedShadowPipeline.Reset();
    m_rayTracedReflectionPipeline.Reset();
    m_diffuseGISpatialSetLayout.Reset();
    m_diffuseGISpatialLayout.Reset();
    m_rayTracedReflectionDenoiseSetLayout.Reset();
    m_rayTracedReflectionDenoisePipelineLayout.Reset();
    m_rayTracedShadowSetLayout.Reset();
    m_rayTracedShadowPipelineLayout.Reset();
    m_rayTracedReflectionSetLayout.Reset();
    m_rayTracedReflectionPipelineLayout.Reset();
    m_diffuseGISpatialShader.Reset();
    m_rayTracedReflectionCompositeVertexShader.Reset();
    m_rayTracedReflectionCompositePixelShader.Reset();
    m_rayTracedReflectionDenoiseVertexShader.Reset();
    m_rayTracedReflectionDenoisePixelShader.Reset();
    m_rayTracedShadowRayGenShader.Reset();
    m_rayTracedShadowMissShader.Reset();
    m_rayTracedShadowClosestHitShader.Reset();
    m_rayTracedShadowAnyHitShader.Reset();
    m_rayTracedReflectionRayGenShader.Reset();
    m_rayTracedReflectionMissShader.Reset();
    m_rayTracedReflectionClosestHitShader.Reset();
    m_rayTracedReflectionAnyHitShader.Reset();
    m_rayTracedReflectionCompositeVsCompileResult.reset();
    m_rayTracedReflectionCompositePsCompileResult.reset();
    m_rayTracedReflectionDenoiseVsCompileResult.reset();
    m_rayTracedReflectionDenoisePsCompileResult.reset();
    m_rayTracedShadowRayGenCompileResult.reset();
    m_rayTracedShadowMissCompileResult.reset();
    m_rayTracedShadowClosestHitCompileResult.reset();
    m_rayTracedShadowAnyHitCompileResult.reset();
    m_rayTracedReflectionRayGenCompileResult.reset();
    m_rayTracedReflectionMissCompileResult.reset();
    m_rayTracedReflectionClosestHitCompileResult.reset();
    m_rayTracedReflectionAnyHitCompileResult.reset();
    m_compositeLayout.Reset();
    m_compositeSetLayout.Reset();
    m_device = nullptr;
    m_shaderProgramLoader = nullptr;
    m_pipelineStateStore = nullptr;
    m_shaderDir.clear();
    m_postProcessIntermediateFormat = RHIFormat::Unknown;
    m_onError = {};
    m_onLookup = {};
}

bool RayTracingPipelines::CreateRayTracedReflectionDenoisePipelineLayout()
{
    RHIDescriptorSetLayoutDesc setLayoutDesc;
    setLayoutDesc.debugName = "RayTracedReflectionDenoiseSetLayout";
    setLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer, RHIShaderStage::Pixel);
    setLayoutDesc.AddBinding(1, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
    setLayoutDesc.AddBinding(2, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);
    setLayoutDesc.AddBinding(3, RHIBindingType::SampledTexture, RHIShaderStage::Pixel);

    m_rayTracedReflectionDenoiseSetLayout = m_device->CreateDescriptorSetLayout(setLayoutDesc);
    if (!m_rayTracedReflectionDenoiseSetLayout)
    {
        SetLastError("Failed to create ray-traced reflection denoise descriptor set layout");
        return false;
    }

    RHIPipelineLayoutDesc layoutDesc;
    layoutDesc.debugName = "RayTracedReflectionDenoisePipelineLayout";
    layoutDesc.setLayouts.push_back(m_rayTracedReflectionDenoiseSetLayout.Get());

    m_rayTracedReflectionDenoisePipelineLayout = m_device->CreatePipelineLayout(layoutDesc);
    if (!m_rayTracedReflectionDenoisePipelineLayout)
    {
        SetLastError("Failed to create ray-traced reflection denoise pipeline layout");
        return false;
    }

    RVX_CORE_DEBUG("RayTracingPipelines: Created ray-traced reflection denoise pipeline layout");
    return true;
}

bool RayTracingPipelines::CreateRayTracedShadowPipelineLayout()
{
    if (!m_device || !m_device->GetCapabilities().supportsRaytracingPipeline)
    {
        return true;
    }

    RHIDescriptorSetLayoutDesc setLayoutDesc;
    setLayoutDesc.debugName = "RayTracedShadowSetLayout";
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_TLAS_BINDING, RHIBindingType::AccelerationStructure, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_OUTPUT_MASK_BINDING, RHIBindingType::StorageTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_SCENE_DEPTH_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_CONSTANTS_BINDING, RHIBindingType::UniformBuffer, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_MASK_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_DEPTH_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_OUTPUT_DEPTH_BINDING, RHIBindingType::StorageTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_PREVIOUS_NORMAL_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_OUTPUT_NORMAL_BINDING, RHIBindingType::StorageTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_ALPHA_METADATA_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_ALPHA_TEXTURES_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing, RTShadowBindings::RVX_RT_SHADOW_MAX_ALPHA_TEXTURES);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_ALPHA_INDEX_BUFFERS_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing, RTShadowBindings::RVX_RT_SHADOW_MAX_ALPHA_GEOMETRY_BUFFERS);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_ALPHA_UV_BUFFERS_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing, RTShadowBindings::RVX_RT_SHADOW_MAX_ALPHA_GEOMETRY_BUFFERS);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_MATERIAL_METADATA_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_MATERIAL_TEXTURES_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing, RTShadowBindings::RVX_RT_SHADOW_MAX_MATERIAL_TEXTURES);
    setLayoutDesc.AddBinding(RTShadowBindings::RVX_RT_SHADOW_SCENE_VELOCITY_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing);

    m_rayTracedShadowSetLayout = m_device->CreateDescriptorSetLayout(setLayoutDesc);
    if (!m_rayTracedShadowSetLayout)
    {
        SetLastError("Failed to create ray-traced shadow descriptor set layout");
        return false;
    }

    RHIPipelineLayoutDesc layoutDesc;
    layoutDesc.debugName = "RayTracedShadowPipelineLayout";
    layoutDesc.setLayouts.push_back(m_rayTracedShadowSetLayout.Get());

    m_rayTracedShadowPipelineLayout = m_device->CreatePipelineLayout(layoutDesc);
    if (!m_rayTracedShadowPipelineLayout)
    {
        SetLastError("Failed to create ray-traced shadow pipeline layout");
        return false;
    }

    RVX_CORE_DEBUG("RayTracingPipelines: Created ray-traced shadow pipeline layout");
    return true;
}

bool RayTracingPipelines::CreateRayTracedReflectionPipelineLayout()
{
    if (!m_device || !m_device->GetCapabilities().supportsRaytracingPipeline)
    {
        return true;
    }

    RHIDescriptorSetLayoutDesc setLayoutDesc;
    setLayoutDesc.debugName = "RayTracedReflectionSetLayout";
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_TLAS_BINDING, RHIBindingType::AccelerationStructure, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_BINDING, RHIBindingType::StorageTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_SCENE_COLOR_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_SCENE_DEPTH_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_CONSTANTS_BINDING, RHIBindingType::UniformBuffer, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_MATERIAL_METADATA_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_MATERIAL_TEXTURES_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing, RTReflectionBindings::RVX_RT_REFLECTION_MAX_MATERIAL_TEXTURES);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_PREVIOUS_HISTORY_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_PREVIOUS_DEPTH_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_DEPTH_BINDING, RHIBindingType::StorageTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_PREVIOUS_NORMAL_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_OUTPUT_NORMAL_BINDING, RHIBindingType::StorageTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_GEOMETRY_METADATA_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_INDEX_BUFFERS_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing, RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_UV_BUFFERS_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing, RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_NORMAL_BUFFERS_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing, RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_TANGENT_BUFFERS_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing, RTReflectionBindings::RVX_RT_REFLECTION_MAX_GEOMETRY_BUFFERS);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_SCENE_VELOCITY_BINDING, RHIBindingType::SampledTexture, RHIShaderStage::AllRayTracing);
    setLayoutDesc.AddBinding(RTReflectionBindings::RVX_RT_REFLECTION_EXPOSURE_STATE_BINDING, RHIBindingType::ShaderResourceBuffer, RHIShaderStage::AllRayTracing);

    m_rayTracedReflectionSetLayout = m_device->CreateDescriptorSetLayout(setLayoutDesc);
    if (!m_rayTracedReflectionSetLayout)
    {
        SetLastError("Failed to create ray-traced reflection descriptor set layout");
        return false;
    }

    RHIPipelineLayoutDesc layoutDesc;
    layoutDesc.debugName = "RayTracedReflectionPipelineLayout";
    layoutDesc.setLayouts.push_back(m_rayTracedReflectionSetLayout.Get());

    m_rayTracedReflectionPipelineLayout = m_device->CreatePipelineLayout(layoutDesc);
    if (!m_rayTracedReflectionPipelineLayout)
    {
        SetLastError("Failed to create ray-traced reflection pipeline layout");
        return false;
    }

    RVX_CORE_DEBUG("RayTracingPipelines: Created ray-traced reflection pipeline layout");
    return true;
}

bool RayTracingPipelines::CreateRayTracedShadowPipeline()
{
    if (!m_device || !m_device->GetCapabilities().supportsRaytracingPipeline)
    {
        return true;
    }

    if (!m_rayTracedShadowRayGenShader ||
        !m_rayTracedShadowMissShader ||
        !m_rayTracedShadowClosestHitShader ||
        !m_rayTracedShadowAnyHitShader ||
        !m_rayTracedShadowPipelineLayout)
    {
        SetLastError("Ray-traced shadow pipeline resources are incomplete");
        return false;
    }

    RHIRayTracingPipelineDesc pipelineDesc;
    pipelineDesc.pipelineLayout = m_rayTracedShadowPipelineLayout.Get();
    pipelineDesc.maxRecursionDepth = 1;
    pipelineDesc.maxPayloadSize = sizeof(uint32);
    pipelineDesc.maxAttributeSize = sizeof(float) * 2;
    pipelineDesc.debugName = "RayTracedShadowPipeline";

    RHIRayTracingShaderGroupDesc rayGenGroup;
    rayGenGroup.type = RHIRayTracingShaderGroupType::General;
    rayGenGroup.exportName = "RayGen";
    rayGenGroup.generalShader = m_rayTracedShadowRayGenShader.Get();
    pipelineDesc.shaderGroups.push_back(rayGenGroup);

    RHIRayTracingShaderGroupDesc missGroup;
    missGroup.type = RHIRayTracingShaderGroupType::General;
    missGroup.exportName = "ShadowMiss";
    missGroup.generalShader = m_rayTracedShadowMissShader.Get();
    pipelineDesc.shaderGroups.push_back(missGroup);

    RHIRayTracingShaderGroupDesc hitGroup;
    hitGroup.type = RHIRayTracingShaderGroupType::TrianglesHitGroup;
    hitGroup.exportName = "ShadowHitGroup";
    hitGroup.closestHitShader = m_rayTracedShadowClosestHitShader.Get();
    hitGroup.anyHitShader = m_rayTracedShadowAnyHitShader.Get();
    pipelineDesc.shaderGroups.push_back(hitGroup);

    m_rayTracedShadowPipeline = m_device->CreateRayTracingPipeline(pipelineDesc);
    if (!m_rayTracedShadowPipeline)
    {
        SetLastError("Failed to create ray-traced shadow pipeline");
        return false;
    }

    RHIShaderTableDesc shaderTableDesc;
    shaderTableDesc.rayTracingPipelineOwner = m_rayTracedShadowPipeline;
    shaderTableDesc.rayTracingPipeline = m_rayTracedShadowPipeline.Get();
    shaderTableDesc.rayGenerationRecords.push_back({0});
    shaderTableDesc.missRecords.push_back({1});
    shaderTableDesc.hitGroupRecords.push_back({2});
    shaderTableDesc.debugName = "RayTracedShadowShaderTable";

    m_rayTracedShadowShaderTable = m_device->CreateShaderTable(shaderTableDesc);
    if (!m_rayTracedShadowShaderTable)
    {
        SetLastError("Failed to create ray-traced shadow shader table");
        return false;
    }

    return true;
}

bool RayTracingPipelines::CreateRayTracedReflectionPipeline()
{
    if (!m_device || !m_device->GetCapabilities().supportsRaytracingPipeline)
    {
        return true;
    }

    if (!m_rayTracedReflectionRayGenShader ||
        !m_rayTracedReflectionMissShader ||
        !m_rayTracedReflectionClosestHitShader ||
        !m_rayTracedReflectionAnyHitShader ||
        !m_rayTracedReflectionPipelineLayout)
    {
        SetLastError("Ray-traced reflection pipeline resources are incomplete");
        return false;
    }

    RHIRayTracingPipelineDesc pipelineDesc;
    pipelineDesc.pipelineLayout = m_rayTracedReflectionPipelineLayout.Get();
    pipelineDesc.maxRecursionDepth = 1;
    pipelineDesc.maxPayloadSize = sizeof(Vec4) + sizeof(float);
    pipelineDesc.maxAttributeSize = sizeof(float) * 2;
    pipelineDesc.debugName = "RayTracedReflectionPipeline";

    RHIRayTracingShaderGroupDesc rayGenGroup;
    rayGenGroup.type = RHIRayTracingShaderGroupType::General;
    rayGenGroup.exportName = "ReflectionRayGen";
    rayGenGroup.generalShader = m_rayTracedReflectionRayGenShader.Get();
    pipelineDesc.shaderGroups.push_back(rayGenGroup);

    RHIRayTracingShaderGroupDesc missGroup;
    missGroup.type = RHIRayTracingShaderGroupType::General;
    missGroup.exportName = "ReflectionMiss";
    missGroup.generalShader = m_rayTracedReflectionMissShader.Get();
    pipelineDesc.shaderGroups.push_back(missGroup);

    RHIRayTracingShaderGroupDesc hitGroup;
    hitGroup.type = RHIRayTracingShaderGroupType::TrianglesHitGroup;
    hitGroup.exportName = "ReflectionHitGroup";
    hitGroup.closestHitShader = m_rayTracedReflectionClosestHitShader.Get();
    hitGroup.anyHitShader = m_rayTracedReflectionAnyHitShader.Get();
    pipelineDesc.shaderGroups.push_back(hitGroup);

    m_rayTracedReflectionPipeline = m_device->CreateRayTracingPipeline(pipelineDesc);
    if (!m_rayTracedReflectionPipeline)
    {
        SetLastError("Failed to create ray-traced reflection pipeline");
        return false;
    }

    RHIShaderTableDesc shaderTableDesc;
    shaderTableDesc.rayTracingPipelineOwner = m_rayTracedReflectionPipeline;
    shaderTableDesc.rayTracingPipeline = m_rayTracedReflectionPipeline.Get();
    shaderTableDesc.rayGenerationRecords.push_back({0});
    shaderTableDesc.missRecords.push_back({1});
    shaderTableDesc.hitGroupRecords.push_back({2});
    shaderTableDesc.debugName = "RayTracedReflectionShaderTable";

    m_rayTracedReflectionShaderTable = m_device->CreateShaderTable(shaderTableDesc);
    if (!m_rayTracedReflectionShaderTable)
    {
        SetLastError("Failed to create ray-traced reflection shader table");
        return false;
    }

    return true;
}

RHIPipeline* RayTracingPipelines::GetOrCreateSceneDiffuseGI(
    DiffuseGITraceEntry& entry, SceneGITraceProgram program)
{
    const auto fail = [this, program](std::string reason) -> RHIPipeline*
    {
        SetLastError(std::string(program.name) + ": " + reason);
        ReportLookup({RayTracingLookupOutcome::CreationFailed});
        return nullptr;
    };
    if (!m_ready || !m_device || !m_shaderProgramLoader)
        return fail("provider is not ready");
    const auto& caps = m_device->GetCapabilities();
    if (caps.backendType != m_device->GetBackendType() || !program.supports(caps))
    {
        if (program.cacheAccess == SceneGICacheAccess::RayGenerationAndClosestHit)
            return fail("surface trace or compute requirements not met");
        if (program.cacheAccess == SceneGICacheAccess::RayGenerationOnly)
            return fail("radiance trace or compute requirements not met");
        if (program.requireRayGenPlan)
            return fail("adaptive trace or compute requirements not met");
        return fail("ray tracing or non-uniform descriptor array requirements not met");
    }
    if (entry.state.pipeline)
    {
        ReportLookup({RayTracingLookupOutcome::Hit});
        return entry.state.pipeline.Get();
    }

    // Build locally. A failed load, layout, PSO or SBT must leave no part
    // of this variant visible to a later recording or retry.
    RayTracingPipelineDependencies dependencies;
    const auto contract = program.contract;
    SceneGICoverage coverage{};
    for (size_t i = 0; i < dependencies.shaders.size(); ++i)
    {
        RenderShaderLoadDesc request;
        request.path = m_shaderDir + "/RayTracing/" + program.name + ".hlsl";
        request.stage = RVX_GI_STAGES[i];
        request.entryPoint = RVX_GI_ENTRIES[i];
        request.backend = caps.backendType;
        auto loaded = m_shaderProgramLoader->LoadFromFile(m_device, request);
        if (!loaded.compileResult.success || !loaded.shader)
            return fail(request.entryPoint + " unavailable: " + loaded.compileResult.errorMessage);
        // Radiance transport integrates the secondary path in raygen. A
        // surface-cache hit program has a different ABI despite the same sets.
        const bool rayGen = request.stage == RHIShaderStage::RayGeneration;
        const auto stageContract = !rayGen && program.cacheAccess == SceneGICacheAccess::RayGenerationOnly
            ? SceneGIContract{RVX_SCENE_GI_BINDINGS} : contract;
        SceneGICoverage stageCoverage{};
        const auto error = ValidateSceneGIStage(loaded, request, stageContract, stageCoverage);
        if (!error.empty())
            return fail(request.entryPoint + " " + error);
        // Header validation in raygen cannot satisfy the independent table
        // accesses in closest hit. Require each stage before merging coverage.
        const bool requiresExtras = rayGen ||
            (program.cacheAccess == SceneGICacheAccess::RayGenerationAndClosestHit &&
             request.stage == RHIShaderStage::ClosestHit);
        for (size_t j = 0; j < contract.size(); ++j)
        {
            const bool plan = program.requireRayGenPlan && rayGen && contract[j].set == 0u &&
                              contract[j].binding == 12u;
            if (!stageCoverage[j] && (plan || (requiresExtras && j >= RVX_SCENE_GI_BINDINGS.size())))
                return fail(request.entryPoint + " missing " + BindingLocation(contract[j]));
            coverage[j] = coverage[j] || stageCoverage[j];
        }
        dependencies.shaders[i] = std::move(loaded.shader);
    }
    for (size_t i = 0; i < contract.size(); ++i)
        if (!coverage[i])
            return fail("missing " + BindingLocation(contract[i]));

    const std::array<const char*, 3> names{
        program.frameLayoutName, "SceneGITextureLayout", "SceneGIGeometryLayout"};
    RHIPipelineLayoutDesc layout;
    layout.debugName = program.layoutName;
    for (uint32 set = 0; set < dependencies.setLayouts.size(); ++set)
    {
        RHIDescriptorSetLayoutDesc bindings;
        bindings.debugName = names[set];
        for (const auto& row : contract)
            if (row.set == set)
                bindings.AddBinding(row.binding, row.type, RHIShaderStage::AllRayTracing, row.count);
        auto& owner = dependencies.setLayouts[set];
        owner = m_device->CreateDescriptorSetLayout(bindings);
        if (!owner)
            return fail("failed to create set " + std::to_string(set));
        layout.setLayouts.push_back(owner.Get());
    }
    dependencies.layout = m_device->CreatePipelineLayout(layout);
    if (!dependencies.layout || dependencies.layout->GetDescriptorSetLayouts() != layout.setLayouts)
        return fail("failed to create matching three-set pipeline layout");
    auto frameLayout = dependencies.setLayouts[0];
    if (!CreateGITrace(entry, std::move(frameLayout), std::move(dependencies), program.pipelineName, 128))
        return fail("pipeline or matching shader table creation failed");
    return entry.state.pipeline.Get();
}

RHIPipeline* RayTracingPipelines::GetOrCreateDiffuseGIPipeline(DiffuseGIVariant variant)
{
    const bool layered = variant == DiffuseGIVariant::Layered;
    auto& entry = layered ? m_layeredDiffuseGI : m_diffuseGI;
    if (entry.state.pipeline)
        return entry.state.pipeline.Get();
    if (!m_ready || !m_device || !m_shaderProgramLoader || !m_device->GetCapabilities().supportsRaytracingPipeline)
        return nullptr;

    std::array<RHIShaderRef, 4> shaders;
    for (size_t i = 0; i < shaders.size(); ++i)
    {
        RenderShaderLoadDesc desc;
        desc.path = m_shaderDir + (layered ? "/RayTracing/LayeredDiffuseGI.hlsl" : "/RayTracing/RayTracedDiffuseGI.hlsl");
        desc.stage = RVX_GI_STAGES[i];
        desc.entryPoint = RVX_GI_ENTRIES[i];
        desc.backend = m_device->GetBackendType();
        auto loaded = m_shaderProgramLoader->LoadFromFile(m_device, desc);
        if (!loaded.compileResult.success || !loaded.shader)
        {
            SetLastError((layered ? "Required layered diffuse GI shader unavailable: " : "Required diffuse GI shader unavailable: ") +
                         loaded.compileResult.errorMessage);
            return nullptr;
        }
        shaders[i] = std::move(loaded.shader);
    }
    RHIDescriptorSetLayoutDesc bindings;
    const auto visibility = RHIShaderStage::AllRayTracing;
    bindings.AddBinding(0, RHIBindingType::AccelerationStructure, visibility);
    bindings.AddBinding(1, RHIBindingType::StorageTexture, visibility);
    for (uint32 slot : {2u, 3u, 4u})
        bindings.AddBinding(slot, RHIBindingType::SampledTexture, visibility);
    bindings.AddBinding(5, RHIBindingType::Sampler, visibility);
    bindings.AddBinding(6, RHIBindingType::UniformBuffer, visibility);
    for (uint32 slot : {7u, 8u, 9u})
        bindings.AddBinding(slot, RHIBindingType::ShaderResourceBuffer, visibility);
    bindings.AddBinding(10, RHIBindingType::SampledTexture, visibility, 256);
    for (uint32 slot : {266u, 394u, 522u, 650u})
        bindings.AddBinding(slot, RHIBindingType::ShaderResourceBuffer, visibility, 128);
    bindings.AddBinding(778, RHIBindingType::StorageBuffer, visibility);
    for (uint32 slot : {779u, 780u, 781u})
        bindings.AddBinding(slot, RHIBindingType::SampledTexture, visibility);
    if (layered)
        bindings.AddBinding(782, RHIBindingType::StorageTexture, visibility);
    bindings.debugName = layered ? "LayeredDiffuseGISetLayout" : "DiffuseGISetLayout";
    auto setLayout = m_device->CreateDescriptorSetLayout(bindings);
    if (!setLayout)
        return nullptr;
    RHIPipelineLayoutDesc layoutDesc;
    layoutDesc.setLayouts = {setLayout.Get()};
    layoutDesc.debugName = layered ? "LayeredDiffuseGIPipelineLayout" : "DiffuseGIPipelineLayout";
    auto layout = m_device->CreatePipelineLayout(layoutDesc);
    if (!layout)
        return nullptr;
    return CreateGITrace(entry, std::move(setLayout), {std::move(layout), std::move(shaders)},
                         layered ? "LayeredDiffuseGIPipeline" : "DiffuseGIPipeline");
}

RHIPipeline* RayTracingPipelines::CreateGITrace(
    DiffuseGITraceEntry& entry, RHIDescriptorSetLayoutRef setLayout,
    RayTracingPipelineDependencies dependencies, const char* debugName, uint32 payloadSize)
{
    const auto& shaders = dependencies.shaders;
    RHIRayTracingShaderGroupDesc raygen, miss, hit;
    raygen.type = RHIRayTracingShaderGroupType::General;
    raygen.exportName = RVX_GI_ENTRIES[0];
    raygen.generalShader = shaders[0].Get();
    miss.type = RHIRayTracingShaderGroupType::General;
    miss.exportName = RVX_GI_ENTRIES[1];
    miss.generalShader = shaders[1].Get();
    hit.type = RHIRayTracingShaderGroupType::TrianglesHitGroup;
    hit.exportName = "DiffuseGIHitGroup";
    hit.anyHitShader = shaders[2].Get();
    hit.closestHitShader = shaders[3].Get();
    RHIRayTracingPipelineDesc desc;
    desc.pipelineLayout = dependencies.layout.Get();
    desc.shaderGroups = {raygen, miss, hit};
    desc.maxPayloadSize = payloadSize;
    desc.maxAttributeSize = 8;
    desc.maxRecursionDepth = 1;
    desc.debugName = debugName;
    auto pipeline = m_device->CreateRayTracingPipeline(desc);
    if (!pipeline)
        return nullptr;
    RHIShaderTableDesc tableDesc;
    tableDesc.rayTracingPipelineOwner = pipeline;
    tableDesc.rayGenerationRecords.push_back(RHIShaderTableRecord{0});
    tableDesc.missRecords.push_back(RHIShaderTableRecord{1});
    tableDesc.hitGroupRecords.push_back(RHIShaderTableRecord{2});
    auto table = m_device->CreateShaderTable(tableDesc);
    if (!table)
        return nullptr;
    if (dependencies.setLayouts[0] &&
        (table->GetRayTracingPipeline() != pipeline.Get() ||
         table->GetRayGenerationRecordCount() != 1 || table->GetMissRecordCount() != 1 ||
         table->GetHitGroupRecordCount() != 1 || table->GetCallableRecordCount() != 0))
        return nullptr;

    entry.state = {std::move(setLayout), std::move(dependencies), std::move(pipeline)};
    entry.table = std::move(table);
    ReportLookup({RayTracingLookupOutcome::Created});
    return entry.state.pipeline.Get();
}

RHIPipeline* RayTracingPipelines::GetOrCreateDiffuseGICompositePipeline(DiffuseGIVariant variant)
{
    const bool layered = variant == DiffuseGIVariant::Layered;
    auto& entry = layered ? m_layeredDiffuseGIComposite : m_diffuseGIComposite;
    if (entry.pipeline)
        return entry.pipeline.Get();
    if (!m_ready || !m_device || !m_shaderProgramLoader)
        return nullptr;

    RenderShaderLoadDesc load;
    load.path = m_shaderDir + (layered ? "/RayTracing/LayeredDiffuseGIComposite.hlsl" : "/RayTracing/DiffuseGIComposite.hlsl");
    load.entryPoint = "CSMain";
    load.stage = RHIShaderStage::Compute;
    load.backend = m_device->GetBackendType();
    auto shader = m_shaderProgramLoader->LoadFromFile(m_device, load);
    if (!shader.compileResult.success || !shader.shader)
    {
        if (layered)
            SetLastError("Required layered diffuse GI composite shader unavailable: " + shader.compileResult.errorMessage);
        return nullptr;
    }
    RHIDescriptorSetLayoutDesc bindings;
    constexpr auto visibility = RHIShaderStage::Compute;
    for (uint32 slot = 0; slot < 4; ++slot)
        bindings.AddBinding(slot, RHIBindingType::SampledTexture, visibility);
    bindings.AddBinding(4, RHIBindingType::StorageTexture, visibility);
    bindings.AddBinding(5, RHIBindingType::StorageBuffer, visibility);
    bindings.AddBinding(6, RHIBindingType::Sampler, visibility);
    bindings.AddBinding(7, RHIBindingType::UniformBuffer, visibility);
    bindings.AddBinding(8, RHIBindingType::SampledTexture, visibility);
    if (layered)
        bindings.AddBinding(9, RHIBindingType::SampledTexture, visibility);
    return CreateGICompute(entry, bindings, std::move(shader.shader),
                           layered ? "LayeredDiffuseGIComposite" : "DiffuseGIComposite");
}

RHIPipeline* RayTracingPipelines::GetOrCreateSceneGIProbe(SceneGIProbePass pass)
{
    const bool adaptive = pass == SceneGIProbePass::AdaptivePlan8;
    const bool plan = pass != SceneGIProbePass::Gather8;
    auto& entry = adaptive ? m_sceneGIAdaptivePlan8 : (plan ? m_sceneGIProbePlan8 : m_sceneGIProbeGather8);
    const char* name = adaptive ? "SceneGIAdaptivePlan8" : (plan ? "SceneGIProbePlan8" : "SceneGIProbeGather8");
    const auto fail = [this, name](std::string reason) -> RHIPipeline*
    {
        SetLastError(std::string(name) + ": " + reason);
        ReportLookup({RayTracingLookupOutcome::CreationFailed});
        return nullptr;
    };
    if (!m_ready || !m_device || !m_shaderProgramLoader)
        return fail("provider is not ready");
    const auto& caps = m_device->GetCapabilities();
    if (caps.backendType != m_device->GetBackendType() ||
        !(adaptive ? SupportsAdaptiveSceneGI(caps) : SupportsSceneGIProbe8(caps)))
        return fail("scene GI or compute requirements not met");
    if (entry.pipeline)
    {
        ReportLookup({RayTracingLookupOutcome::Hit});
        return entry.pipeline.Get();
    }

    RenderShaderLoadDesc request;
    request.path = m_shaderDir + "/RayTracing/" + name + ".hlsl";
    request.stage = RHIShaderStage::Compute;
    request.entryPoint = "CSMain";
    request.backend = caps.backendType;
    auto loaded = m_shaderProgramLoader->LoadFromFile(m_device, request);
    if (!loaded.compileResult.success || !loaded.shader)
        return fail(request.entryPoint + " unavailable: " + loaded.compileResult.errorMessage);

    // t5 is the material parameter table during planning and the tile plan
    // texture during gathering. Neither program can substitute for the other.
    const std::array<RHIShaderInterfaceBinding, 11> rows{{
        {0, 0, RHIBindingType::SampledTexture},
        {0, 1, RHIBindingType::SampledTexture},
        {0, 2, RHIBindingType::SampledTexture},
        {0, 3, RHIBindingType::SampledTexture},
        {0, 4, RHIBindingType::SampledTexture},
        {0, 5, plan ? RHIBindingType::ShaderResourceBuffer : RHIBindingType::SampledTexture},
        {0, 6, RHIBindingType::UniformBuffer},
        {0, 7, RHIBindingType::StorageTexture},
        {0, 8, RHIBindingType::StorageBuffer},
        {0, 9, RHIBindingType::SampledTexture},
        {0, 10, RHIBindingType::StorageTexture},
    }};
    // Only adaptive planning samples the last guide and produces a new guide.
    const auto contract = SceneGIContract{rows}.first(adaptive ? rows.size() : 9u);
    SceneGICoverage coverage{};
    const auto error = ValidateSceneGIStage(loaded, request, contract, coverage);
    if (!error.empty())
        return fail(request.entryPoint + " " + error);
    RHIDescriptorSetLayoutDesc bindings;
    bindings.debugName = adaptive ? "SceneGIAdaptivePlan8SetLayout" :
        (plan ? "SceneGIProbePlan8SetLayout" : "SceneGIProbeGather8SetLayout");
    for (size_t i = 0; i < contract.size(); ++i)
    {
        const auto& row = contract[i];
        if (!coverage[i])
            return fail("missing " + BindingLocation(row));
        bindings.AddBinding(row.binding, row.type, request.stage, row.count);
    }
    if (!CreateGICompute(entry, bindings, std::move(loaded.shader), name, true))
        return fail("compute layout or pipeline creation failed");
    return entry.pipeline.Get();
}

RHIPipeline* RayTracingPipelines::CreateGICompute(
    DiffuseGIPipelineEntry& entry, const RHIDescriptorSetLayoutDesc& bindings,
    RHIShaderRef shader, const char* debugName, bool sceneProbe)
{
    auto set = m_device->CreateDescriptorSetLayout(bindings);
    if (!set)
        return nullptr;
    RHIPipelineLayoutDesc layoutDesc;
    layoutDesc.setLayouts = {set.Get()};
    auto layout = m_device->CreatePipelineLayout(layoutDesc);
    if (!layout || (sceneProbe && layout->GetDescriptorSetLayouts() != layoutDesc.setLayouts))
        return nullptr;
    RHIComputePipelineDesc desc;
    desc.computeShader = shader.Get();
    desc.pipelineLayout = layout.Get();
    desc.debugName = debugName;
    auto pipeline = m_device->CreateComputePipeline(desc);
    if (!pipeline)
        return nullptr;

    entry = {std::move(set), {std::move(layout), {std::move(shader)}}, std::move(pipeline)};
    if (sceneProbe)
        entry.dependencies.setLayouts[0] = entry.setLayout;
    ReportLookup({RayTracingLookupOutcome::Created});
    return entry.pipeline.Get();
}

bool RayTracingPipelines::GetCoatPipelines(CoatPipelines& out)
{
    out = {};
    if (!m_coatTrace.state.pipeline)
    {
        if (!GetDiffuseGIPipeline())
            return false;

        RenderShaderLoadDesc load;
        load.backend = m_device->GetBackendType();
        load.path = m_shaderDir + "/RayTracing/CoatTrace.hlsl";
        load.stage = RHIShaderStage::RayGeneration;
        load.entryPoint = RVX_GI_ENTRIES[0];
        auto ray = m_shaderProgramLoader->LoadFromFile(m_device, load);
        if (!ray.compileResult.success || !ray.shader)
        {
            SetLastError("Required coat raygen unavailable: " + ray.compileResult.errorMessage);
            return false;
        }
        load.path = m_shaderDir + "/Reflection/CoatFilter.hlsl";
        load.stage = RHIShaderStage::Compute;
        load.entryPoint = "CSMain";
        auto compute = m_shaderProgramLoader->LoadFromFile(m_device, load);
        if (!compute.compileResult.success || !compute.shader)
        {
            SetLastError("Required coat filter unavailable: " + compute.compileResult.errorMessage);
            return false;
        }

        // Keep the complete scene layout and the matching miss and hit programs.
        // The new ray generation program requires a distinct PSO and shader table.
        auto dependencies = m_diffuseGI.state.dependencies;
        dependencies.shaders[0] = std::move(ray.shader);
        DiffuseGITraceEntry trace;
        DiffuseGIPipelineEntry filter;
        if (!CreateGITrace(trace, m_diffuseGI.state.setLayout, std::move(dependencies), "CoatTrace") ||
            !CreateGICompute(filter, CoatFilter::Layout(), std::move(compute.shader), "CoatFilter"))
        {
            SetLastError("Failed to create the coat trace and filter pipelines");
            return false;
        }
        m_coatTrace = std::move(trace);
        m_coatFilter = std::move(filter);
    }
    out = {m_coatTrace.state.pipeline, m_coatTrace.table, m_coatTrace.state.setLayout,
           m_coatTrace.state.dependencies, m_coatFilter.pipeline, m_coatFilter.setLayout,
           m_coatFilter.dependencies};
    return true;
}

RHIPipeline* RayTracingPipelines::GetDiffuseGISpatialPipeline()
{
    if(m_diffuseGISpatialPipeline) return m_diffuseGISpatialPipeline.Get();
    if(!m_ready || !m_device || !m_shaderProgramLoader) return nullptr;
    RenderShaderLoadDesc load;
    load.path=m_shaderDir+"/RayTracing/DiffuseGISpatial.hlsl";
    load.entryPoint="CSMain";load.stage=RHIShaderStage::Compute;load.backend=m_device->GetBackendType();
    auto shader=m_shaderProgramLoader->LoadFromFile(m_device,load);
    if(!shader.compileResult.success || !shader.shader) return nullptr;
    RHIDescriptorSetLayoutDesc bindings;
    for(uint32 i=0;i<3;++i) bindings.AddBinding(i,RHIBindingType::SampledTexture,RHIShaderStage::Compute);
    bindings.AddBinding(3,RHIBindingType::StorageTexture,RHIShaderStage::Compute);
    bindings.AddBinding(4,RHIBindingType::UniformBuffer,RHIShaderStage::Compute);
    bindings.AddBinding(5,RHIBindingType::SampledTexture,RHIShaderStage::Compute);
    auto set=m_device->CreateDescriptorSetLayout(bindings);
    if(!set) return nullptr;
    RHIPipelineLayoutDesc layoutDesc;layoutDesc.setLayouts={set.Get()};
    auto layout=m_device->CreatePipelineLayout(layoutDesc);
    if(!layout) return nullptr;
    RHIComputePipelineDesc desc;
    desc.computeShader=shader.shader.Get();desc.pipelineLayout=layout.Get();desc.debugName="DiffuseGISpatial";
    auto pipeline=m_device->CreateComputePipeline(desc);
    if(!pipeline) return nullptr;
    m_diffuseGISpatialShader=std::move(shader.shader);
    m_diffuseGISpatialPipeline=std::move(pipeline);
    m_diffuseGISpatialSetLayout=std::move(set);m_diffuseGISpatialLayout=std::move(layout);
    ReportLookup({RayTracingLookupOutcome::Created});
    return m_diffuseGISpatialPipeline.Get();
}

RHIPipeline* RayTracingPipelines::GetRayTracedReflectionCompositePipeline(RHIFormat outputFormat)
{
    const RHIFormat resolvedFormat =
        outputFormat == RHIFormat::Unknown ? m_postProcessIntermediateFormat : outputFormat;
    if (resolvedFormat == m_postProcessIntermediateFormat)
    {
        if (!m_rayTracedReflectionCompositePipeline)
        {
            m_rayTracedReflectionCompositePipeline =
                GetOrCreateRayTracedReflectionCompositePipeline(resolvedFormat);
        }
        return m_rayTracedReflectionCompositePipeline.Get();
    }

    return GetOrCreateRayTracedReflectionCompositePipeline(resolvedFormat).Get();
}

RHIPipeline* RayTracingPipelines::GetRayTracedReflectionDenoisePipeline(RHIFormat outputFormat)
{
    const RHIFormat resolvedFormat =
        outputFormat == RHIFormat::Unknown ? m_postProcessIntermediateFormat : outputFormat;
    if (resolvedFormat == m_postProcessIntermediateFormat)
    {
        if (!m_rayTracedReflectionDenoisePipeline)
        {
            m_rayTracedReflectionDenoisePipeline =
                GetOrCreateRayTracedReflectionDenoisePipeline(resolvedFormat);
        }
        return m_rayTracedReflectionDenoisePipeline.Get();
    }

    return GetOrCreateRayTracedReflectionDenoisePipeline(resolvedFormat).Get();
}

RHIGraphicsPipelineDesc RayTracingPipelines::BuildRayTracedReflectionCompositePipelineDesc(RHIFormat outputFormat) const
{
    RHIGraphicsPipelineDesc pipelineDesc;

    pipelineDesc.vertexShader = m_rayTracedReflectionCompositeVertexShader.Get();
    pipelineDesc.pixelShader = m_rayTracedReflectionCompositePixelShader.Get();
    pipelineDesc.pipelineLayout = m_compositeLayout.Get();
    pipelineDesc.debugName = "RayTracedReflectionCompositePipeline";

    pipelineDesc.rasterizerState = RHIRasterizerState::Default();
    pipelineDesc.rasterizerState.cullMode = RHICullMode::None;

    pipelineDesc.depthStencilState = RHIDepthStencilState::Disabled();
    pipelineDesc.blendState = RHIBlendState::Default();
    pipelineDesc.blendState.renderTargets[0].blendEnable = true;
    pipelineDesc.blendState.renderTargets[0].srcColorBlend = RHIBlendFactor::SrcAlpha;
    pipelineDesc.blendState.renderTargets[0].dstColorBlend = RHIBlendFactor::InvSrcAlpha;
    pipelineDesc.blendState.renderTargets[0].srcAlphaBlend = RHIBlendFactor::Zero;
    pipelineDesc.blendState.renderTargets[0].dstAlphaBlend = RHIBlendFactor::One;
    pipelineDesc.numRenderTargets = 1;
    pipelineDesc.renderTargetFormats[0] = outputFormat;
    pipelineDesc.depthStencilFormat = RHIFormat::Unknown;
    pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;

    return pipelineDesc;
}

RHIPipelineRef RayTracingPipelines::GetOrCreateRayTracedReflectionCompositePipeline(RHIFormat outputFormat)
{
    RHIGraphicsPipelineDesc pipelineDesc = BuildRayTracedReflectionCompositePipelineDesc(outputFormat);
    if (!pipelineDesc.vertexShader)
    {
        SetLastError("Cannot create RayTracedReflectionComposite pipeline without vertex shader");
        return {};
    }
    if (!pipelineDesc.pixelShader)
    {
        SetLastError("Cannot create RayTracedReflectionComposite pipeline without pixel shader");
        return {};
    }
    if (!pipelineDesc.pipelineLayout)
    {
        SetLastError("Cannot create RayTracedReflectionComposite pipeline without pipeline layout");
        return {};
    }
    if (pipelineDesc.numRenderTargets != 1 || pipelineDesc.renderTargetFormats[0] == RHIFormat::Unknown)
    {
        SetLastError("Cannot create RayTracedReflectionComposite pipeline with invalid render target format");
        return {};
    }

    const GraphicsPipelineShaderIdentity programs{
        ComputeShaderProgramHash(m_rayTracedReflectionCompositeVsCompileResult.get()),
        ComputeShaderProgramHash(m_rayTracedReflectionCompositePsCompileResult.get())};
    const uint64 stateHash = ComputeGraphicsPipelineStateHash(
        pipelineDesc, m_device->GetBackendType(), MaterialPipelineVariant::Transparent,
        RVX_PIPELINE_PURPOSE_DEFAULT, programs);

    const RHIPipelineRef* const cached = m_pipelineStateStore->Find(stateHash);
    if (cached != nullptr)
    {
        ReportLookup({RayTracingLookupOutcome::Hit, stateHash});
        return (*cached);
    }

    RHIPipelineRef pipeline = m_device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        ReportLookup({RayTracingLookupOutcome::CreationFailed, stateHash});
        SetLastError("Backend failed to create RayTracedReflectionComposite pipeline");
        return {};
    }

    ReportLookup({RayTracingLookupOutcome::Created, stateHash});
    m_pipelineStateStore->Store(stateHash, pipeline);
    return pipeline;
}

RHIGraphicsPipelineDesc RayTracingPipelines::BuildRayTracedReflectionDenoisePipelineDesc(RHIFormat outputFormat) const
{
    RHIGraphicsPipelineDesc pipelineDesc;

    pipelineDesc.vertexShader = m_rayTracedReflectionDenoiseVertexShader.Get();
    pipelineDesc.pixelShader = m_rayTracedReflectionDenoisePixelShader.Get();
    pipelineDesc.pipelineLayout = m_rayTracedReflectionDenoisePipelineLayout.Get();
    pipelineDesc.debugName = "RayTracedReflectionDenoisePipeline";

    pipelineDesc.rasterizerState = RHIRasterizerState::Default();
    pipelineDesc.rasterizerState.cullMode = RHICullMode::None;

    pipelineDesc.depthStencilState = RHIDepthStencilState::Disabled();
    pipelineDesc.blendState = RHIBlendState::Default();
    pipelineDesc.numRenderTargets = 1;
    pipelineDesc.renderTargetFormats[0] = outputFormat;
    pipelineDesc.depthStencilFormat = RHIFormat::Unknown;
    pipelineDesc.primitiveTopology = RHIPrimitiveTopology::TriangleList;

    return pipelineDesc;
}

RHIPipelineRef RayTracingPipelines::GetOrCreateRayTracedReflectionDenoisePipeline(RHIFormat outputFormat)
{
    RHIGraphicsPipelineDesc pipelineDesc = BuildRayTracedReflectionDenoisePipelineDesc(outputFormat);
    if (!pipelineDesc.vertexShader)
    {
        SetLastError("Cannot create RayTracedReflectionDenoise pipeline without vertex shader");
        return {};
    }
    if (!pipelineDesc.pixelShader)
    {
        SetLastError("Cannot create RayTracedReflectionDenoise pipeline without pixel shader");
        return {};
    }
    if (!pipelineDesc.pipelineLayout)
    {
        SetLastError("Cannot create RayTracedReflectionDenoise pipeline without pipeline layout");
        return {};
    }
    if (pipelineDesc.numRenderTargets != 1 || pipelineDesc.renderTargetFormats[0] == RHIFormat::Unknown)
    {
        SetLastError("Cannot create RayTracedReflectionDenoise pipeline with invalid render target format");
        return {};
    }

    const GraphicsPipelineShaderIdentity programs{
        ComputeShaderProgramHash(m_rayTracedReflectionDenoiseVsCompileResult.get()),
        ComputeShaderProgramHash(m_rayTracedReflectionDenoisePsCompileResult.get())};
    const uint64 stateHash = ComputeGraphicsPipelineStateHash(
        pipelineDesc, m_device->GetBackendType(), MaterialPipelineVariant::Transparent,
        RVX_PIPELINE_PURPOSE_DEFAULT, programs);

    const RHIPipelineRef* const cached = m_pipelineStateStore->Find(stateHash);
    if (cached != nullptr)
    {
        ReportLookup({RayTracingLookupOutcome::Hit, stateHash});
        return (*cached);
    }

    RHIPipelineRef pipeline = m_device->CreateGraphicsPipeline(pipelineDesc);
    if (!pipeline)
    {
        ReportLookup({RayTracingLookupOutcome::CreationFailed, stateHash});
        SetLastError("Backend failed to create RayTracedReflectionDenoise pipeline");
        return {};
    }

    ReportLookup({RayTracingLookupOutcome::Created, stateHash});
    m_pipelineStateStore->Store(stateHash, pipeline);
    return pipeline;
}

RayTracingPipelineDependencies RayTracingPipelines::GetDependencies(
    RayTracingPipelineKind kind) const
{
    switch (kind)
    {
    case RayTracingPipelineKind::Shadow:
        return {m_rayTracedShadowPipelineLayout,
                {m_rayTracedShadowRayGenShader, m_rayTracedShadowMissShader,
                 m_rayTracedShadowClosestHitShader, m_rayTracedShadowAnyHitShader}};
    case RayTracingPipelineKind::Reflection:
        return {m_rayTracedReflectionPipelineLayout,
                {m_rayTracedReflectionRayGenShader, m_rayTracedReflectionMissShader,
                 m_rayTracedReflectionClosestHitShader, m_rayTracedReflectionAnyHitShader}};
    case RayTracingPipelineKind::ReflectionComposite:
        return {m_compositeLayout,
                {m_rayTracedReflectionCompositeVertexShader, m_rayTracedReflectionCompositePixelShader}};
    case RayTracingPipelineKind::ReflectionDenoise:
        return {m_rayTracedReflectionDenoisePipelineLayout,
                {m_rayTracedReflectionDenoiseVertexShader, m_rayTracedReflectionDenoisePixelShader}};
    case RayTracingPipelineKind::DiffuseGI:
        return m_diffuseGI.state.dependencies;
    case RayTracingPipelineKind::SceneDiffuseGI:
        return m_sceneDiffuseGI.state.dependencies;
    case RayTracingPipelineKind::ScreenDiffuseGI:
        return m_screenDiffuseGI.state.dependencies;
    case RayTracingPipelineKind::GatherDiffuseGI:
        return m_gatherDiffuseGI.state.dependencies;
    case RayTracingPipelineKind::SurfaceDiffuseGI:
        return m_surfaceDiffuseGI.state.dependencies;
    case RayTracingPipelineKind::RadianceDiffuseGI:
        return m_radianceDiffuseGI.state.dependencies;
    case RayTracingPipelineKind::AdaptiveDiffuseGI:
        return m_adaptiveDiffuseGI.state.dependencies;
    case RayTracingPipelineKind::SceneGIAdaptivePlan8:
        return m_sceneGIAdaptivePlan8.dependencies;
    case RayTracingPipelineKind::SceneGIProbePlan8:
        return m_sceneGIProbePlan8.dependencies;
    case RayTracingPipelineKind::SceneGIProbeGather8:
        return m_sceneGIProbeGather8.dependencies;
    case RayTracingPipelineKind::DiffuseGISpatial:
        return {m_diffuseGISpatialLayout, {m_diffuseGISpatialShader}};
    case RayTracingPipelineKind::DiffuseGIComposite:
        return m_diffuseGIComposite.dependencies;
    case RayTracingPipelineKind::LayeredDiffuseGI:
        return m_layeredDiffuseGI.state.dependencies;
    case RayTracingPipelineKind::LayeredDiffuseGIComposite:
        return m_layeredDiffuseGIComposite.dependencies;
    }
    return {};
}

    template<typename Submission>
    [[nodiscard]] bool RetainDependencies(
        Submission& submission, const RayTracingPipelineDependencies& dependencies)
    {
        if (!dependencies.layout || !dependencies.shaders[0] ||
            !submission.RetainSubmissionResource(Ref<RefCounted>(dependencies.layout)))
        {
            return false;
        }
        for (const RHIShaderRef& shader : dependencies.shaders)
        {
            if (shader && !submission.RetainSubmissionResource(Ref<RefCounted>(shader)))
            {
                return false;
            }
        }
        for (const auto& set : dependencies.setLayouts)
        {
            if (set && !submission.RetainSubmissionResource(Ref<RefCounted>(set)))
                return false;
        }
        return true;
    }
} // namespace

bool RayTracingPipelineDependencies::RetainForSubmission(RenderGraphBuilder& builder) const
{
    return RetainDependencies(builder, *this);
}

bool RayTracingPipelineDependencies::RetainForSubmission(RenderGraphPassContext& context) const
{
    return RetainDependencies(context, *this);
}

std::unique_ptr<IRayTracingPipelines> CreateRayTracingPipelines()
{
    return std::make_unique<RayTracingPipelines>();
}
} // namespace RVX
