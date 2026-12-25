#pragma once

#include "ProbeDevice.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <span>
#include <vector>

namespace RVX::Test
{
    // This prototype exercises a 3x3 top-layer patch. Only GPU-completed
    // values may be gathered. Reference radiance and divider positions are
    // deliberately absent from the update interface.
    class ProbePatch
    {
    public:
        static constexpr uint32 RVX_BASE_COUNT = 9;
        static constexpr uint32 RVX_EDGE_COUNT = 6;
        static constexpr uint32 RVX_CAPACITY = RVX_BASE_COUNT + 2 * RVX_EDGE_COUNT;
        static constexpr float32 RVX_INSET = 0.02f;
        static constexpr float32 RVX_CEILING = 2.8790009f;
        static constexpr float32 RVX_ROOM_DEPTH = 3.63279891f;

        struct Revision
        {
            uint64 geometry = 0;
            uint64 lighting = 0;
            bool operator==(const Revision&) const = default;
        };

        explicit ProbePatch(ProbeDevice& device) : m_device(device) {}

        // Rebuild when geometry changes. Never carry a hit across a TLAS switch.
        void Place()
        {
            m_ready = {};
            m_geometry = 0;
            m_live.clear();
            m_sites.fill({0, 0, 0, -1});
            ASSERT_NE(m_device.GeometryGeneration(), 0U);
            for (uint32 z = 0; z < 3; ++z)
            {
                for (uint32 x = 0; x < 3; ++x)
                {
                    const uint32 index = z * 3 + x;
                    m_sites[index] = {(3.5f + x) * (5.122005f / 21), RVX_CEILING - RVX_INSET,
                                      -RVX_ROOM_DEPTH + (1.5f + z) * (RVX_ROOM_DEPTH / 15), -1};
                    m_live.push_back(index);
                }
            }

            // An edge can have different first hits from the two directions.
            std::array<ProbeWord, 4 * RVX_EDGE_COUNT> rays{};
            for (uint32 edge = 0; edge < RVX_EDGE_COUNT; ++edge)
            {
                const uint32 low = (edge / 2) * 3 + edge % 2;
                rays[4 * edge] = rays[4 * edge + 3] = m_sites[low];
                rays[4 * edge + 1] = rays[4 * edge + 2] = m_sites[low + 1];
            }
            std::array<ProbeWord, 2 * RVX_EDGE_COUNT> hits{};
            ASSERT_NO_FATAL_FAILURE(m_device.Dispatch(rays, {0}, hits, placementMs));
            for (uint32 i = 0; i < hits.size(); ++i)
            {
                const auto& hit = hits[i];
                ASSERT_TRUE(std::isfinite(hit[0]));
                // If the regular site is already closer than the inset,
                // the new site would lie behind it, outside this edge.
                if (hit[0] <= RVX_INSET)
                    continue;
                const uint32 index = RVX_BASE_COUNT + i;
                m_sites[index] = {hit[1] + (i % 2 ? RVX_INSET : -RVX_INSET), hit[2], hit[3], -1};
                m_live.push_back(index);
            }
            m_geometry = m_device.GeometryGeneration();
        }

        enum class Integration : uint32 { Reference = 32, Reduced = 8, Dense = 128 };

        void Illuminate(Revision revision, const ProbeWord& lamp,
                        Integration rate = Integration::Reference)
        {
            m_ready = {};
            ASSERT_NE(revision.geometry, 0U);
            ASSERT_NE(revision.lighting, 0U);
            ASSERT_EQ(m_geometry, revision.geometry);
            ASSERT_EQ(m_geometry, m_device.GeometryGeneration());
            std::vector<ProbeWord> sites;
            for (auto index : m_live)
                sites.push_back(m_sites[index]);
            ASSERT_NO_FATAL_FAILURE(Integrate(sites, lamp, rate, segments, lightingMs));
            for (size_t i = 0; i < sites.size(); ++i)
                m_sites[m_live[i]][3] = sites[i][3];
            m_light = lamp;
            ++m_update;
            m_ready = revision;
        }

        // Reuse the same fenced DXR kernel for full, tiled and incremental
        // updates. Input xyz positions are immutable. Write only the radiance.
        void Integrate(std::span<ProbeWord> sites, const ProbeWord& lamp, Integration rate,
                       uint32& rayCount, double& elapsedMs) const
        {
            ASSERT_FALSE(sites.empty());
            ASSERT_LE(sites.size(), 289U);
            constexpr uint32 columns = 576;
            const uint32 rows = static_cast<uint32>(rate);
            std::vector<ProbeWord> input{lamp};
            input.insert(input.end(), sites.begin(), sites.end());
            std::vector<ProbeWord> strips(sites.size() * columns);
            ASSERT_NO_FATAL_FAILURE(m_device.Dispatch(input, {1, columns, rows}, strips, elapsedMs));
            rayCount = 0;
            for (size_t i = 0; i < sites.size(); ++i)
            {
                double value = 0;
                for (size_t col = 0; col < columns; ++col)
                {
                    const auto& strip = strips[i * columns + col];
                    ASSERT_TRUE(std::isfinite(strip[0]) && strip[0] >= 0);
                    ASSERT_TRUE(strip[1] <= rows && strip[1] >= strip[2] &&
                                strip[2] >= strip[3] && strip[3] >= 0);
                    value += strip[0];
                    rayCount += static_cast<uint32>(strip[1] + strip[2]);
                }
                sites[i][3] = static_cast<float32>(value);
            }
            ASSERT_GT(rayCount, 0U);
        }

        [[nodiscard]] bool Ready(Revision requested) const
        {
            return requested.lighting && requested.geometry && requested == m_ready &&
                   requested.geometry == m_device.GeometryGeneration();
        }

        void Gather(Revision requested, std::span<const ProbeWord> receivers,
                    std::span<ProbeWord> results)
        {
            ASSERT_EQ(receivers.size(), results.size());
            if (!Ready(requested))
            {
                // A negative component explicitly requests the static fallback.
                // Black (zero) is a valid measured value.
                std::fill(results.begin(), results.end(), ProbeWord{-1, -1, -1, 0});
                return;
            }
            std::vector<ProbeWord> input(m_sites.begin(), m_sites.end());
            input.insert(input.end(), receivers.begin(), receivers.end());
            ASSERT_NO_FATAL_FAILURE(m_device.Dispatch(input, {2, 0, 0, RVX_CAPACITY}, results, gatherMs));
        }

        [[nodiscard]] static float32 Resolve(const ProbeWord& sample, float32 staticFallback)
        {
            return std::isfinite(sample[2]) && sample[2] >= 0 ? sample[2] : staticFallback;
        }

        ProbeDevice& Device() const { return m_device; }
        uint64 UpdateId() const { return m_update; }
        const ProbeWord& Light() const { return m_light; }
        const auto& Sites() const { return m_sites; }
        size_t Count() const { return m_live.size(); }

        uint32 segments = 0;
        double placementMs = 0;
        double lightingMs = 0;
        double gatherMs = 0;

    private:
        ProbeDevice& m_device;
        uint64 m_geometry = 0;
        Revision m_ready{};
        ProbeWord m_light{};
        uint64 m_update = 0;
        std::array<ProbeWord, RVX_CAPACITY> m_sites{};
        std::vector<uint32> m_live;
    };
}
