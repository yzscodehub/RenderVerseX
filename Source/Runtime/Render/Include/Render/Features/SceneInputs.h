#pragma once

/**
 * @file SceneInputs.h
 * @brief The finished opaque scene, as most features of modules read it in their pixel shaders.
 */

#include "Render/Features/RenderGraphBlackboard.h"

namespace RVX
{
    class PipelineCache;
    struct ViewData;

    class SceneInputs final
    {
    public:
        /** @brief Everything is there, with a neutral texture where a frame has no such thing. */
        struct Views
        {
            /** Color pyramid of the opaque objects, shifted by PreTranslucencyOutputs' rasterToColorUV. */
            RHITextureView* color = nullptr;
            /** Full size, the values of the depth buffer. */
            RHITextureView* depth = nullptr;
            /** Scattered light and, in alpha, how much passes through. */
            RHITextureView* volumetricLighting = nullptr;
            RHITextureView* environment = nullptr;
            RHIBuffer* exposure = nullptr;

            [[nodiscard]] bool AreComplete() const
            {
                return color != nullptr && depth != nullptr && volumetricLighting != nullptr &&
                    environment != nullptr && exposure != nullptr;
            }
        };

        /** @brief Declare the reads while the pass is set up. */
        void Declare(RenderGraphBuilder& builder, const PreTranslucencyOutputs& scene,
                     const SceneDepthSnapshot& depthSnapshot, const ViewData& view);
        /** @brief Get the textures while the pass runs. */
        [[nodiscard]] Views Resolve(RenderGraphPassContext& context, const PipelineCache& pipelineCache) const;

        /** @brief Brightness of the environment map, 0 if the scene has none. */
        [[nodiscard]] static float32 GetEnvironmentIntensity(const ViewData& view);

    private:
        RGTextureViewHandle m_color;
        RGTextureViewHandle m_depth;
        RGTextureViewHandle m_volumetricLighting;
        RGTextureViewHandle m_environment;
        RGBufferHandle m_exposure;
    };
} // namespace RVX
