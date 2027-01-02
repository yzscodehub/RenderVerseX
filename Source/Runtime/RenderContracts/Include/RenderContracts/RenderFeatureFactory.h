#pragma once

/**
 * @file RenderFeatureFactory.h
 * @brief Hands a render feature to the renderer without knowing what it is.
 */

#include <functional>
#include <memory>

namespace RVX
{
    class IRenderFeature;
    /** In Render/Features/RenderFeatureServices.h, which only the feature itself needs. */
    struct RenderFeatureServices;

    /** @brief Runs on the render thread when the renderer starts. */
    using RenderFeatureFactory = std::function<std::unique_ptr<IRenderFeature>(const RenderFeatureServices& services)>;
} // namespace RVX
