#pragma once

#include "GridArchive.h"

#include "Core/Types.h"

#include <array>
#include <vector>

namespace RVX::Test::Grid
{
    inline constexpr uint32 RVX_NO_LEVEL = 4;
    inline constexpr uint32 RVX_WIDTH = 2560;
    inline constexpr uint32 RVX_HEIGHT = 1440;
    inline constexpr uint32 RVX_ROOT_VERTICES = 137;
    inline constexpr uint32 RVX_ROOT_INDICES = 432;
    inline constexpr uint32 RVX_SLOT_VERTICES = 1089;
    inline constexpr uint32 RVX_SLOT_INDICES = 6144;

    struct SlotClass
    {
        uint32 first, count, vertexStart, indexStart, vertices, indices;
    };

    // Keep the two variants within the same 64 MiB geometry allowance.
    // Capacities are experimental choices fitted to this route.
    struct PoolLayout
    {
        uint32 slots = 2048;
        bool tiered = false;

        [[nodiscard]] SlotClass Class(uint32 level) const
        {
            if (!tiered)
                return {0, slots, 0, 0, RVX_SLOT_VERTICES, RVX_SLOT_INDICES};
            constexpr uint32 v1 = 1280 * RVX_SLOT_VERTICES, i1 = 1280 * RVX_SLOT_INDICES;
            if (level == 0)
                return {0, 1280, 0, 0, RVX_SLOT_VERTICES, RVX_SLOT_INDICES};
            if (level == 1)
                return {1280, 1536, v1, i1, 353, 1728};
            return {2816, 2048, v1 + 1536*353, i1 + 1536*1728, 177, 672};
        }
        [[nodiscard]] uint32 Capacity() const { return Class(2).first + Class(2).count; }
        [[nodiscard]] uint32 VertexCount(uint32 groups) const
        {
            const auto end = Class(2);
            return groups * RVX_ROOT_VERTICES + end.vertexStart + end.count * end.vertices;
        }
        [[nodiscard]] uint32 IndexCount(uint32 groups) const
        {
            const auto end = Class(2);
            return groups * RVX_ROOT_INDICES + end.indexStart + end.count * end.indices;
        }
    };

    struct Range
    {
        uint32 indexCount = 0; // Zero marks a nonresident level.
        uint32 firstIndex = 0; // uint16 elements
        uint32 vertexBase = 0; // float3 elements
    };

    // GPU metadata is read as uint words. No float3 layout assumptions.
    struct Group
    {
        std::array<float, 3> lower{};
        std::array<float, 3> upper{};
        std::array<float, 4> errors{};
        uint32 prior = RVX_NO_LEVEL;
        uint32 reserved = 0;
        std::array<Range, 4> ranges{};
    };
    static_assert(sizeof(Group) == 24 * sizeof(uint32));

    struct Upload
    {
        uint32 group = 0;
        uint32 level = 0;
        Range target{};
        Page page;
        uint32 requestEpoch = 0; // Root pages are not asynchronous requests.
    };

    struct Feedback
    {
        uint32 wanted = RVX_NO_LEVEL;
        uint32 selected = RVX_NO_LEVEL;
    };
    static_assert(sizeof(Feedback) == 8);

    struct FrameInput
    {
        std::vector<uint32> visibleTiles;
        uint32 tick = 0;
        bool cut = false;
        bool readDepth = false;
        std::array<float, 16> clipRows{};
        std::vector<Group> groups;
        std::vector<Upload> uploads;
    };

    struct FrameOutput
    {
        uint32 frameSlot = 0;
        uint32 lastSubmitted = 0;
        bool readyBeforeWait = false;
        uint64 waitNs = 0;
        std::vector<float> referenceDepth;
        uint64 directTicks = 0;
        uint64 streamTicks = 0;
        uint64 frequency = 0;
        uint64 directStart = 0;
        uint64 directEnd = 0;
        uint64 streamStart = 0;
        uint64 streamEnd = 0;
        uint32 validBits = 0;
        std::vector<Feedback> feedback;
        std::vector<float> depth;
        uint64 completion = 0;
        uint64 triangles = 0;
    };

    struct TimingGeometry
    {
        std::vector<std::array<float, 3>> positions;
        std::vector<uint32> indices;
        std::vector<Range> tiles;
    };

    struct CacheStats
    {
        uint32 queued = 0;
        uint32 inFlight = 0;
        uint32 published = 0;
        uint32 evicted = 0;
        uint32 rejected = 0;
        uint32 stale = 0;
        uint32 resident = 0;
        uint32 peakResident = 0;
        uint64 readBytes = 0;
        uint64 uploadedBytes = 0; // detail payload, roots excluded
    };
}
