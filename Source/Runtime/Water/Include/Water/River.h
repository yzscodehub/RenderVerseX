#pragma once

/**
 * @file River.h
 * @brief Water that flows through a bed. Add it to an entity to get one.
 */

#include "Core/MathTypes.h"
#include "Core/Types.h"

#include <array>
#include <string>
#include <vector>

namespace RVX::Water
{
    inline constexpr uint32 MaxRiverPoints = 32;

    struct RiverPoint
    {
        /** The middle of the water surface. */
        Vec3 position{0.0f};
        /** Measured along x, across the river. */
        float32 halfWidth = 1.0f;

        friend bool operator==(const RiverPoint&, const RiverPoint&) = default;
    };

    /**
     * @brief The fragment. A smooth curve leads the water through the points, from the first to the last.
     *
     * The points run along positive z, and the entity may move the river and turn it around y.
     * The river needs a bed: it fades out where the ground reaches the surface.
     */
    struct River
    {
        static constexpr bool needsModule = true;

        std::array<RiverPoint, MaxRiverPoints> points{};
        uint32 pointCount = 0;
        /** In meters per second. Steep parts flow faster and make foam. */
        float32 speed = 1.0f;
        /** What deep water looks like, in the unit of the scene lights. */
        Vec3 color{0.04f, 0.11f, 0.08f};
    };

    /** @brief Says what is wrong with the values, empty if they can be used. */
    [[nodiscard]] std::string FindProblem(const River& river);

    /** @brief The curve through the points, with at most half a meter along z from one to the next. */
    [[nodiscard]] std::vector<RiverPoint> SampleCenterline(const River& river);
} // namespace RVX::Water
