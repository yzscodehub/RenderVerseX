#pragma once

/**
 * @file WaterRenderFeature.h
 * @brief The render thread's part of the water.
 */

#include "Render/Features/IRenderFeature.h"
#include "Render/Features/RenderFeatureServices.h"
#include "Water/WaterSurface.h"

#include <memory>

namespace RVX::Water
{
    /** @brief What the renderer gets for a WaterSurface. */
    struct WaterRenderItem
    {
        Vec3 position{0.0f};
        WaterSurface surface;
    };

    [[nodiscard]] std::unique_ptr<IRenderFeature> CreateWaterRenderFeature(const RenderFeatureServices& services);
} // namespace RVX::Water
