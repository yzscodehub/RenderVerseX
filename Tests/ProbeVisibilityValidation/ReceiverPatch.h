#pragma once

#include "ProbePatch.h"

#include <bitset>

namespace RVX::Test
{
    inline constexpr size_t RVX_POINTS = 17 * 17;
    using Samples = std::array<ProbeWord, RVX_POINTS>;

    using SiteRays = std::array<uint32, RVX_POINTS>;

    inline void Tiled(ProbePatch& patch, const ProbeWord& lamp, std::span<ProbeWord> sites,
                      uint32& rays, double& ms, bool reduceOnGpu = false,
                      std::span<uint32> counts = {})
    {
        constexpr uint32 columns = 32;
        constexpr uint32 rimSamples = 16;
        constexpr uint32 tiles = columns * columns;
        rays = 0;
        ASSERT_TRUE(counts.empty() || counts.size() == sites.size());
        ASSERT_FALSE(sites.empty());
        ASSERT_LE(sites.size(), RVX_POINTS);
        std::vector<ProbeWord> input{lamp};
        input.insert(input.end(), sites.begin(), sites.end());
        if (reduceOnGpu)
        {
            std::vector<ProbeWord> sums(sites.size());
            ASSERT_NO_FATAL_FAILURE(patch.Device().DispatchReduced(input, {5, columns, rimSamples}, sums, ms));
            for (size_t i = 0; i < sites.size(); ++i)
            {
                const auto& sum = sums[i];
                ASSERT_EQ(sum[2], 0);
                ASSERT_EQ(sum[3], tiles);
                ASSERT_TRUE(std::isfinite(sum[0]) && sum[0] >= 0);
                ASSERT_TRUE(sum[1] >= 0 && sum[1] <= 560 * tiles && std::trunc(sum[1]) == sum[1]);
                sites[i][3] = sum[0];
                if (!counts.empty())
                    counts[i] = static_cast<uint32>(sum[1]);
                rays += static_cast<uint32>(sum[1]);
            }
            return;
        }
        std::vector<ProbeWord> output(sites.size() * tiles);
        ASSERT_NO_FATAL_FAILURE(patch.Device().Dispatch(input, {5, columns, rimSamples}, output, ms));
        for (size_t i = 0; i < sites.size(); ++i)
        {
            const auto first = rays;
            double sum = 0;
            for (size_t k = 0; k < tiles; ++k)
            {
                const auto& sample = output[i * tiles + k];
                if (!std::isfinite(sample[0]) || sample[0] < 0 ||
                    !(sample[1] >= 0 && sample[1] <= 560 && std::trunc(sample[1]) == sample[1]))
                    FAIL() << "Invalid wall tile " << k;
                rays += static_cast<uint32>(sample[1]);
                sum += sample[0];
            }
            if (!counts.empty())
                counts[i] = rays - first;
            sites[i][3] = static_cast<float32>(sum);
        }
    }

    // Use receiver locations only. Neither geometry labels nor reference
    // values participate in deciding which cells need more transport work.
    class AdaptivePatch
    {
    public:
        static constexpr size_t RVX_STEP = 4;

        void Begin(const Samples& receivers)
        {
            m_result = receivers;
            m_evaluated.reset();
            m_queue.clear();
            m_cursor = 0;
            m_anchors = true;
            m_ms = 0;
            m_evaluations = 0;
            m_rays = 0;
            m_siteRays.fill(0);
            for (size_t x = 0; x <= 16; x += RVX_STEP)
                for (size_t z = 0; z <= 16; z += RVX_STEP)
                    m_queue.push_back(x * 17 + z);
            // Narrow penumbrae can leave all four corners nearly unchanged.
            // Independently integrate each cell center as a fifth witness.
            for (size_t x = RVX_STEP / 2; x < 16; x += RVX_STEP)
                for (size_t z = RVX_STEP / 2; z < 16; z += RVX_STEP)
                    m_queue.push_back(x * 17 + z);
        }

        void Update(ProbePatch& patch, const ProbeWord& lamp, size_t budget,
                    bool reduceOnGpu = false)
        {
            ASSERT_GT(budget, 0U);
            while (budget && !Complete())
            {
                const auto count = std::min(budget, m_queue.size() - m_cursor);
                std::vector<ProbeWord> sites;
                sites.reserve(count);
                for (size_t i = 0; i < count; ++i)
                    sites.push_back(m_result[m_queue[m_cursor + i]]);
                double ms = 0;
                uint32 rays = 0;
                SiteRays counts{};
                ASSERT_NO_FATAL_FAILURE(Tiled(patch, lamp, sites, rays, ms, reduceOnGpu,
                                              std::span(counts).first(count)));
                m_rays += rays;
                for (size_t i = 0; i < count; ++i)
                {
                    const auto index = m_queue[m_cursor + i];
                    ASSERT_FALSE(m_evaluated.test(index));
                    m_evaluated.set(index);
                    m_siteRays[index] = counts[i];
                    m_result[index][3] = sites[i][3];
                }
                m_ms += ms;
                m_evaluations += count;
                budget -= count;
                m_cursor += count;
                if (m_anchors && m_cursor == m_queue.size())
                    Refine();
            }
        }

        bool Complete() const { return !m_anchors && m_cursor == m_queue.size(); }
        size_t Evaluations() const { return m_evaluations; }
        const auto& EvaluatedSites() const { return m_evaluated; }
        const SiteRays& RaysBySite() const { return m_siteRays; }
        uint32 Rays() const { return m_rays; }
        double GpuMs() const { return m_ms; }
        const Samples& Values() const { return m_result; }

    private:
        void Refine()
        {
            m_queue.clear();
            m_cursor = 0;
            m_anchors = false;
            for (size_t x = 0; x <= 16; ++x)
            {
                for (size_t z = 0; z <= 16; ++z)
                {
                    if (x % RVX_STEP == z % RVX_STEP &&
                        (x % RVX_STEP == 0 || x % RVX_STEP == RVX_STEP / 2))
                        continue;
                    const size_t x0 = std::min(x - x % RVX_STEP, 16 - RVX_STEP);
                    const size_t z0 = std::min(z - z % RVX_STEP, 16 - RVX_STEP);
                    const auto read = [&](size_t i, size_t j) { return m_result[i * 17 + j][3]; };
                    const float32 a = read(x0, z0), b = read(x0 + RVX_STEP, z0);
                    const float32 c = read(x0, z0 + RVX_STEP), d = read(x0 + RVX_STEP, z0 + RVX_STEP);
                    const auto [low, high] = std::minmax({a, b, c, d});
                    const float32 center = read(x0 + RVX_STEP / 2, z0 + RVX_STEP / 2);
                    const float32 predicted = (a + b + c + d) * 0.25f;
                    if (high > low * 1.25f || std::abs(predicted - center) > 0.015f * center)
                    {
                        m_queue.push_back(x * 17 + z);
                        continue;
                    }
                    const float32 u = static_cast<float32>(x - x0) / RVX_STEP;
                    const float32 v = static_cast<float32>(z - z0) / RVX_STEP;
                    m_result[x * 17 + z][3] = std::lerp(std::lerp(a, b, u), std::lerp(c, d, u), v);
                }
            }
        }

        Samples m_result{};
        std::bitset<RVX_POINTS> m_evaluated;
        std::vector<size_t> m_queue;
        size_t m_cursor = 0;
        bool m_anchors = true;
        double m_ms = 0;
        size_t m_evaluations = 0;
        SiteRays m_siteRays{};
        uint32 m_rays = 0;
    };
}
