#include "Render/Pipelines/RayTracingPipelines.h"

#include "Core/Log.h"
#include "Core/MathTypes.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Pipelines/GraphicsPipelineStateHash.h"
#include "Render/Pipelines/PipelineStateStore.h"
#include "Render/Pipelines/RenderShaderProgramLoader.h"
#include "Render/RayTracing/RayTracingResourceBindings.h"

#include <array>
#include <utility>

namespace RVX
{
namespace
{
    namespace RTShadowBindings = RayTracingResourceBindings::Shadow;
    namespace RTReflectionBindings = RayTracingResourceBindings::Reflection;
    constexpr uint32 RVX_PIPELINE_PURPOSE_DEFAULT = 0x50445354u;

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
        RHIPipeline* GetDiffuseGIPipeline() override;
        RHIPipeline* GetDiffuseGICompositePipeline() override;
        RHIPipeline* GetDiffuseGISpatialPipeline() override;
        RHIDescriptorSetLayout* GetDiffuseGISpatialSetLayout() const override { return m_diffuseGISpatialSetLayout.Get(); }
        RHIDescriptorSetLayout* GetDiffuseGICompositeSetLayout() const override { return m_diffuseGICompositeSetLayout.Get(); }
        RHIShaderTable* GetDiffuseGIShaderTable() const override { return m_diffuseGIShaderTable.Get(); }
        RHIDescriptorSetLayout* GetDiffuseGISetLayout() const override { return m_diffuseGISetLayout.Get(); }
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
        std::array<RHIShaderRef, 4> m_diffuseGIShaders;
        RHIPipelineRef m_diffuseGIPipeline;
        RHIShaderTableRef m_diffuseGIShaderTable;
        RHIDescriptorSetLayoutRef m_diffuseGISetLayout;
        RHIPipelineLayoutRef m_diffuseGIPipelineLayout;
        RHIShaderRef m_diffuseGICompositeShader;
        RHIPipelineRef m_diffuseGICompositePipeline;
        RHIDescriptorSetLayoutRef m_diffuseGICompositeSetLayout;
        RHIPipelineLayoutRef m_diffuseGICompositeLayout;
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
    m_diffuseGIShaderTable.Reset();
    m_rayTracedShadowShaderTable.Reset();
    m_rayTracedReflectionShaderTable.Reset();
    m_diffuseGIPipeline.Reset();
    m_diffuseGICompositePipeline.Reset();
    m_diffuseGISpatialPipeline.Reset();
    m_rayTracedReflectionCompositePipeline.Reset();
    m_rayTracedReflectionDenoisePipeline.Reset();
    m_rayTracedShadowPipeline.Reset();
    m_rayTracedReflectionPipeline.Reset();
    m_diffuseGISetLayout.Reset();
    m_diffuseGIPipelineLayout.Reset();
    m_diffuseGICompositeSetLayout.Reset();
    m_diffuseGICompositeLayout.Reset();
    m_diffuseGISpatialSetLayout.Reset();
    m_diffuseGISpatialLayout.Reset();
    m_rayTracedReflectionDenoiseSetLayout.Reset();
    m_rayTracedReflectionDenoisePipelineLayout.Reset();
    m_rayTracedShadowSetLayout.Reset();
    m_rayTracedShadowPipelineLayout.Reset();
    m_rayTracedReflectionSetLayout.Reset();
    m_rayTracedReflectionPipelineLayout.Reset();
    for (auto& shader : m_diffuseGIShaders)
    {
        shader.Reset();
    }
    m_diffuseGICompositeShader.Reset();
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

RHIPipeline* RayTracingPipelines::GetDiffuseGIPipeline()
{
    if (m_diffuseGIPipeline) return m_diffuseGIPipeline.Get();
    if (!m_ready || !m_device || !m_shaderProgramLoader ||
        !m_device->GetCapabilities().supportsRaytracingPipeline) return nullptr;
    const std::array<RHIShaderStage, 4> stages{RHIShaderStage::RayGeneration,
        RHIShaderStage::Miss, RHIShaderStage::AnyHit, RHIShaderStage::ClosestHit};
    const std::array<const char*, 4> names{"DiffuseGIRayGen", "DiffuseGIMiss",
        "DiffuseGIAnyHit", "DiffuseGIClosestHit"};
    std::array<RHIShaderRef, 4> shaders;
    for (size_t i=0; i<shaders.size(); ++i)
    {
        RenderShaderLoadDesc desc;
        desc.path = m_shaderDir + "/RayTracing/RayTracedDiffuseGI.hlsl";
        desc.stage = stages[i]; desc.entryPoint = names[i];
        desc.backend = m_device->GetBackendType();
        auto loaded = m_shaderProgramLoader->LoadFromFile(m_device, desc);
        if (!loaded.compileResult.success || !loaded.shader)
        {
            SetLastError("Required diffuse GI shader unavailable: " + loaded.compileResult.errorMessage);
            return nullptr;
        }
        shaders[i] = std::move(loaded.shader);
    }
    RHIDescriptorSetLayoutDesc bindings;
    const auto visibility = RHIShaderStage::AllRayTracing;
    bindings.AddBinding(0, RHIBindingType::AccelerationStructure, visibility);
    bindings.AddBinding(1, RHIBindingType::StorageTexture, visibility);
    for (uint32 slot : {2u,3u,4u}) bindings.AddBinding(slot,RHIBindingType::SampledTexture,visibility);
    bindings.AddBinding(5,RHIBindingType::Sampler,visibility);
    bindings.AddBinding(6,RHIBindingType::UniformBuffer,visibility);
    for (uint32 slot : {7u,8u,9u}) bindings.AddBinding(slot,RHIBindingType::ShaderResourceBuffer,visibility);
    bindings.AddBinding(10,RHIBindingType::SampledTexture,visibility,256);
    for (uint32 slot : {266u,394u,522u,650u}) bindings.AddBinding(slot,RHIBindingType::ShaderResourceBuffer,visibility,128);
    bindings.AddBinding(778,RHIBindingType::StorageBuffer,visibility);
    bindings.AddBinding(779,RHIBindingType::SampledTexture,visibility);
    bindings.AddBinding(780,RHIBindingType::SampledTexture,visibility);
    bindings.AddBinding(781,RHIBindingType::SampledTexture,visibility);
    bindings.debugName="DiffuseGISetLayout";
    auto setLayout=m_device->CreateDescriptorSetLayout(bindings);
    if (!setLayout) return nullptr;
    RHIPipelineLayoutDesc layoutDesc;
    layoutDesc.setLayouts={setLayout.Get()}; layoutDesc.debugName="DiffuseGIPipelineLayout";
    auto layout=m_device->CreatePipelineLayout(layoutDesc);
    if (!layout) return nullptr;
    RHIRayTracingShaderGroupDesc raygen,miss,hit;
    raygen.type=RHIRayTracingShaderGroupType::General;
    raygen.exportName=names[0]; raygen.generalShader=shaders[0].Get();
    miss.type=RHIRayTracingShaderGroupType::General;
    miss.exportName=names[1]; miss.generalShader=shaders[1].Get();
    hit.type=RHIRayTracingShaderGroupType::TrianglesHitGroup;
    hit.exportName="DiffuseGIHitGroup";
    hit.anyHitShader=shaders[2].Get(); hit.closestHitShader=shaders[3].Get();
    RHIRayTracingPipelineDesc desc;
    desc.pipelineLayout=layout.Get(); desc.shaderGroups={raygen,miss,hit};
    desc.maxPayloadSize=80; desc.maxAttributeSize=8; desc.maxRecursionDepth=1;
    desc.debugName="DiffuseGIPipeline";
    auto pipeline=m_device->CreateRayTracingPipeline(desc);
    if (!pipeline) return nullptr;
    RHIShaderTableDesc tableDesc;
    tableDesc.rayTracingPipelineOwner=pipeline;
    tableDesc.rayGenerationRecords.push_back(RHIShaderTableRecord{0});
    tableDesc.missRecords.push_back(RHIShaderTableRecord{1});
    tableDesc.hitGroupRecords.push_back(RHIShaderTableRecord{2});
    auto table=m_device->CreateShaderTable(tableDesc);
    if (!table) return nullptr;
    m_diffuseGIShaders=std::move(shaders);
    m_diffuseGISetLayout=std::move(setLayout);
    m_diffuseGIPipelineLayout=std::move(layout);
    m_diffuseGIPipeline=std::move(pipeline);
    m_diffuseGIShaderTable=std::move(table);
    ReportLookup({RayTracingLookupOutcome::Created});
    return m_diffuseGIPipeline.Get();
}

RHIPipeline* RayTracingPipelines::GetDiffuseGICompositePipeline()
{
    if (m_diffuseGICompositePipeline) return m_diffuseGICompositePipeline.Get();
    if (!m_ready || !m_device || !m_shaderProgramLoader) return nullptr;
    RenderShaderLoadDesc load;
    load.path=m_shaderDir+"/RayTracing/DiffuseGIComposite.hlsl";
    load.entryPoint="CSMain"; load.stage=RHIShaderStage::Compute;
    load.backend=m_device->GetBackendType();
    auto shader=m_shaderProgramLoader->LoadFromFile(m_device,load);
    if (!shader.compileResult.success || !shader.shader) return nullptr;
    RHIDescriptorSetLayoutDesc bindings;
    for(uint32 i=0;i<4;++i) bindings.AddBinding(i,RHIBindingType::SampledTexture,RHIShaderStage::Compute);
    bindings.AddBinding(4,RHIBindingType::StorageTexture,RHIShaderStage::Compute);
    bindings.AddBinding(5,RHIBindingType::StorageBuffer,RHIShaderStage::Compute);
    bindings.AddBinding(6,RHIBindingType::Sampler,RHIShaderStage::Compute);
    bindings.AddBinding(7,RHIBindingType::UniformBuffer,RHIShaderStage::Compute);
    bindings.AddBinding(8,RHIBindingType::SampledTexture,RHIShaderStage::Compute);
    auto set=m_device->CreateDescriptorSetLayout(bindings);
    if(!set) return nullptr;
    RHIPipelineLayoutDesc layoutDesc; layoutDesc.setLayouts={set.Get()};
    auto layout=m_device->CreatePipelineLayout(layoutDesc);
    if(!layout) return nullptr;
    RHIComputePipelineDesc desc;
    desc.computeShader=shader.shader.Get(); desc.pipelineLayout=layout.Get(); desc.debugName="DiffuseGIComposite";
    auto pipeline=m_device->CreateComputePipeline(desc);
    if(!pipeline) return nullptr;
    m_diffuseGICompositeShader=std::move(shader.shader);
    m_diffuseGICompositeSetLayout=std::move(set);
    m_diffuseGICompositeLayout=std::move(layout);
    m_diffuseGICompositePipeline=std::move(pipeline);
    ReportLookup({RayTracingLookupOutcome::Created});
    return m_diffuseGICompositePipeline.Get();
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
        return {m_diffuseGIPipelineLayout, m_diffuseGIShaders};
    case RayTracingPipelineKind::DiffuseGISpatial:
        return {m_diffuseGISpatialLayout, {m_diffuseGISpatialShader}};
    case RayTracingPipelineKind::DiffuseGIComposite:
        return {m_diffuseGICompositeLayout, {m_diffuseGICompositeShader}};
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
