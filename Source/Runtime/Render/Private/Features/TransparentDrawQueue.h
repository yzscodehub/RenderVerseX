#pragma once

#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Features/RenderGraphBlackboard.h"
#include "Render/Features/TransparentDraw.h"
#include "Render/Renderer/RenderDrawItem.h"

#include <memory>
#include <vector>

namespace RVX
{
    /** @brief The transparent draws of the features in one frame, merged with the sorted meshes. */
    class TransparentDrawQueue final
    {
    public:
        TransparentDrawQueue(std::vector<TransparentDraw> draws, RGTextureHandle reactiveMask,
                             RenderOutputExtent extent);

        /** @brief Call it in the pass that draws the meshes, with the views of that pass. */
        void Setup(RenderGraphBuilder& builder, RGTextureViewHandle color, RGTextureViewHandle depth,
                   RGTextureHandle meshReactiveMask, RGTextureViewHandle meshReactiveMaskView);
        [[nodiscard]] bool WasSetUp() const { return m_wasSetUp; }

        /** @brief Something is still to be drawn that lies behind this mesh. */
        [[nodiscard]] bool HasDrawBehind(const RenderDrawItem& mesh) const;
        /** @brief Opens its own render pass, because the meshes may write to another reactive mask. */
        void DrawBehind(const RenderDrawItem& mesh, RenderGraphPassContext& context);
        void DrawRest(RenderGraphPassContext& context);

    private:
        void Draw(size_t end, RenderGraphPassContext& context);
        [[nodiscard]] size_t FindEnd(const RenderDrawItem& mesh) const;

        // From far to near.
        std::vector<TransparentDraw> m_draws;
        size_t m_next = 0;
        RGTextureHandle m_reactiveMask;
        RenderOutputExtent m_extent;
        RGTextureViewHandle m_colorView;
        RGTextureViewHandle m_reactiveMaskView;
        RGTextureViewHandle m_depthView;
        bool m_wasSetUp = false;
    };

    /** @brief Draw the queue on its own, in a frame without transparent meshes. */
    [[nodiscard]] bool AddTransparentDrawPass(RenderFeatureGraphBuilder& builder,
                                              const std::shared_ptr<TransparentDrawQueue>& queue, RGTextureHandle color,
                                              RGTextureHandle depth);
} // namespace RVX
