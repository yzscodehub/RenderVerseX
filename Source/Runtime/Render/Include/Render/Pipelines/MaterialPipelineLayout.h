#pragma once

#include "RHI/RHI.h"

#include <string>
#include <vector>

namespace RVX
{
    struct ShaderProgramMetadata;

    /** Owns the reflected DefaultLit descriptor ABI and its shared pipeline layout. */
    class MaterialPipelineLayout final
    {
    public:
        static constexpr uint32 DefaultLitExposureStateBinding = 14u;
        static constexpr uint32 DefaultLitAmbientOcclusionBinding = 15u;
        static constexpr uint32 DefaultLitOpaqueSceneColorPyramidBinding = 16u;
        static constexpr uint32 DefaultLitLocalShadowAtlasBinding = 17u;
        static constexpr uint32 DefaultLitFroxelVolumetricLightingBinding = 18u;
        static constexpr uint32 DefaultLitTransmissionDepthPyramidBinding = 19u;

        [[nodiscard]] bool Initialize(
            IRHIDevice& device, const ShaderProgramMetadata* vertex,
            const ShaderProgramMetadata* pixel, std::string& error);
        void Reset() noexcept;

        [[nodiscard]] const RHIPipelineLayoutRef& GetLayout() const noexcept
        {
            return m_pipelineLayout;
        }

        [[nodiscard]] const std::vector<RHIDescriptorSetLayoutRef>& GetSetLayouts() const noexcept
        {
            return m_setLayouts;
        }

    private:
        [[nodiscard]] static bool BuildReflectedDefaultLitLayouts(
            RHIBackendType backend, const ShaderProgramMetadata* vertex,
            const ShaderProgramMetadata* pixel,
            std::vector<RHIDescriptorSetLayoutDesc>& outLayouts, std::string& error);
        [[nodiscard]] static bool ValidateDefaultLitLayouts(
            RHIBackendType backend,
            const std::vector<RHIDescriptorSetLayoutDesc>& layouts,
            std::string& error);

        std::vector<RHIDescriptorSetLayoutRef> m_setLayouts;
        RHIPipelineLayoutRef m_pipelineLayout;
    };
} // namespace RVX
