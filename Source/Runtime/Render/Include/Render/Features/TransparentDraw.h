#pragma once

/**
 * @file TransparentDraw.h
 * @brief Something a feature draws among the transparent objects.
 */

#include "Core/Types.h"

#include <functional>

namespace RVX
{
    class RenderGraphBuilder;
    class RenderGraphPassContext;

    /**
     * @brief One entry for the list of transparent objects, which is drawn from far to near.
     *
     * Give it to RenderGraphBlackboard::SubmitTransparentDraw. It is placed as a whole: an
     * object that stands inside of it is either completely behind or completely in front.
     */
    struct TransparentDraw
    {
        /** Distance of the center from the camera, along the direction in which the camera looks. */
        float32 viewDepth = 0.0f;
        /** Runs when the pass is recorded. Declare here what the draw reads. */
        std::function<void(RenderGraphBuilder& builder)> setup;
        /**
         * Runs inside a render pass that covers the whole view. The targets are the scene color
         * (RGBA16_FLOAT) and the reactive mask (R8_UNORM), with the scene depth (D32_FLOAT) to test only.
         */
        std::function<void(RenderGraphPassContext& context)> draw;
    };
} // namespace RVX
