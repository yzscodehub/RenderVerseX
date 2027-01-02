#pragma once

/** @file MarkerRenderFeature.h @brief The passes of the marker module. */

#include "Render/Features/IRenderFeature.h"
#include "RenderContracts/RenderFeatureFactory.h"

namespace RVX::Test
{
    /** @brief Draws a box for every marker, in front of the opaque objects. */
    [[nodiscard]] std::unique_ptr<IRenderFeature> CreateMarkerRenderFeature(const RenderFeatureServices& services);
} // namespace RVX::Test
