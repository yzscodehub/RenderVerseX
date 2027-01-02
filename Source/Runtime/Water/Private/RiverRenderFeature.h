#pragma once

/**
 * @file RiverRenderFeature.h
 * @brief The render thread's part of the rivers.
 */

#include "Render/Features/IRenderFeature.h"
#include "Render/Features/RenderFeatureServices.h"
#include "Water/River.h"

#include <memory>
#include <vector>

namespace RVX::Water
{
    /** @brief One bank of one cross section, in world space. River.hlsl explains the values. */
    struct RiverVertex
    {
        Vec4 positionAndBank{0.0f};
        Vec4 flowGradeDistance{0.0f};
        Vec4 acrossTravelEnergy{0.0f};
    };

    /** @brief What the renderer gets for a River. */
    struct RiverRenderItem
    {
        /** A strip of triangles, null if the river cannot be drawn. */
        std::shared_ptr<const std::vector<RiverVertex>> ribbon;
        float32 speed = 1.0f;
        Vec3 color{0.0f};
    };

    /** @brief The surface between the banks. @p transform moves it and turns it around y. */
    [[nodiscard]] std::vector<RiverVertex> BuildRiverRibbon(const River& river, const Mat4& transform);

    [[nodiscard]] std::unique_ptr<IRenderFeature> CreateRiverRenderFeature(const RenderFeatureServices& services);
} // namespace RVX::Water
