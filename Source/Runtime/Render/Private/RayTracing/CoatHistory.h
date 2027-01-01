#pragma once

#include "Core/MathTypes.h"
#include "RenderContracts/RenderFrameTypes.h"

#include <cmath>

namespace RVX
{
    // History is stored on the raster grid, before presentation TAA. A
    // discontinuity invalidates all taps even if this pixel looks unchanged.
    struct CoatHistoryFrame
    {
        RenderViewHistoryIdentity identity{};
        Mat4 jittered = Mat4Identity();
        Vec4 depthProjection{};
        Vec3 eye{};
        uint64 materials = 0;
        uint64 resources = 0;
        uint64 environment = 0;
        uint64 exposureConfiguration = 0;
        float32 environmentScale = 0;
        uint32 policy = 0;

        [[nodiscard]] bool IsValid() const noexcept
        {
            if (!identity.IsValid() || !materials || !exposureConfiguration ||
                !std::isfinite(environmentScale) || environmentScale < 0)
                return false;
            for (int i = 0; i < 4; ++i)
            {
                if (!std::isfinite(depthProjection[i]) || (i < 3 && !std::isfinite(eye[i])))
                    return false;
                for (int j = 0; j < 4; ++j)
                    if (!std::isfinite(jittered[i][j]))
                        return false;
            }
            const double det = glm::determinant(glm::dmat4(jittered));
            return std::isfinite(det) && det != 0.0;
        }
    };

    struct CoatReprojection
    {
        Mat4 currentToPrevious = Mat4Identity();
        Vec4 previousEyeClip{};
        bool valid = false;
    };

    [[nodiscard]] inline CoatReprojection SelectCoatReprojection(
        const CoatHistoryFrame& prior, const CoatHistoryFrame& current,
        bool offered, const Mat4& expectedPrior) noexcept
    {
        if (!offered || !prior.IsValid() || !current.IsValid())
            return {};
        const auto& a = prior.identity.previousFrame;
        const auto& b = current.identity.previousFrame;
        auto compatible = prior.identity;
        compatible.previousFrame = b;
        if (compatible != current.identity || a.frameSequence != b.frameSequence - 1 ||
            a.sceneRevision != b.sceneRevision || a.configurationRevision != b.configurationRevision ||
            prior.jittered != expectedPrior || prior.materials != current.materials ||
            prior.environment != current.environment || prior.environmentScale != current.environmentScale ||
            prior.resources != current.resources || prior.policy != current.policy ||
            prior.exposureConfiguration != current.exposureConfiguration)
            return {};

        // Close near planes lose depth precision if these operations round
        // independently in float. The previous matrix also includes jitter.
        const glm::dmat4 previous(prior.jittered);
        CoatReprojection result;
        result.currentToPrevious = Mat4(previous * glm::inverse(glm::dmat4(current.jittered)));
        result.previousEyeClip = Vec4(previous * glm::dvec4(glm::dvec3(current.eye), 1.0));
        for (int i = 0; i < 4; ++i)
        {
            if (!std::isfinite(result.previousEyeClip[i]))
                return {};
            for (int j = 0; j < 4; ++j)
                if (!std::isfinite(result.currentToPrevious[i][j]))
                    return {};
        }
        result.valid = true;
        return result;
    }
}
