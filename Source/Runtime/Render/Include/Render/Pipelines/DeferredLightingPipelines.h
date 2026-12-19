#pragma once

#include "RHI/RHI.h"

#include <functional>
#include <memory>
#include <string>

namespace RVX
{
    class RenderGraphPassContext;
    class RenderShaderProgramLoader;
    class ILightingEffectPipelines;

    enum class DeferredLightingVariant : uint8
    {
        Base = 0,
        DiffuseSurface,
    };

    struct DeferredLightingPipelineBinding
    {
        RHIPipelineRef pipeline;
        RHIPipelineLayoutRef layout;
        RHIDescriptorSetLayoutRef setLayout;
        RHIShaderRef shader;

        [[nodiscard]] bool IsComplete() const noexcept
        {
            return pipeline && layout && setLayout && shader;
        }

        [[nodiscard]] bool RetainForSubmission(RenderGraphPassContext& context) const;
    };

    struct DeferredLightingPipelineFeedback
    {
        uint32 createdPipelineCount = 0;
        std::string error;
    };

    class IDeferredLightingPipelineProvider
    {
    public:
        virtual ~IDeferredLightingPipelineProvider() = default;
        [[nodiscard]] virtual bool IsBaseReady() const noexcept = 0;
        [[nodiscard]] virtual DeferredLightingPipelineBinding Get(
            DeferredLightingVariant variant) const = 0;
        [[nodiscard]] virtual DeferredLightingPipelineBinding Acquire(
            DeferredLightingVariant variant) = 0;
    };

    /** Owns the eager base shader and both lazily created compute pipelines. */
    class IDeferredLightingPipelines : public IDeferredLightingPipelineProvider
    {
    public:
        [[nodiscard]] virtual ILightingEffectPipelines& GetEffects() noexcept = 0;

        // Device and loader are borrowed until Reset. The renderer publishes
        // readiness only after all required startup resources are available.
        virtual void Configure(IRHIDevice& device, RenderShaderProgramLoader& loader,
            std::string shaderPath,
            std::function<void(const DeferredLightingPipelineFeedback&)> feedback) = 0;
        [[nodiscard]] virtual bool LoadBaseProgram(std::string& error) = 0;
        virtual void SetReady() noexcept = 0;
        virtual void Reset() noexcept = 0;
    };

    inline constexpr uint32 RVX_DEFERRED_LIGHTING_EXPOSURE_STATE_BINDING = 21u;
    inline constexpr uint32 RVX_DEFERRED_LIGHTING_AMBIENT_OCCLUSION_BINDING = 22u;
    inline constexpr uint32 RVX_DEFERRED_LIGHTING_LOCAL_SHADOW_ATLAS_BINDING = 23u;
    inline constexpr uint32 RVX_DEFERRED_LIGHTING_BASE_INDIRECT_SPECULAR_BINDING = 24u;
    inline constexpr uint32 RVX_DEFERRED_LIGHTING_SPECULAR_RESPONSE_BINDING = 25u;
    inline constexpr uint32 RVX_DEFERRED_LIGHTING_REFLECTION_GUIDE_BINDING = 26u;
    inline constexpr uint32 RVX_DEFERRED_LIGHTING_LOCAL_IRRADIANCE_BINDING = 29u;

    [[nodiscard]] std::unique_ptr<IDeferredLightingPipelines> CreateDeferredLightingPipelines();
} // namespace RVX
