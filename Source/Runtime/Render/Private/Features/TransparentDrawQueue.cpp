#include "Features/TransparentDrawQueue.h"

#include <algorithm>
#include <utility>

namespace RVX
{
namespace
{
    [[nodiscard]] RGTextureViewHandle CreateTargetView(RenderGraphBuilder& builder, RGTextureHandle texture,
                                                       RHIFormat format)
    {
        return builder.ReadWrite(builder.CreateTextureView(texture,
                                                           {.format = format,
                                                            .dimension = RHITextureDimension::Texture2D,
                                                            .type = RHITextureViewType::RenderTarget}),
                                 MakeRGAccessDesc(RHIResourceState::RenderTarget, RHIShaderStage::Pixel));
    }
} // namespace

TransparentDrawQueue::TransparentDrawQueue(std::vector<TransparentDraw> draws, RGTextureHandle reactiveMask,
                                           RenderOutputExtent extent)
    : m_draws(std::move(draws)), m_reactiveMask(reactiveMask), m_extent(extent)
{
    std::ranges::stable_sort(m_draws, std::ranges::greater{}, &TransparentDraw::viewDepth);
}

void TransparentDrawQueue::Setup(RenderGraphBuilder& builder, RGTextureViewHandle color, RGTextureViewHandle depth,
                                 RGTextureHandle meshReactiveMask, RGTextureViewHandle meshReactiveMaskView)
{
    m_colorView = color;
    m_depthView = depth;
    m_reactiveMaskView = meshReactiveMask.index == m_reactiveMask.index
        ? meshReactiveMaskView
        : CreateTargetView(builder, m_reactiveMask, RHIFormat::R8_UNORM);
    for (const TransparentDraw& draw : m_draws)
    {
        draw.setup(builder);
    }
    m_wasSetUp = true;
}

size_t TransparentDrawQueue::FindEnd(const RenderDrawItem& mesh) const
{
    // A mesh with a priority is drawn after everything without one, or before it.
    if (mesh.translucencySortPriority != 0)
    {
        return mesh.translucencySortPriority > 0 ? m_draws.size() : m_next;
    }
    size_t end = m_next;
    while (end < m_draws.size() && m_draws[end].viewDepth > mesh.viewSpaceDepth)
    {
        ++end;
    }
    return end;
}

bool TransparentDrawQueue::HasDrawBehind(const RenderDrawItem& mesh) const { return FindEnd(mesh) > m_next; }

void TransparentDrawQueue::DrawBehind(const RenderDrawItem& mesh, RenderGraphPassContext& context)
{
    Draw(FindEnd(mesh), context);
}

void TransparentDrawQueue::DrawRest(RenderGraphPassContext& context) { Draw(m_draws.size(), context); }

void TransparentDrawQueue::Draw(size_t end, RenderGraphPassContext& context)
{
    if (end <= m_next)
    {
        return;
    }
    RHITextureView* const color = context.GetTextureView(m_colorView);
    RHITextureView* const reactiveMask = context.GetTextureView(m_reactiveMaskView);
    RHITextureView* const depth = context.GetTextureView(m_depthView);
    if (color == nullptr || reactiveMask == nullptr || depth == nullptr)
    {
        context.MarkExecutionFailed("The transparent draws of the features have no targets");
        return;
    }
    RHIRenderPassDesc pass;
    pass.AddColorAttachment(color, RHILoadOp::Load, RHIStoreOp::Store);
    pass.AddColorAttachment(reactiveMask, RHILoadOp::Load, RHIStoreOp::Store);
    pass.SetDepthStencil(depth, RHILoadOp::Load, RHIStoreOp::Store, 1.0f, 0);
    pass.depthStencilAttachment.readOnly = true;
    pass.SetRenderArea(0, 0, m_extent.width, m_extent.height);

    RHICommandContext& commands = context.Commands();
    commands.BeginRenderPass(pass);
    commands.SetViewport(
        {0.0f, 0.0f, static_cast<float32>(m_extent.width), static_cast<float32>(m_extent.height), 0.0f, 1.0f});
    commands.SetScissor({0, 0, m_extent.width, m_extent.height});
    for (; m_next < end; ++m_next)
    {
        m_draws[m_next].draw(context);
    }
    commands.EndRenderPass();
}

bool AddTransparentDrawPass(RenderFeatureGraphBuilder& builder, const std::shared_ptr<TransparentDrawQueue>& queue,
                            RGTextureHandle color, RGTextureHandle depth)
{
    struct PassData
    {
    };
    return builder.AddPass<PassData>(
        "TransparentFeatures", RenderGraphPassType::Graphics,
        [queue, color, depth](RenderGraphBuilder& graph, PassData&)
        {
            RHITextureViewDesc depthDesc{.format = RHIFormat::D32_FLOAT,
                                         .dimension = RHITextureDimension::Texture2D,
                                         .type = RHITextureViewType::DepthStencil};
            depthDesc.subresourceRange.aspect = RHITextureAspect::Depth;
            const RGTextureViewHandle depthView =
                graph.Read(graph.CreateTextureView(depth, depthDesc),
                           MakeRGAccessDesc(RHIResourceState::DepthRead, RHIShaderStage::Pixel));
            queue->Setup(graph, CreateTargetView(graph, color, RHIFormat::RGBA16_FLOAT), depthView, {}, {});
        },
        [queue](const PassData&, RenderGraphPassContext& context) { queue->DrawRest(context); });
}
} // namespace RVX
