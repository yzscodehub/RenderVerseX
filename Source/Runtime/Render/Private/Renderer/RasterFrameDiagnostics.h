#pragma once

#include "Render/Renderer/SceneRendererTypes.h"

#include <array>

namespace RVX
{
    class GPUCulling;
    struct RenderPassRecordIdentity;
    struct RenderPassRecordResults;

    /** Borrowed only for the projection. The returned diagnostics own no graph state. */
    struct RasterFrameInput
    {
        const RenderPassRecordIdentity& identity;
        const RenderInstancingDiagnostics& instancing;
        const RenderPassRecordResults* results = nullptr;
        const GPUCulling* depthCulling = nullptr;
        const GPUCulling* opaqueCulling = nullptr;
        RGTextureHandle velocityTarget{};
        bool rendered = false;
        bool submissionQualified = false;
        bool deferredDirectInstancing = false;
    };

    struct RasterFrameProjection
    {
        SceneGPUDrivenCullingStats culling{};
        RenderInstancingDiagnostics instancing{};
        uint32 vegetationVelocityDraws = 0;
    };

    class RasterFrameDiagnostics final
    {
    public:
        /** The supplied value preserves the current GPU policy and qualification observations. */
        [[nodiscard]] static RasterFrameProjection Project(
            const RasterFrameInput& input, SceneGPUDrivenCullingStats culling);

        /** Sample depth, opaque and shadow once each at the accepted presentation.
         * Both opaque surface routes use the same persistent instance stream. */
        [[nodiscard]] static DirectRasterMutationSnapshot CombineOwners(
            const std::array<DirectRasterMutationSnapshot, 3>& owners) noexcept;
    };
} // namespace RVX
