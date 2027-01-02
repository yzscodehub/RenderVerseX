#pragma once

#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Renderer/RenderScene.h"

namespace RVX::SceneGIReplay
{
    // Choose the exact color request in both the producers of the visible
    // surfaces and the GI consumer. A benchmark or a pixel probe is never one.
    [[nodiscard]] inline uint64 ColorRequest(const RenderPassRecordContext& context,
                                             uint32 width, uint32 height) noexcept
    {
        if (!context.HasValidSceneGISampling() ||
            !context.renderScene || !width || !height || !context.identity.frameSequence ||
            context.renderScene->GetAcceptedHeader().sequence != context.identity.frameSequence)
            return 0;
        const auto& request = context.renderScene->GetCaptureRequest();
        return request.kind == RenderFrameCaptureKind::Color && !request.pixelProbeEnabled &&
               request.width == width && request.height == height ? request.requestId : 0;
    }

    [[nodiscard]] inline uint64 CaptureRequest(const RenderPassRecordContext& context,
                                               uint32 width, uint32 height) noexcept
    {
        return context.sceneGISampling.auditMasks ? ColorRequest(context, width, height) : 0;
    }

    [[nodiscard]] inline uint64 GatherRequest(const RenderPassRecordContext& context,
                                              uint32 width, uint32 height) noexcept
    {
        return context.sceneGISampling.gatherProbes &&
               context.sceneGISampling.adaptiveMode == RenderSceneGIAdaptiveMode::Disabled &&
               context.sceneGISampling.CacheMode() == RenderSceneGICacheMode::Disabled
                   ? ColorRequest(context, width, height) : 0;
    }

    inline constexpr uint64 RVX_ADAPTIVE_HEADER_BYTES = 320u;
    inline constexpr uint64 RVX_ADAPTIVE_TILE_BYTES = 32u;

    [[nodiscard]] inline constexpr uint64 AdaptiveBytes(uint32 w, uint32 h, bool observing) noexcept
    {
        return RVX_ADAPTIVE_HEADER_BYTES + (observing ?
            ((uint64{w} + 7u) / 8u) * ((uint64{h} + 7u) / 8u) * RVX_ADAPTIVE_TILE_BYTES : 0u);
    }

    [[nodiscard]] inline uint64 SurfaceRequest(const RenderPassRecordContext& context,
                                               uint32 width, uint32 height) noexcept
    {
        return context.sceneGISampling.CacheMode() != RenderSceneGICacheMode::Disabled
                   ? ColorRequest(context, width, height) : 0;
    }

    [[nodiscard]] inline bool CaptureSurfaces(const RenderPassRecordContext& context,
                                              RenderOutputExtent extent) noexcept
    {
        return !context.sceneGISampling.compareOpacity &&
               CaptureRequest(context, extent.width, extent.height) != 0;
    }
}
