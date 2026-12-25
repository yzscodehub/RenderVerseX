#pragma once

#include "ProbePatch.h"

namespace RVX::Test
{
    // Diagnostic cache of 8x8 equal-area directions per live site. Rebuilding
    // is deliberately conservative: a partial generation is never sampled.
    class DirectionalProbeCache
    {
    public:
        static constexpr uint32 RVX_BINS = 64;
        static constexpr uint32 RVX_SITES_PER_SLICE = 4;

        explicit DirectionalProbeCache(const ProbePatch& patch) : m_patch(patch) {}

        void Begin(ProbePatch::Revision revision, uint32 strata)
        {
            m_revision = {};
            ASSERT_TRUE(m_patch.Ready(revision));
            ASSERT_TRUE(strata == 1 || strata == 2);
            m_update = m_patch.UpdateId();
            m_strata = strata;
            m_revision = revision;
            m_sites.clear();
            m_cursor = 0;
            m_ms = 0;
            m_shadowRays = 0;
            for (uint32 i = 0; i < m_patch.Sites().size(); ++i)
                if (m_patch.Sites()[i][3] >= 0)
                    m_sites.push_back(i);
            ASSERT_EQ(m_sites.size(), m_patch.Count());
            ASSERT_FALSE(m_sites.empty());
        }

        [[nodiscard]] bool Current() const
        {
            return m_patch.Ready(m_revision) && m_update == m_patch.UpdateId();
        }

        [[nodiscard]] bool Ready() const
        {
            return Current() && m_cursor == m_sites.size();
        }

        void Update()
        {
            ASSERT_TRUE(Current());
            ASSERT_LT(m_cursor, m_sites.size());
            const size_t count = std::min<size_t>(RVX_SITES_PER_SLICE, m_sites.size() - m_cursor);
            std::vector<ProbeWord> input{m_patch.Light()};
            for (size_t i = 0; i < count; ++i)
            {
                auto site = m_patch.Sites()[m_sites[m_cursor + i]];
                site[3] = 0; // never expose the reference integral to the candidate update
                input.push_back(site);
            }
            std::vector<ProbeWord> bins(count * RVX_BINS);
            double ms = 0;
            ASSERT_NO_FATAL_FAILURE(m_patch.Device().Dispatch(input, {3, 0, m_strata}, bins, ms));
            for (size_t i = 0; i < bins.size(); ++i)
            {
                const auto& bin = bins[i];
                ASSERT_TRUE(bin[0] >= 0 && bin[0] <= 1 &&
                            bin[1] + 1e-6f >= bin[0] * bin[0] && bin[1] <= bin[0] + 1e-6f);
                ASSERT_TRUE(std::isfinite(bin[2]) && bin[2] >= 0);
                ASSERT_TRUE(bin[3] >= 0 && bin[3] <= m_strata * m_strata);
                m_shadowRays += static_cast<uint32>(bin[3]);
                m_bins[m_sites[m_cursor + i / RVX_BINS] * RVX_BINS + i % RVX_BINS] = bin;
            }
            m_ms += ms;
            m_cursor += count;
        }

        // Isolate visibility errors by holding the reference probe lighting
        // fixed. Conversely, test lighting with the exact DXR visibility path.
        enum class Experiment : uint8 { Moments, Irradiance };

        void Gather(Experiment experiment,
                    std::span<const ProbeWord> receivers, std::span<ProbeWord> results,
                    double& gpuMs) const
        {
            ASSERT_EQ(receivers.size(), results.size());
            gpuMs = 0;
            if (!Ready())
            {
                std::fill(results.begin(), results.end(), ProbeWord{-1, -1, -1, 0});
                return;
            }
            constexpr uint32 firstBin = ProbePatch::RVX_CAPACITY;
            std::vector<ProbeWord> input(m_patch.Sites().begin(), m_patch.Sites().end());
            if (experiment == Experiment::Moments)
                input.insert(input.end(), m_bins.begin(), m_bins.end());
            else
            {
                for (auto index : m_sites)
                {
                    float32 irradiance = 0;
                    for (uint32 b = 0; b < RVX_BINS; ++b)
                        irradiance += m_bins[index * RVX_BINS + b][2];
                    input[index][3] = irradiance * (0.578596f / 3.14159265f);
                }
            }
            const uint32 firstReceiver = static_cast<uint32>(input.size());
            input.insert(input.end(), receivers.begin(), receivers.end());
            const uint32 mode = experiment == Experiment::Moments ? 4 : 2;
            ASSERT_NO_FATAL_FAILURE(m_patch.Device().Dispatch(input, {mode, firstBin, 0, firstReceiver}, results, gpuMs));
        }

        double UpdateMs() const { return m_ms; }
        uint32 ShadowRays() const { return m_shadowRays; }

    private:
        const ProbePatch& m_patch;
        ProbePatch::Revision m_revision{};
        uint64 m_update = 0;
        uint32 m_strata = 0;
        std::vector<uint32> m_sites;
        size_t m_cursor = 0;
        std::array<ProbeWord, RVX_BINS * ProbePatch::RVX_CAPACITY> m_bins{};
        double m_ms = 0;
        uint32 m_shadowRays = 0;
    };
}
