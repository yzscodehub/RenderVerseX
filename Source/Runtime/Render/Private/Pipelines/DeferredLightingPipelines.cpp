#include "Render/Pipelines/DeferredLightingPipelines.h"

#include "Render/Graph/RenderGraph.h"
#include "Render/Pipelines/LightingEffectPipelines.h"
#include "Render/Pipelines/RenderShaderProgramLoader.h"

#include <utility>

namespace RVX
{
namespace
{
    class DeferredLightingPipelines final : public IDeferredLightingPipelines
    {
    public:
        ILightingEffectPipelines& GetEffects() noexcept override
        {
            return *m_effects;
        }

        void Configure(IRHIDevice& device, RenderShaderProgramLoader& loader,
            std::string shaderPath,
            std::function<void(const DeferredLightingPipelineFeedback&)> feedback) override
        {
            Reset();
            m_device = &device;
            m_loader = &loader;
            m_shaderPath = std::move(shaderPath);
            m_feedback = std::move(feedback);
        }

        bool LoadBaseProgram(std::string& error) override
        {
            if (m_loader == nullptr)
            {
                error = "Deferred-lighting program loader is unavailable";
                return false;
            }
            const RenderShaderLoadResult loaded = LoadProgram(DeferredLightingVariant::Base);
            if (!loaded.compileResult.success)
            {
                error = "Failed to compile deferred-lighting compute shader: " +
                    loaded.compileResult.errorMessage;
                return false;
            }
            if (!loaded.shader)
            {
                error = "Failed to create deferred-lighting compute shader";
                return false;
            }
            m_base.shader = loaded.shader;
            return true;
        }

        void SetReady() noexcept override
        {
            m_ready = true;
            m_effects->SetReady();
        }

        void Reset() noexcept override
        {
            m_effects->Reset();
            m_base = {};
            m_diffuse = {};
            m_ready = false;
            m_device = nullptr;
            m_loader = nullptr;
            m_shaderPath.clear();
            m_feedback = {};
        }

        bool IsBaseReady() const noexcept override
        {
            return m_ready && m_base.IsComplete();
        }

        DeferredLightingPipelineBinding Get(DeferredLightingVariant variant) const override
        {
            return variant == DeferredLightingVariant::Base ? m_base : m_diffuse;
        }

        DeferredLightingPipelineBinding Acquire(DeferredLightingVariant variant) override
        {
            if (!EnsureBase())
            {
                return {};
            }
            if (variant == DeferredLightingVariant::Base)
            {
                return m_base;
            }
            if (m_diffuse.IsComplete())
            {
                return m_diffuse;
            }

            RenderShaderLoadResult loaded = LoadProgram(DeferredLightingVariant::DiffuseSurface);
            if (!loaded.compileResult.success || !loaded.shader)
            {
                ReportError("Required diffuse surface shader unavailable: " +
                    loaded.compileResult.errorMessage);
                return {};
            }

            RHIDescriptorSetLayoutDesc bindings;
            AddBindings(bindings, DeferredLightingVariant::DiffuseSurface);
            bindings.debugName = "DeferredDiffuseSurfaceSetLayout";
            DeferredLightingPipelineBinding binding;
            binding.shader = std::move(loaded.shader);
            binding.setLayout = m_device->CreateDescriptorSetLayout(bindings);
            if (!binding.setLayout)
            {
                return {};
            }

            RHIPipelineLayoutDesc layoutDesc;
            layoutDesc.setLayouts = {binding.setLayout.Get()};
            layoutDesc.debugName = "DeferredDiffuseSurfacePipelineLayout";
            binding.layout = m_device->CreatePipelineLayout(layoutDesc);
            if (!binding.layout)
            {
                return {};
            }

            RHIComputePipelineDesc desc;
            desc.computeShader = binding.shader.Get();
            desc.pipelineLayout = binding.layout.Get();
            desc.debugName = "DeferredDiffuseSurfacePipeline";
            binding.pipeline = m_device->CreateComputePipeline(desc);
            if (!binding.pipeline)
            {
                return {};
            }
            m_diffuse = std::move(binding);
            ReportCreation();
            return m_diffuse;
        }

    private:
        RenderShaderLoadResult LoadProgram(DeferredLightingVariant variant)
        {
            RenderShaderLoadDesc desc;
            desc.path = m_shaderPath;
            desc.entryPoint = "CSMain";
            desc.stage = RHIShaderStage::Compute;
            desc.backend = m_device->GetBackendType();
            if (variant == DeferredLightingVariant::Base)
            {
                desc.enableDebugInfo = true;
            }
            else
            {
                desc.defines.push_back({"RVX_DIFFUSE_GI_SURFACE_EXPORTS", "1"});
            }
            return m_loader->LoadFromFile(m_device, desc);
        }

        bool EnsureBase()
        {
            if (IsBaseReady())
            {
                return true;
            }
            if (!m_ready || m_device == nullptr ||
                (m_device->GetBackendType() != RHIBackendType::DX12 &&
                 m_device->GetBackendType() != RHIBackendType::Vulkan &&
                 m_device->GetBackendType() != RHIBackendType::Metal))
            {
                ReportError("Deferred lighting is only implemented for DX12, Vulkan, and Metal");
                return false;
            }
            if (!m_device->GetCapabilities().supportsComputePipeline)
            {
                ReportError("Deferred lighting requires an RHI compute pipeline");
                return false;
            }
            if (!m_base.shader)
            {
                ReportError("Deferred-lighting compute shader is unavailable");
                return false;
            }
            if (!CreateBaseLayout())
            {
                return false;
            }

            RHIComputePipelineDesc desc;
            desc.computeShader = m_base.shader.Get();
            desc.pipelineLayout = m_base.layout.Get();
            desc.debugName = "DeferredLightingComputePipeline";
            m_base.pipeline = m_device->CreateComputePipeline(desc);
            if (!m_base.pipeline)
            {
                ReportError("Backend failed to create deferred-lighting compute pipeline");
                return false;
            }
            ReportCreation();
            return true;
        }

        static void AddBindings(RHIDescriptorSetLayoutDesc& setLayoutDesc,
                                DeferredLightingVariant variant)
        {
            setLayoutDesc.AddBinding(0, RHIBindingType::UniformBuffer,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(1, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(2, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(3, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(4, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(5, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(6, RHIBindingType::StorageTexture,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(7, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Compute);
            // GFX08 deferred lighting consumes the same explicit LightingFramePlan
            // resources as Forward+.  Its ABI is intentionally independent from the
            // mutable set-0 raster descriptor so an in-flight graph recording cannot
            // observe a later frame's bindings.
            setLayoutDesc.AddBinding(8, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(9, RHIBindingType::Sampler,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(10, RHIBindingType::UniformBuffer,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(11, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(12, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(13, RHIBindingType::UniformBuffer,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(14, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(15, RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(16, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(17, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(18, RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(19, RHIBindingType::Sampler,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(20, RHIBindingType::UniformBuffer,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(RVX_DEFERRED_LIGHTING_EXPOSURE_STATE_BINDING,
                                     RHIBindingType::ShaderResourceBuffer,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(RVX_DEFERRED_LIGHTING_AMBIENT_OCCLUSION_BINDING,
                                     RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(RVX_DEFERRED_LIGHTING_LOCAL_SHADOW_ATLAS_BINDING,
                                     RHIBindingType::SampledTexture,
                                     RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(
                RVX_DEFERRED_LIGHTING_BASE_INDIRECT_SPECULAR_BINDING,
                RHIBindingType::StorageTexture,
                RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(
                RVX_DEFERRED_LIGHTING_SPECULAR_RESPONSE_BINDING,
                RHIBindingType::StorageTexture,
                RHIShaderStage::Compute);
            setLayoutDesc.AddBinding(
                RVX_DEFERRED_LIGHTING_REFLECTION_GUIDE_BINDING,
                RHIBindingType::StorageTexture,
                RHIShaderStage::Compute);
            if (variant == DeferredLightingVariant::DiffuseSurface)
            {
                setLayoutDesc.AddBinding(27, RHIBindingType::StorageTexture, RHIShaderStage::Compute);
                setLayoutDesc.AddBinding(28, RHIBindingType::StorageTexture, RHIShaderStage::Compute);
            }
            setLayoutDesc.AddBinding(
                RVX_DEFERRED_LIGHTING_LOCAL_IRRADIANCE_BINDING,
                RHIBindingType::SampledTexture,
                RHIShaderStage::Compute);
        }

        bool CreateBaseLayout()
        {
            if (m_base.setLayout && m_base.layout)
            {
                return true;
            }

            RHIDescriptorSetLayoutDesc setLayoutDesc;
            setLayoutDesc.debugName = "DeferredLightingSetLayout";
            AddBindings(setLayoutDesc, DeferredLightingVariant::Base);

            RHIDescriptorSetLayoutRef setLayout = m_device->CreateDescriptorSetLayout(setLayoutDesc);
            if (!setLayout)
            {
                ReportError("Failed to create deferred-lighting descriptor set layout");
                return false;
            }

            RHIPipelineLayoutDesc layoutDesc;
            layoutDesc.debugName = "DeferredLightingPipelineLayout";
            layoutDesc.setLayouts.push_back(setLayout.Get());
            RHIPipelineLayoutRef layout = m_device->CreatePipelineLayout(layoutDesc);
            if (!layout)
            {
                ReportError("Failed to create deferred-lighting pipeline layout");
                return false;
            }
            m_base.setLayout = std::move(setLayout);
            m_base.layout = std::move(layout);
            return true;
        }

        void ReportCreation() const
        {
            if (m_feedback)
            {
                m_feedback({1, {}});
            }
        }

        void ReportError(std::string error) const
        {
            if (m_feedback)
            {
                m_feedback({0, std::move(error)});
            }
        }

        IRHIDevice* m_device = nullptr;
        RenderShaderProgramLoader* m_loader = nullptr;
        std::string m_shaderPath;
        std::function<void(const DeferredLightingPipelineFeedback&)> m_feedback;
        std::unique_ptr<ILightingEffectPipelines> m_effects = CreateLightingEffectPipelines();
        DeferredLightingPipelineBinding m_base;
        DeferredLightingPipelineBinding m_diffuse;
        bool m_ready = false;
    };
} // namespace

bool DeferredLightingPipelineBinding::RetainForSubmission(RenderGraphPassContext& context) const
{
    return context.RetainSubmissionResource(Ref<RefCounted>(pipeline)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(layout)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(setLayout)) &&
        context.RetainSubmissionResource(Ref<RefCounted>(shader));
}

std::unique_ptr<IDeferredLightingPipelines> CreateDeferredLightingPipelines()
{
    return std::make_unique<DeferredLightingPipelines>();
}
} // namespace RVX
