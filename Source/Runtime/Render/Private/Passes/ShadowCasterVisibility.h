#pragma once

#include "Core/Math/AABB.h"
#include "Core/Types.h"
#include "Render/Renderer/ViewData.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace RVX::ShadowCasterVisibility
{
    // Cover the rounding of both shader dot products, including cancellation
    // at large world coordinates. The margin is relative to the sum of the
    // absolute terms, independent of the sign of the resulting coordinate.
    inline constexpr float32 RVX_ROUNDING_MARGIN =
        32.0f * std::numeric_limits<float32>::epsilon();

    [[nodiscard]] inline bool IsFinite(const Vec3& v) noexcept
    {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }

    [[nodiscard]] inline bool IsFinite(const Vec4& v) noexcept
    {
        return IsFinite(Vec3(v)) && std::isfinite(v.w);
    }

    [[nodiscard]] inline bool HasBounds(const AABB& box) noexcept
    {
        return box.IsValid() && IsFinite(box.GetMin()) && IsFinite(box.GetMax()) &&
               box.GetMin() != box.GetMax();
    }

    /** An invalid box means a conservative extent could not be established. */
    [[nodiscard]] inline AABB BuildBounds(const AABB& worldBounds,
                                          const AABB& meshBounds,
                                          const Mat4& world,
                                          const ViewData& view) noexcept
    {
        if (!HasBounds(worldBounds) || !HasBounds(meshBounds) ||
            !IsFinite(world[0]) || !IsFinite(world[1]) ||
            !IsFinite(world[2]) || !IsFinite(world[3]) ||
            world[0].w != 0.0f || world[1].w != 0.0f ||
            world[2].w != 0.0f || world[3].w != 1.0f ||
            !IsFinite(view.currentVegetationWind) || !IsFinite(view.previousVegetationWind))
            return {};

        // Transform all eight local corners for mirrored and sheared instances.
        AABB bounds = meshBounds.Transformed(world);
        if (!HasBounds(bounds))
            return {};
        bounds.Expand(worldBounds);
        const Vec3 magnitude = glm::max(glm::abs(meshBounds.GetMin()), glm::abs(meshBounds.GetMax()));
        const Vec3 scale = glm::abs(Vec3(world[0])) * magnitude.x +
                           glm::abs(Vec3(world[1])) * magnitude.y +
                           glm::abs(Vec3(world[2])) * magnitude.z + glm::abs(Vec3(world[3]));
        Vec3 margin = glm::max(Vec3(1.0f), scale) * RVX_ROUNDING_MARGIN;
        if (view.HasVegetationWind())
        {
            // NatureWind.hlsli adds world-space horizontal displacement after
            // the affine transform. Its sine and saturated weight are bounded.
            margin.x += std::max(RVX_NATURE_MAX_WIND_OFFSET_METERS, std::abs(view.currentVegetationWind.x));
            margin.z += std::max(RVX_NATURE_MAX_WIND_OFFSET_METERS, std::abs(view.currentVegetationWind.y));
        }
        const AABB padded(bounds.GetMin() - margin, bounds.GetMax() + margin);
        return HasBounds(padded) ? padded : AABB{};
    }

    inline void IncludeMember(AABB& group, const AABB& member) noexcept
    {
        // An unbounded member makes the whole draw ineligible for rejection.
        if (!group.IsValid() || !member.IsValid())
            group.Reset();
        else
            group.Expand(member);
    }

    /** Homogeneous XY clip planes for one exact cascade or atlas page. */
    class SidePlanes final
    {
    public:
        explicit SidePlanes(const Mat4& lightViewProjection) noexcept
        {
            const Mat4 rows = glm::transpose(lightViewProjection);
            const float32 determinant = glm::determinant(lightViewProjection);
            if (!std::isfinite(determinant) || determinant == 0.0f)
                return;
            m_planes = {rows[3] + rows[0], rows[3] - rows[0],
                        rows[3] + rows[1], rows[3] - rows[1]};
            m_scale = glm::abs(rows[3]) + glm::max(glm::abs(rows[0]), glm::abs(rows[1]));
            m_valid = IsFinite(m_scale);
        }

        [[nodiscard]] bool Excludes(const AABB& bounds) const noexcept
        {
            if (!m_valid || !bounds.IsValid())
                return false;
            const Vec3& lo = bounds.GetMin();
            const Vec3& hi = bounds.GetMax();
            const Vec3 magnitude = glm::max(glm::abs(lo), glm::abs(hi));
            const float32 scale = glm::dot(m_scale, Vec4(magnitude, 1.0f));
            if (!std::isfinite(scale))
                return false;
            const float32 margin = std::max(scale, 1.0f) * RVX_ROUNDING_MARGIN;
            // Only reject if the maximum signed distance is strictly outside
            // one side. No perspective divide, camera frustum or Z convention.
            for (const Vec4& plane : m_planes)
            {
                const Vec4 support(plane.x < 0.0f ? lo.x : hi.x,
                                   plane.y < 0.0f ? lo.y : hi.y,
                                   plane.z < 0.0f ? lo.z : hi.z, 1.0f);
                if (glm::dot(plane, support) < -margin)
                    return true;
            }
            return false;
        }

    private:
        std::array<Vec4, 4> m_planes{};
        Vec4 m_scale{0.0f};
        bool m_valid = false;
    };
} // namespace RVX::ShadowCasterVisibility
