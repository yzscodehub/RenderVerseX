#include "DirectionalProbeCache.h"
#include "ExtendedProbes.h"

#include "Core/Log.h"

#include <array>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <vector>

namespace RVX::Test
{
namespace
{
    using Position = std::array<float32, 3>;
    constexpr size_t RVX_PATCH_SAMPLES = 17 * 17;
    constexpr size_t RVX_CASE_COUNT = 30;
    using PatchSamples = std::array<ProbeWord, RVX_PATCH_SAMPLES>;

    struct Reference
    {
        float32 plane;
        float32 light;
        float32 clearMean;
        std::array<float32, RVX_PATCH_SAMPLES> radiance;
    };
    static_assert(sizeof(Reference) == 292 * sizeof(float32) && sizeof(Position) == 12);

    void ReadRoom(std::vector<Position>& vertices, std::array<Reference, RVX_CASE_COUNT>& cases)
    {
        std::ifstream file(RVX_PROBE_FIXTURE, std::ios::binary);
        std::array<uint32, 4> header{};
        ASSERT_TRUE(file.read(reinterpret_cast<char*>(header.data()), sizeof(header)));
        ASSERT_EQ(header[0], 0x31523247u); // little-endian G2R1
        ASSERT_EQ(header[1], 386199U);
        ASSERT_EQ(header[2], cases.size());
        ASSERT_EQ(header[3], RVX_PATCH_SAMPLES);
        vertices.resize(header[1]);
        ASSERT_TRUE(file.read(reinterpret_cast<char*>(vertices.data()), vertices.size() * sizeof(Position)));
        ASSERT_TRUE(file.read(reinterpret_cast<char*>(cases.data()), sizeof(cases)));
        ASSERT_EQ(file.peek(), std::char_traits<char>::eof());
    }

    void AddDivider(std::vector<Position>& vertices, float32 x)
    {
        const Position a{x, 0, -ProbePatch::RVX_ROOM_DEPTH};
        const Position b{x, ProbePatch::RVX_CEILING, -ProbePatch::RVX_ROOM_DEPTH};
        const Position c{x, ProbePatch::RVX_CEILING, 0};
        const Position d{x, 0, 0};
        vertices.insert(vertices.end(), {a, b, c, a, c, d});
    }

    PatchSamples MakeReceivers()
    {
        PatchSamples result{};
        size_t index = 0;
        // Bias inside the ceiling. The CPU ground truth stays on the surface.
        for (int x = -8; x <= 8; ++x)
            for (int z = -8; z <= 8; ++z)
                result[index++] = {1.05f + x * 0.0075f, ProbePatch::RVX_CEILING - 0.0001f,
                                   -3.03f + z * 0.0075f, 0};
        return result;
    }

    void CheckFurniture(ProbeDevice& device)
    {
        // Measured against the source table top (node 62) and painting (53).
        // Clipped segments stop before the first triangle.
        const std::array<ProbeWord, 10> rays{{
            {2.57f, 1, -1.91f}, {2.57f, 0.48f, -1.91f},
            {2.57f, 1, -1.91f}, {2.57f, 0.70f, -1.91f},
            {3.09f, 1, -1.91f}, {3.09f, 0.48f, -1.91f},
            {1.9f, 1.5f, -3.54f}, {1.9f, 1.5f, -3.625f},
            {1.9f, 1.5f, -3.54f}, {1.9f, 1.5f, -3.59f},
        }};
        std::array<ProbeWord, 5> hits{};
        double ms = 0;
        ASSERT_NO_FATAL_FAILURE(device.Dispatch(rays, {0}, hits, ms));
        EXPECT_NEAR(hits[0][0], 0.371515f, 0.00002f);
        EXPECT_LT(hits[1][0], 0);
        EXPECT_LT(hits[2][0], 0);
        EXPECT_NEAR(hits[3][0], 0.073373f, 0.00002f);
        EXPECT_LT(hits[4][0], 0);
    }

    struct Measurements
    {
        uint32 lit = 0;
        uint32 dark = 0;
        uint32 acceptedBlocked = 0;
        uint32 rejectedVisible = 0;
        uint32 nearRows = 0;
        uint32 fallback = 0;
        uint32 litFallback = 0;
        std::array<float32, 3> error{};
        std::array<float32, 3> leak{};
    };

    // The divider coordinate is used only to build triangles and score readback.
    void Score(const Reference& ref, const ProbePatch& patch,
               const PatchSamples& receivers, const PatchSamples& values, Measurements& stats)
    {
        ASSERT_TRUE(std::isfinite(ref.clearMean) && ref.clearMean > 0);
        const auto& sites = patch.Sites();
        for (size_t i = 0; i < values.size(); ++i)
        {
            const auto& value = values[i];
            const float32 exact = ref.radiance[i];
            ASSERT_TRUE(std::isfinite(exact) && exact >= 0);
            ASSERT_TRUE(std::isfinite(value[3]) && value[3] >= 0 && value[3] <= 63);
            const uint32 mask = static_cast<uint32>(value[3]);
            ASSERT_EQ(static_cast<float32>(mask), value[3]);
            const float32 x = receivers[i][0];
            const uint32 col = x >= sites[1][0] ? 1 : 0;
            for (uint32 row = 0; row < 2; ++row)
            {
                const uint32 bits = mask >> (3 * row);
                stats.nearRows += (bits & 4) != 0;
                for (uint32 slot = 0; slot < 2; ++slot)
                {
                    const bool visible = (bits & (1u << slot)) != 0;
                    const bool expected = (x < ref.plane) == (sites[col + slot][0] < ref.plane);
                    stats.acceptedBlocked += visible && !expected;
                    stats.rejectedVisible += !visible && expected;
                }
            }
            if (exact > 0)
                ++stats.lit;
            else
                ++stats.dark;
            if (value[2] < 0)
            {
                ++stats.fallback;
                stats.litFallback += exact > 0;
                continue;
            }
            for (size_t mode = 0; mode < 3; ++mode)
            {
                ASSERT_TRUE(std::isfinite(value[mode]) && value[mode] >= 0);
                if (exact > 0)
                    stats.error[mode] = std::max(stats.error[mode], std::abs(value[mode] / exact - 1));
                else
                    stats.leak[mode] = std::max(stats.leak[mode], value[mode] / ref.clearMean);
            }
        }
    }

    void CheckCase(ProbePatch& patch, const Reference& ref,
                   ProbePatch::Revision rev, const PatchSamples& receivers, Measurements& stats)
    {
        PatchSamples output{};
        ASSERT_FALSE(patch.Ready(rev));
        ASSERT_NO_FATAL_FAILURE(patch.Gather(rev, receivers, output));
        ASSERT_TRUE(std::all_of(output.begin(), output.end(), [](auto row) { return row[2] < 0; }));
        ASSERT_NO_FATAL_FAILURE(patch.Illuminate(rev, {ref.light, 2.32f, -3.45f, 20}));
        ASSERT_TRUE(patch.Ready(rev));
        ASSERT_NO_FATAL_FAILURE(patch.Gather(rev, receivers, output));
        ASSERT_NO_FATAL_FAILURE(Score(ref, patch, receivers, output, stats));
        std::ostringstream line;
        line << "G21 plane=" << ref.plane << " lamp=" << ref.light << " sites=" << patch.Count()
                  << " segments=" << patch.segments << " placement_ms=" << patch.placementMs
                  << " update_ms=" << patch.lightingMs << " gather_ms=" << patch.gatherMs
                  << " lit=" << stats.lit << " dark=" << stats.dark
                  << " falseAccept=" << stats.acceptedBlocked << " falseReject=" << stats.rejectedVisible
                  << " nearRows=" << stats.nearRows << " fallback=" << stats.fallback
                  << " error=" << stats.error[0] << ',' << stats.error[1] << ',' << stats.error[2]
                  << " leak=" << stats.leak[0] << ',' << stats.leak[1] << ',' << stats.leak[2];
        RVX_CORE_INFO("{}", line.str());
        EXPECT_EQ(stats.acceptedBlocked, 0U);
        EXPECT_EQ(stats.rejectedVisible, 0U);
        EXPECT_EQ(stats.fallback, 0U);
        EXPECT_LE(stats.error[2], 0.05f);
        EXPECT_LE(stats.leak[2], 0.01f);
        if (ref.plane < 0)
        {
            EXPECT_EQ(patch.Count(), ProbePatch::RVX_BASE_COUNT);
            EXPECT_EQ(stats.nearRows, 0U);
        }
    }

    void CompareCache(const ProbePatch& patch, const Reference& ref,
                      ProbePatch::Revision rev, const PatchSamples& receivers, uint32 strata)
    {
        using Experiment = DirectionalProbeCache::Experiment;
        DirectionalProbeCache cache(patch);
        ASSERT_NO_FATAL_FAILURE(cache.Begin(rev, strata));
        PatchSamples output{};
        uint32 slices = 0;
        double gpuMs = 0;
        const auto budget = DirectionalProbeCache::RVX_SITES_PER_SLICE;
        const auto required = (patch.Count() + budget - 1) / budget;
        for (; slices < required; ++slices)
        {
            ASSERT_FALSE(cache.Ready());
            ASSERT_NO_FATAL_FAILURE(cache.Gather(Experiment::Moments, receivers, output, gpuMs));
            ASSERT_TRUE(std::all_of(output.begin(), output.end(), [](auto row) { return row[2] < 0; }));
            ASSERT_NO_FATAL_FAILURE(cache.Update());
        }
        ASSERT_TRUE(cache.Ready());
        Measurements moments, lighting;
        double momentMs = 0;
        ASSERT_NO_FATAL_FAILURE(cache.Gather(Experiment::Moments, receivers, output, momentMs));
        ASSERT_NO_FATAL_FAILURE(Score(ref, patch, receivers, output, moments));
        ASSERT_NO_FATAL_FAILURE(cache.Gather(Experiment::Irradiance, receivers, output, gpuMs));
        ASSERT_NO_FATAL_FAILURE(Score(ref, patch, receivers, output, lighting));
        // The ablation is diagnostic: a poor candidate must never replace
        // the gated reference just because it returns finite estimates.
        EXPECT_EQ(lighting.fallback, 0U);
        EXPECT_EQ(lighting.acceptedBlocked, 0U);
        EXPECT_EQ(lighting.rejectedVisible, 0U);
        const uint32 evaluatedLit = moments.lit - moments.litFallback;
        const uint32 evaluatedDark = moments.dark - (moments.fallback - moments.litFallback);
        RVX_CORE_INFO("G22 plane={} lamp={} raysPerSite={} sites={} slices={} shadowRays={} "
                      "update_ms={} falseAccept={} falseReject={} fallback={} "
                      "litScored={} darkScored={} momentError={} momentLeak={} lightError={} lightLeak={} "
                      "momentGather_ms={} lightGather_ms={}",
                      ref.plane, ref.light, 64 * strata * strata, patch.Count(), slices, cache.ShadowRays(),
                      cache.UpdateMs(), moments.acceptedBlocked, moments.rejectedVisible, moments.fallback,
                      evaluatedLit, evaluatedDark, evaluatedLit ? moments.error[2] : -1.0f,
                      evaluatedDark ? moments.leak[2] : -1.0f, lighting.lit ? lighting.error[2] : -1.0f,
                      lighting.dark ? lighting.leak[2] : -1.0f, momentMs, gpuMs);
    }

    // Optional readback for the offline study. Never part of a timing run.
    void DumpPatch(const Reference& ref, const PatchSamples& output, uint32 rows)
    {
        char enabled[2]{};
        size_t length = 0;
        if (getenv_s(&length, enabled, sizeof(enabled), "RVX_PROBE_DUMP") != 0 ||
            length != 2 || enabled[0] != '1')
            return;

        for (size_t x = 0; x < 17; ++x)
        {
            std::ostringstream line;
            line.precision(9);
            line << "ProbeMap " << ref.plane << ' ' << ref.light << ' ' << rows << ' ' << x;
            for (size_t z = 0; z < 17; ++z)
            {
                const size_t i = x * 17 + z;
                line << ' ' << ref.radiance[i];
                for (size_t mode = 0; mode < 3; ++mode)
                    line << ' ' << output[i][mode];
            }
            RVX_CORE_INFO("{}", line.str());
        }
    }

    void CompareBudget(ProbePatch& patch, const Reference& ref, ProbePatch::Revision rev,
                       const PatchSamples& receivers, bool reducedFirst)
    {
        using Rate = ProbePatch::Integration;
        const ProbeWord lamp{ref.light, 2.32f, -3.45f, 20};
        std::array<Measurements, 2> measurements{};
        std::array<PatchSamples, 2> captures{};
        double referenceMs = 0, reducedMs = 0;
        uint32 referenceRays = 0, reducedRays = 0;
        for (uint32 i = 0; i < 2; ++i)
        {
            const bool reduced = (i == 0) == reducedFirst;
            const auto rate = reduced ? Rate::Reduced : Rate::Reference;
            ASSERT_NO_FATAL_FAILURE(patch.Illuminate(rev, lamp, rate));
            const size_t arm = reduced ? 1 : 0;
            auto& output = captures[arm];
            auto& measured = measurements[arm];
            ASSERT_NO_FATAL_FAILURE(patch.Gather(rev, receivers, output));
            ASSERT_NO_FATAL_FAILURE(Score(ref, patch, receivers, output, measured));
            EXPECT_EQ(measured.fallback, 0U);
            EXPECT_EQ(measured.acceptedBlocked + measured.rejectedVisible, 0U);
            EXPECT_LE(measured.error[2], 0.05f);
            EXPECT_LE(measured.leak[2], 0.01f);
            if (reduced)
            {
                reducedMs = patch.lightingMs;
                reducedRays = patch.segments;
            }
            else
            {
                referenceMs = patch.lightingMs;
                referenceRays = patch.segments;
            }
        }
        const auto& stats = measurements[1];
        DumpPatch(ref, captures[0], static_cast<uint32>(Rate::Reference));
        DumpPatch(ref, captures[1], static_cast<uint32>(Rate::Reduced));
        EXPECT_LT(reducedRays, referenceRays);
        RVX_CORE_INFO("G23 plane={} lamp={} reducedFirst={} referenceRays={} reducedRays={} "
                      "reference_ms={} reduced_ms={} lit={} dark={} error={} leak={}",
                      ref.plane, ref.light, reducedFirst, referenceRays, reducedRays, referenceMs,
                      reducedMs, stats.lit, stats.dark, stats.error[2], stats.leak[2]);
    }

    void CheckCacheInvalidation(ProbePatch& patch, ProbePatch::Revision rev,
                                const PatchSamples& receivers)
    {
        DirectionalProbeCache cache(patch);
        ASSERT_NO_FATAL_FAILURE(cache.Begin(rev, 1));
        ASSERT_NO_FATAL_FAILURE(cache.Update());
        ASSERT_FALSE(cache.Ready());
        // Avoid an ABA hit even if a caller accidentally reuses the lighting tag.
        ASSERT_NO_FATAL_FAILURE(patch.Illuminate(rev, {1.05f, 2.32f, -3.45f, 0}));
        ASSERT_FALSE(cache.Current());
        ASSERT_FALSE(cache.Ready());
        ASSERT_NO_FATAL_FAILURE(cache.Begin(rev, 1));
        for (uint32 i = 0; i < patch.Count(); i += DirectionalProbeCache::RVX_SITES_PER_SLICE)
            ASSERT_NO_FATAL_FAILURE(cache.Update());
        ASSERT_TRUE(cache.Ready());
        PatchSamples output{};
        double ms = 0;
        ASSERT_NO_FATAL_FAILURE(cache.Gather(DirectionalProbeCache::Experiment::Irradiance,
                                            receivers, output, ms));
        for (const auto& row : output)
            ASSERT_EQ(row[2], 0);
        ASSERT_NO_FATAL_FAILURE(patch.Illuminate(rev, {1.05f, 2.32f, -3.45f, 20}));
        ASSERT_FALSE(cache.Ready());
        ASSERT_NO_FATAL_FAILURE(cache.Gather(DirectionalProbeCache::Experiment::Irradiance,
                                            receivers, output, ms));
        for (const auto& row : output)
            ASSERT_LT(row[2], 0);
    }

    TEST(ProbeVisibilityValidation, HardwareRoomOcclusionAndNearWallPlacement)
    {
        std::vector<Position> vertices;
        std::array<Reference, RVX_CASE_COUNT> cases{};
        ASSERT_NO_FATAL_FAILURE(ReadRoom(vertices, cases));
        const auto roomSize = vertices.size();
        const auto receivers = MakeReceivers();
        ProbeDevice device;
        ASSERT_NO_FATAL_FAILURE(device.Initialize());
        ProbePatch patch(device);
        uint32 lit = 0, dark = 0, nearRows = 0;
        float32 naiveLeak = 0, clippedBias = 0;
        for (size_t i = 0; i < cases.size(); ++i)
        {
            const auto& ref = cases[i];
            SCOPED_TRACE(i);
            const ProbePatch::Revision rev{i / 2 + 1, i + 1};
            if (i % 2 == 0)
            {
                vertices.resize(roomSize);
                if (ref.plane >= 0)
                    AddDivider(vertices, ref.plane);
                ASSERT_NO_FATAL_FAILURE(device.SetGeometry(vertices));
                if (i == 0)
                    ASSERT_NO_FATAL_FAILURE(CheckFurniture(device));
                ASSERT_EQ(device.GeometryGeneration(), rev.geometry);
                // After replacing the TLAS, even an old request with exactly
                // the previous tags cannot reuse the prior lighting.
                if (i > 0)
                {
                    const ProbePatch::Revision previous{rev.geometry - 1, i};
                    PatchSamples stale{};
                    EXPECT_FALSE(patch.Ready(previous));
                    ASSERT_NO_FATAL_FAILURE(patch.Gather(previous, receivers, stale));
                    for (const auto& sample : stale)
                        EXPECT_EQ(ProbePatch::Resolve(sample, 0.125f), 0.125f);
                }
                ASSERT_NO_FATAL_FAILURE(patch.Place());
            }
            else
            {
                ASSERT_EQ(ref.plane, cases[i - 1].plane);
                EXPECT_TRUE(patch.Ready({rev.geometry, i}));
            }
            Measurements stats;
            ASSERT_NO_FATAL_FAILURE(CheckCase(patch, ref, rev, receivers, stats));
            for (uint32 strata : {1u, 2u})
                ASSERT_NO_FATAL_FAILURE(CompareCache(patch, ref, rev, receivers, strata));
            ASSERT_NO_FATAL_FAILURE(CompareBudget(patch, ref, rev, receivers, i % 4 == 1 || i % 4 == 2));
            if (i == 0)
                ASSERT_NO_FATAL_FAILURE(CheckCacheInvalidation(patch, rev, receivers));
            lit += stats.lit;
            dark += stats.dark;
            nearRows += stats.nearRows;
            naiveLeak = std::max(naiveLeak, stats.leak[0]);
            clippedBias = std::max(clippedBias, stats.error[1]);
        }
        EXPECT_EQ(lit, 6035U);
        EXPECT_EQ(dark, 2635U);
        EXPECT_GT(nearRows, 0U);
        EXPECT_GT(naiveLeak, 0.7f);
        EXPECT_GT(clippedBias, 0.15f);

        // An enclosed receiver with neither ordinary endpoint in its cell
        // must request fallback, even if the previous revision was lit.
        vertices.resize(roomSize);
        AddDivider(vertices, 1.015f);
        AddDivider(vertices, 1.085f);
        ASSERT_NO_FATAL_FAILURE(device.SetGeometry(vertices));
        ASSERT_NO_FATAL_FAILURE(patch.Place());
        ASSERT_NO_FATAL_FAILURE(patch.Illuminate({16, 31}, {1.05f, 2.32f, -3.45f, 20}));
        PatchSamples enclosed{};
        ASSERT_NO_FATAL_FAILURE(patch.Gather({16, 31}, receivers, enclosed));
        uint32 unsupported = 0;
        for (size_t i = 0; i < receivers.size(); ++i)
        {
            const float32 x = receivers[i][0];
            const bool inside = x > 1.015f && x < 1.085f;
            EXPECT_EQ(enclosed[i][2] < 0, inside);
            EXPECT_EQ(ProbePatch::Resolve(enclosed[i], 0.125f), inside ? 0.125f : 0.0f);
            unsupported += enclosed[i][2] < 0;
        }
        EXPECT_EQ(unsupported, 153U);
        RVX_CORE_INFO("G21 enclosed fallback={} supportedBlack={}", unsupported, enclosed.size() - unsupported);
        // Interrupt a partially populated cache with a real geometry change.
        DirectionalProbeCache partial(patch);
        ASSERT_NO_FATAL_FAILURE(partial.Begin({16, 31}, 2));
        ASSERT_NO_FATAL_FAILURE(partial.Update());
        ASSERT_TRUE(partial.Current());
        ASSERT_FALSE(partial.Ready());
        vertices.resize(roomSize);
        ASSERT_NO_FATAL_FAILURE(device.SetGeometry(vertices));
        EXPECT_FALSE(partial.Current());
        double staleMs = 0;
        ASSERT_NO_FATAL_FAILURE(partial.Gather(DirectionalProbeCache::Experiment::Moments,
                                               receivers, enclosed, staleMs));
        EXPECT_TRUE(std::all_of(enclosed.begin(), enclosed.end(), [](auto row) { return row[2] < 0; }));
        ASSERT_NO_FATAL_FAILURE(patch.Place());
        Measurements restored;
        ASSERT_NO_FATAL_FAILURE(CheckCase(patch, cases.front(), {17, 32}, receivers, restored));
        ASSERT_NO_FATAL_FAILURE(RunExtendedProbes(device, vertices));
        ASSERT_NO_FATAL_FAILURE(device.Validate());
    }
}
}
