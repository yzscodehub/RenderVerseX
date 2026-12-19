#pragma once

#include "Core/Math/AABB.h"
#include "RenderContracts/FeatureChannelContracts.h"

#include <cmath>
#include <vector>

namespace RVX
{
    inline constexpr size_t RVX_MAX_RIVER_RENDER_POINTS = 4096;

    namespace NatureRenderDetail
    {
        [[nodiscard]] inline bool IsFinite(const Vec3& value) noexcept
        {
            return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
        }
    }

    struct LandscapeRenderSnapshotPayload
    {
        uint64 componentId = 0;
        uint32 seed = 1;
        AABB worldBounds;

        [[nodiscard]] bool IsStructurallyValid() const noexcept
        {
            return seed != 0 && worldBounds.IsValid() &&
                   NatureRenderDetail::IsFinite(worldBounds.GetMin()) &&
                   NatureRenderDetail::IsFinite(worldBounds.GetMax());
        }
    };

    struct LandscapeRenderSnapshotItem final
        : RenderFeatureChannelEnvelope<LandscapeRenderFeatureChannelDescriptor,
                                       LandscapeRenderSnapshotPayload>
    {
    };

    struct VegetationRenderSnapshotPayload
    {
        uint64 componentId = 0;
        uint32 seed = 1;
        float density = 1.0f;
        Vec3 wind{0.0f};

        [[nodiscard]] bool IsStructurallyValid() const noexcept
        {
            return seed != 0 && std::isfinite(density) && density >= 0.0f &&
                   NatureRenderDetail::IsFinite(wind);
        }
    };

    struct VegetationRenderSnapshotItem final
        : RenderFeatureChannelEnvelope<VegetationRenderFeatureChannelDescriptor,
                                       VegetationRenderSnapshotPayload>
    {
    };

    struct RiverRenderPoint
    {
        Vec3 position{0.0f};
        float halfWidth = 1.0f;

        friend bool operator==(const RiverRenderPoint&, const RiverRenderPoint&) = default;
    };

    struct RiverRenderSnapshotPayload
    {
        uint64 componentId = 0;
        std::vector<RiverRenderPoint> centerline;
        float speed = 1.0f;
        Vec3 tint{0.04f, 0.11f, 0.08f};
        bool cinematic = false;

        [[nodiscard]] bool IsStructurallyValid() const noexcept
        {
            if (centerline.size() < 2 || centerline.size() > RVX_MAX_RIVER_RENDER_POINTS ||
                !std::isfinite(speed) || speed < 0.0f ||
                !NatureRenderDetail::IsFinite(tint) || tint.x < 0.0f ||
                tint.y < 0.0f || tint.z < 0.0f)
            {
                return false;
            }

            for (size_t index = 0; index < centerline.size(); ++index)
            {
                const RiverRenderPoint& point = centerline[index];
                if (!NatureRenderDetail::IsFinite(point.position) ||
                    !std::isfinite(point.halfWidth) || point.halfWidth <= 0.0f)
                {
                    return false;
                }
                if (index > 0)
                {
                    const Vec3 delta = point.position - centerline[index - 1].position;
                    if (delta.x == 0.0f && delta.z == 0.0f)
                    {
                        return false;
                    }
                }
            }
            return true;
        }
    };

    struct RiverRenderSnapshotItem final
        : RenderFeatureChannelEnvelope<RiverRenderFeatureChannelDescriptor,
                                       RiverRenderSnapshotPayload>
    {
    };
} // namespace RVX
