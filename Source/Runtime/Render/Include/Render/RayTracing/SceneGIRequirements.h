#pragma once

#include "RHI/RHICapabilities.h"

namespace RVX
{
    // This limit applies only to the explicit scene-light transport program.
    // The legacy GI, reflection and shadow shader families keep their own ABI.
    inline constexpr uint32 RVX_SCENE_GI_TABLE_CAPACITY = 640u;
    inline constexpr RHIDescriptorArrayRequirements RVX_SCENE_GI_TABLES{
        .sampledTextures = RVX_SCENE_GI_TABLE_CAPACITY + 6u,
        .readOnlyBuffers = 4u * RVX_SCENE_GI_TABLE_CAPACITY + 6u,
        .readWriteBuffers = 1u,
        .storageTextures = 1u,
        .uniformBuffers = 2u,
        .samplers = 1u,
        .accelerationStructures = 1u,
        .sets = 3u,
    };

    [[nodiscard]] inline bool SupportsSceneGI(const RHICapabilities& capabilities) noexcept
    {
        return capabilities.supportsRaytracingPipeline &&
               capabilities.SupportsNonUniformResourceArrays(RVX_SCENE_GI_TABLES);
    }

    // The gather trace keeps the base scene tables. Its plan and resolve
    // dispatches also require compute, each with a separate single set.
    [[nodiscard]] inline bool SupportsSceneGIProbe8(const RHICapabilities& capabilities) noexcept
    {
        return SupportsSceneGI(capabilities) && capabilities.supportsComputePipeline;
    }

    // Plan and trace use separate layouts. Only the planner needs the extra
    // guide SRV and UAV, so those descriptors do not enlarge the trace tables.
    inline constexpr RHIDescriptorArrayRequirements RVX_ADAPTIVE_SCENE_GI_PLAN{
        .sampledTextures = 6u,
        .readOnlyBuffers = 1u,
        .readWriteBuffers = 1u,
        .storageTextures = 2u,
        .uniformBuffers = 1u,
        .sets = 1u,
    };

    [[nodiscard]] inline bool SupportsAdaptiveSceneGI(const RHICapabilities& capabilities) noexcept
    {
        return SupportsSceneGIProbe8(capabilities) &&
               capabilities.SupportsNonUniformResourceArrays(RVX_ADAPTIVE_SCENE_GI_PLAN);
    }

    // The surface experiment reuses both probe dispatches. Only the trace
    // adds the previous table SRV and current table UAV to its frame set.
    inline constexpr RHIDescriptorArrayRequirements RVX_SURFACE_SCENE_GI_TABLES = []
    {
        auto requirements = RVX_SCENE_GI_TABLES;
        requirements.readOnlyBuffers += 1u;
        requirements.readWriteBuffers += 1u;
        return requirements;
    }();

    [[nodiscard]] inline bool SupportsSurfaceSceneGI(const RHICapabilities& capabilities) noexcept
    {
        return capabilities.supportsComputePipeline && capabilities.supportsRaytracingPipeline &&
               capabilities.SupportsNonUniformResourceArrays(RVX_SURFACE_SCENE_GI_TABLES);
    }

    // Both compact cache programs add one SRV and one UAV. Their physical
    // table sizes and shader entry points are validated independently.
    [[nodiscard]] inline bool SupportsRadianceSceneGI(const RHICapabilities& capabilities) noexcept
    {
        return SupportsSurfaceSceneGI(capabilities);
    }

    // Only the screen first-hit program reads three more G-buffer textures
    // and the stable material slot lookup buffer in its frame set.
    inline constexpr RHIDescriptorArrayRequirements RVX_SCREEN_SCENE_GI_TABLES = []
    {
        auto requirements = RVX_SCENE_GI_TABLES;
        requirements.sampledTextures += 3u;
        requirements.readOnlyBuffers += 1u;
        return requirements;
    }();

    [[nodiscard]] inline bool SupportsScreenSceneGI(const RHICapabilities& capabilities) noexcept
    {
        return capabilities.supportsRaytracingPipeline &&
               capabilities.SupportsNonUniformResourceArrays(RVX_SCREEN_SCENE_GI_TABLES);
    }
} // namespace RVX
