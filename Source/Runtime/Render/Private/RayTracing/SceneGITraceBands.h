#pragma once

#include "RayTracing/SceneGILights.h"

#include <array>

namespace RVX::SceneGITraceBands
{
    inline constexpr uint32 RVX_COUNT = 8u;
    inline constexpr uint32 RVX_TAG = 0x564B4200u;
    inline constexpr std::array<const char*, RVX_COUNT> RVX_NAMES{
        "RayTracedDiffuseGI", "RayTracedDiffuseGIBand1", "RayTracedDiffuseGIBand2",
        "RayTracedDiffuseGIBand3", "RayTracedDiffuseGIBand4", "RayTracedDiffuseGIBand5",
        "RayTracedDiffuseGIBand6", "RayTracedDiffuseGIBand7"};

    // Use the high-work region of the original admission rule. The probe
    // variants already have their own dispatch geometry and counter tail.
    [[nodiscard]] inline constexpr bool Required(RHIBackendType backend, uint32 width, uint32 height,
                                                uint32 spp, bool lit, uint32 flags) noexcept
    {
        const uint32 combined = SceneGILights::SegmentLimit(width, height, spp, lit);
        return backend == RHIBackendType::Vulkan && lit && !flags && height >= RVX_COUNT &&
               combined >= 32u && combined < 64u;
    }

    [[nodiscard]] inline constexpr uint32 FirstRow(uint32 height, uint32 index) noexcept
    {
        return static_cast<uint32>(uint64{height} * index / RVX_COUNT);
    }

    [[nodiscard]] inline constexpr uint32 Rows(uint32 height, uint32 index) noexcept
    {
        return index < RVX_COUNT && height >= RVX_COUNT
            ? FirstRow(height, index + 1u) - FirstRow(height, index) : 0u;
    }

    // Words 27..31 are unused only in the full-density layout. A missing,
    // duplicated, incorrectly sized or unrecognized dispatch fails the frame.
    [[nodiscard]] inline constexpr bool Complete(uint32 width, uint32 height, uint32 mask,
                                                uint32 rows, uint32 pixels, uint32 calls,
                                                uint32 errors) noexcept
    {
        return width && height >= RVX_COUNT && mask == (1u << RVX_COUNT) - 1u &&
               rows == height && pixels == uint64{width} * height && calls == RVX_COUNT && !errors;
    }
}
