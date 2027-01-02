#pragma once

/**
 * @file TranslucencyRoute.h
 * @brief How a transparent mesh is drawn.
 */

#include "Render/Renderer/RenderDrawPacket.h"

namespace RVX
{
    enum class TranslucencyRoute : uint8
    {
        /** Back to front, in one order with glass and with the draws of modules. */
        SortedRefraction = 0,
        /** In the same order, although it would not matter: light is only added. */
        DirectAdditive,
        /** No pass can draw this material. */
        Unsupported,
    };

    [[nodiscard]] constexpr TranslucencyRoute ResolveTranslucencyRoute(const PipelineKey& pipeline) noexcept
    {
        if (!pipeline.materialPolicyValid ||
            pipeline.surfacePathEligibility != SurfacePathEligibility::ForwardTranslucency)
        {
            return TranslucencyRoute::Unsupported;
        }
        const bool blended = pipeline.blendMode == MaterialBlendMode::AlphaBlend ||
            pipeline.blendMode == MaterialBlendMode::Premultiplied;
        switch (pipeline.shadingModel)
        {
        case MaterialShadingModel::StandardLit:
        case MaterialShadingModel::ThinTransmission:
            return blended ? TranslucencyRoute::SortedRefraction : TranslucencyRoute::Unsupported;
        case MaterialShadingModel::Unlit:
            return blended                                          ? TranslucencyRoute::SortedRefraction
                : pipeline.blendMode == MaterialBlendMode::Additive ? TranslucencyRoute::DirectAdditive
                                                                    : TranslucencyRoute::Unsupported;
        default:
            return TranslucencyRoute::Unsupported;
        }
    }
} // namespace RVX
