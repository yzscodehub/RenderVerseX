#include "ExtendedProbes.h"

#include "Core/Log.h"
#include "ProbeHistory.h"
#include "ResidentTrial.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <span>
#include <vector>

namespace RVX::Test
{
namespace
{
    using Position = std::array<float32, 3>;
    using Rate = ProbePatch::Integration;
    constexpr size_t RVX_SHAPES = 19;
    enum class Blocker : uint32 { Shelf = 1, Oblique, Screen };

    struct Case
    {
        Blocker kind;
        float32 p;
        float32 q;
        float32 lamp;
        float32 clear;
        float32 drift;
        std::array<float32, RVX_POINTS> truth;
    };
    static_assert(sizeof(Case) == 295 * 4);
    using Cases = std::array<Case, RVX_SHAPES * 2>;

    void Load(Cases& cases)
    {
        std::ifstream file(RVX_PROBE_EXTRA, std::ios::binary);
        std::array<uint32, 3> header{};
        ASSERT_TRUE(file.read(reinterpret_cast<char*>(header.data()), sizeof(header)));
        ASSERT_EQ(header[0], 0x31453247u); // G2E1
        ASSERT_EQ(header[1], cases.size());
        ASSERT_EQ(header[2], RVX_POINTS);
        ASSERT_TRUE(file.read(reinterpret_cast<char*>(cases.data()), sizeof(cases)));
        ASSERT_EQ(file.peek(), std::char_traits<char>::eof());
        for (size_t i = 0; i < cases.size(); ++i)
        {
            const auto& sample = cases[i];
            ASSERT_EQ(sample.kind, i < 8 ? Blocker::Shelf : i < 16 ? Blocker::Oblique : Blocker::Screen);
            ASSERT_TRUE(std::isfinite(sample.p) && std::isfinite(sample.q));
            ASSERT_EQ(sample.p, cases[i & ~size_t{1}].p);
            ASSERT_EQ(sample.q, cases[i & ~size_t{1}].q);
            ASSERT_EQ(sample.lamp, i % 2 ? 2.05f : 1.05f);
            ASSERT_TRUE(sample.clear > 0 && std::isfinite(sample.clear));
            ASSERT_TRUE(sample.drift >= 0 && sample.drift <= 2e-6f);
            for (auto value : sample.truth)
                ASSERT_TRUE(value >= 0 && std::isfinite(value));
        }
    }

    void SetBlocker(ProbeDevice& device, std::span<const Position> room, const Case& sample)
    {
        const float32 back = -ProbePatch::RVX_ROOM_DEPTH;
        const float32 top = ProbePatch::RVX_CEILING;
        const float32 p = sample.p, q = sample.q;
        std::vector<Position> scene(room.begin(), room.end());
        const auto quad = [&](Position a, Position b, Position c, Position d) {
            scene.insert(scene.end(), {a, b, c, a, c, d});
        };
        if (sample.kind == Blocker::Shelf)
        {
            quad({0, p, back}, {5.123f, p, back}, {5.123f, p, back + q}, {0, p, back + q});
        }
        else if (sample.kind == Blocker::Oblique)
        {
            const float32 a = p + q * (back + 3.03f);
            const float32 b = p + q * 3.03f;
            quad({a, 0, back}, {a, top, back}, {b, top, 0}, {b, 0, 0});
        }
        else
        {
            quad({p - q, 0, -3.31f}, {p - q, top, -3.31f},
                 {p + q, top, -3.31f}, {p + q, 0, -3.31f});
        }
        ASSERT_NO_FATAL_FAILURE(device.SetGeometry(scene));
    }

    struct Score
    {
        uint32 lit = 0;
        uint32 dark = 0;
        uint32 unsupported = 0;
        uint32 outside = 0;
        float32 maxRelative = 0;
        float32 maxLeak = 0;
        float32 maxAbsolute = 0;
        double absolute = 0;

        void Add(float32 actual, float32 expected, float32 clear)
        {
            ASSERT_TRUE(std::isfinite(actual));
            if (actual < 0)
            {
                ++unsupported;
                return;
            }
            const float32 delta = std::abs(actual - expected);
            maxAbsolute = std::max(maxAbsolute, delta / clear);
            absolute += delta / clear;
            if (expected > 0)
            {
                ++lit;
                maxRelative = std::max(maxRelative, delta / expected);
                outside += delta > 0.05f * expected;
            }
            else
            {
                ++dark;
                maxLeak = std::max(maxLeak, actual / clear);
                outside += actual > 0.01f * clear;
            }
        }
    };

    void Report(const Case& sample, const char* method, const Score& score,
                uint32 rays, double updateMs, double gatherMs)
    {
        ASSERT_EQ(score.lit + score.dark + score.unsupported, RVX_POINTS);
        const uint32 supported = score.lit + score.dark;
        RVX_CORE_INFO("G23X kind={} p={} q={} lamp={} method={} rays={} update_ms={} gather_ms={} "
                      "lit={} dark={} unsupported={} outside={} error={} leak={} maxClear={} meanClear={}",
                      static_cast<uint32>(sample.kind), sample.p, sample.q, sample.lamp, method, rays,
                      updateMs, gatherMs, score.lit, score.dark, score.unsupported, score.outside,
                      score.lit ? score.maxRelative : -1, score.dark ? score.maxLeak : -1,
                      supported ? score.maxAbsolute : -1, supported ? score.absolute / supported : -1);
    }


    ProbeHistory::Snapshot MakeFallback(const Samples& receivers)
    {
        Samples fallback = receivers;
        for (auto& site : fallback)
            site[3] = 0.125f;
        return std::make_shared<const Samples>(fallback);
    }

    // A real GPU dispatch is fenced before every offer. The presentation
    // disposition is an injected test signal, not a desktop Present.
    void CheckTemporal(ProbePatch& patch, const Samples& receivers, const Case& sample,
                       const AdaptivePatch& cold)
    {
        ProbeHistory history(patch, receivers);
        const ProbeTarget target{patch.Device().GeometryGeneration(), 1, 1,
                                 {sample.lamp, 2.32f, -3.45f, 20}};
        const auto fallback = MakeFallback(receivers);
        constexpr size_t budget = ProbeHistory::RVX_BUDGET;
        const size_t slices = (cold.Evaluations() + budget - 1) / budget;
        size_t peakSites = 0;
        uint32 peakRays = 0;
        double peakMs = 0;
        for (size_t tick = 1; tick <= slices; ++tick)
        {
            history.Select(target);
            const auto before = history.Evaluations();
            const auto rays = history.Rays();
            const double beforeMs = history.GpuMs();
            ASSERT_NO_FATAL_FAILURE(history.Advance(tick, 500 + tick));
            ASSERT_EQ(history.Evaluations(), std::min(tick * budget, cold.Evaluations()));
            peakSites = std::max(peakSites, history.Evaluations() - before);
            peakRays = std::max(peakRays, history.Rays() - rays);
            peakMs = std::max(peakMs, history.GpuMs() - beforeMs);
            ASSERT_EQ(history.Read(fallback), fallback);
            ASSERT_EQ(history.Offer().has_value(), tick == slices);
        }
        ASSERT_LE(peakSites, budget);
        ASSERT_EQ(history.Rays(), cold.Rays());
        ASSERT_TRUE(history.Resolve(*history.Offer(), true, RHIPresentResult::Presented));
        ASSERT_EQ(*history.Read(fallback), cold.Values());
        const auto completed = history.Evaluations();
        for (uint64 stable = 1; stable <= 3; ++stable)
        {
            history.Select(target);
            ASSERT_NO_FATAL_FAILURE(history.Advance(slices + stable, 500 + slices + stable));
            ASSERT_EQ(history.Evaluations(), completed);
            ASSERT_EQ(*history.Read(fallback), cold.Values());
            ASSERT_FALSE(history.Offer());
        }
        RVX_CORE_INFO("G24 kind={} p={} q={} lamp={} ticks={} fallbackTicks={} evaluated={} "
                      "peakSites={} peakRays={} gpu_ms={} peak_ms={} stableTicks=3",
                      static_cast<uint32>(sample.kind), sample.p, sample.q, sample.lamp, slices,
                      slices - 1, completed, peakSites, peakRays, history.GpuMs(), peakMs);
    }

    void CheckDispositions(ProbePatch& patch, const Samples& receivers)
    {
        const auto fallback = MakeFallback(receivers);
        ProbeHistory history(patch, receivers);
        ProbeTarget request{patch.Device().GeometryGeneration(), 10, 1,
                            {1.05f, 2.32f, -3.45f, 20}};
        uint64 tick = 0;
        const auto advance = [&] {
            ++tick;
            ASSERT_NO_FATAL_FAILURE(history.Advance(tick, tick + 1000));
        };
        const auto prepare = [&] {
            history.Select(request);
            for (size_t i = 0; !history.Offer() && i < 10; ++i)
                ASSERT_NO_FATAL_FAILURE(advance());
            ASSERT_TRUE(history.Offer());
            ASSERT_EQ(history.Read(fallback), fallback);
        };

        ASSERT_NO_FATAL_FAILURE(prepare());
        const auto first = *history.Offer();
        ProbeHistory other(patch, receivers);
        other.Select(request);
        for (uint64 i = 1; i <= tick; ++i)
            ASSERT_NO_FATAL_FAILURE(other.Advance(i, i + 1000));
        ASSERT_TRUE(other.Offer());
        ASSERT_EQ(other.Offer()->sequence, first.sequence);
        EXPECT_FALSE(history.Resolve(*other.Offer(), true, RHIPresentResult::Presented));
        EXPECT_FALSE(history.Resolve({first.attempt, first.sequence + 1}, true, RHIPresentResult::Presented));
        ASSERT_TRUE(history.Offer());
        EXPECT_FALSE(history.Resolve(first, true, RHIPresentResult::NotPresented));
        EXPECT_FALSE(history.Resolve(first, true, RHIPresentResult::Presented));
        const uint32 fullRays = history.Rays();
        for (const auto result : {RHIPresentResult::OutOfDate, RHIPresentResult::Failed,
                                  RHIPresentResult::Presented})
        {
            ASSERT_NO_FATAL_FAILURE(advance());
            ASSERT_TRUE(history.Offer());
            EXPECT_FALSE(history.Resolve(*history.Offer(), result != RHIPresentResult::Presented, result));
            ASSERT_EQ(history.Read(fallback), fallback);
            EXPECT_EQ(history.Rays(), fullRays);
        }
        ASSERT_NO_FATAL_FAILURE(advance());
        ASSERT_TRUE(history.Offer());
        const auto last = *history.Offer();
        ASSERT_NO_FATAL_FAILURE(advance());
        ASSERT_NO_FATAL_FAILURE(advance());
        ASSERT_EQ(history.Offer(), last);
        ASSERT_EQ(history.Read(fallback), fallback);
        ASSERT_TRUE(history.Resolve(last, true, RHIPresentResult::PresentedSuboptimal));
        EXPECT_FALSE(history.Resolve(last, true, RHIPresentResult::Presented));
        const auto original = history.Read(fallback);
        ASSERT_NE(original, fallback);
        const auto held = *original;

        // A-B-A with the same caller tags cannot restore an earlier attempt.
        request.lamp[0] = 2.05f;
        history.Select(request);
        ASSERT_EQ(history.Read(fallback), fallback);
        ASSERT_NO_FATAL_FAILURE(advance());
        EXPECT_EQ(history.Evaluations(), ProbeHistory::RVX_BUDGET);
        request.lamp[0] = 1.05f;
        history.Select(request);
        ASSERT_NO_FATAL_FAILURE(history.Advance(tick, tick + 1001));
        EXPECT_EQ(history.Evaluations(), 0U);
        ASSERT_NO_FATAL_FAILURE(prepare());
        ASSERT_NE(history.Offer()->attempt, first.attempt);
        EXPECT_FALSE(history.Resolve({first.attempt, history.Offer()->sequence}, true, RHIPresentResult::Presented));
        const auto beforeCut = *history.Offer();
        ++request.viewEpoch;
        history.Select(request);
        EXPECT_FALSE(history.Resolve(beforeCut, true, RHIPresentResult::Presented));
        ASSERT_NO_FATAL_FAILURE(prepare());
        ASSERT_TRUE(history.Resolve(*history.Offer(), true, RHIPresentResult::Presented));
        EXPECT_EQ(*history.Read(fallback), held);
        EXPECT_EQ(*original, held);

        for (float32 position : {2.05f, 1.05f})
        {
            request.lamp[0] = position;
            ++request.lighting;
            history.Select(request);
            ASSERT_EQ(history.Read(fallback), fallback);
            const auto previousTick = tick;
            ASSERT_NO_FATAL_FAILURE(prepare());
            ASSERT_GT(tick, previousTick + 1);
            ASSERT_TRUE(history.Resolve(*history.Offer(), true, RHIPresentResult::Presented));
            AdaptivePatch fresh;
            fresh.Begin(receivers);
            ASSERT_NO_FATAL_FAILURE(fresh.Update(patch, request.lamp, RVX_POINTS));
            ASSERT_EQ(*history.Read(fallback), fresh.Values());
            EXPECT_EQ(*original, held);
        }

        for (float32 power : {0.0f, 40.0f, 20.0f})
        {
            request.lamp[3] = power;
            const auto previousTick = tick;
            const auto rays = history.Rays();
            ASSERT_NO_FATAL_FAILURE(prepare());
            ASSERT_EQ(tick, previousTick + 1);
            ASSERT_EQ(history.Rays(), rays);
            ASSERT_TRUE(history.Resolve(*history.Offer(), true, RHIPresentResult::Presented));
            const auto values = history.Read(fallback);
            ASSERT_NE(values, fallback);
            AdaptivePatch fresh;
            fresh.Begin(receivers);
            ASSERT_NO_FATAL_FAILURE(fresh.Update(patch, request.lamp, RVX_POINTS));
            ASSERT_TRUE(fresh.Complete());
            ASSERT_EQ(*values, fresh.Values());
            EXPECT_EQ(*original, held);
            RVX_CORE_INFO("G24Power power={} reusedRays={} coldRays={} cold_ms={}",
                          power, history.Rays() - rays, fresh.Rays(), fresh.GpuMs());
        }
    }

    void CheckMotion(ProbeDevice& device, std::span<const Position> room,
                     const Cases& cases, const Samples& receivers)
    {
        ProbePatch patch(device);
        ProbeHistory history(patch, receivers);
        const auto fallback = MakeFallback(receivers);
        uint64 tick = 0;
        constexpr size_t firstScreen = 16;
        constexpr size_t poses = 9;
        ProbeTarget target{0, 1, 1, {1.05f, 2.32f, -3.45f, 20}};
        for (size_t i = 0; i < poses; ++i)
        {
            const auto& ref = cases[firstScreen + 2 * i];
            ASSERT_EQ(ref.kind, Blocker::Screen);
            ASSERT_NO_FATAL_FAILURE(SetBlocker(device, room, ref));
            ASSERT_EQ(history.Read(fallback), fallback);
            target.geometry = device.GeometryGeneration();
            history.Select(target);
            ++tick;
            ASSERT_NO_FATAL_FAILURE(history.Advance(tick, tick));
            EXPECT_EQ(history.Evaluations(), ProbeHistory::RVX_BUDGET);
            EXPECT_FALSE(history.Offer());
            EXPECT_EQ(history.Read(fallback), fallback);
        }
        while (!history.Offer() && tick < poses + 9)
        {
            ++tick;
            ASSERT_NO_FATAL_FAILURE(history.Advance(tick, tick));
            ASSERT_EQ(history.Read(fallback), fallback);
        }
        ASSERT_TRUE(history.Offer());
        ASSERT_TRUE(history.Resolve(*history.Offer(), true, RHIPresentResult::Presented));
        const Case& finalPose = cases[firstScreen + 2 * (poses - 1)];
        const auto published = history.Read(fallback);
        ASSERT_NE(published, fallback);
        const auto& values = *published;
        Score score;
        for (size_t i = 0; i < values.size(); ++i)
            ASSERT_NO_FATAL_FAILURE(score.Add(values[i][3], finalPose.truth[i], finalPose.clear));
        EXPECT_EQ(score.outside + score.unsupported, 0U);
        ASSERT_NO_FATAL_FAILURE(device.SetGeometry(room));
        EXPECT_EQ(history.Read(fallback), fallback);
        EXPECT_FALSE(history.Offer());
        RVX_CORE_INFO("G24Motion poses={} stableTicks={} error={} leak={}",
                      poses, tick - poses + 1, score.maxRelative, score.maxLeak);
    }

    // A/B the same adaptive work. Wall time includes the synchronous fence,
    // readback, validation and CPU reconstruction. Do not add it to GPU time.
    void CheckReduction(ProbePatch& patch, const Case& sample, const Samples& receivers,
                        const AdaptivePatch& cold, bool gpuFirst)
    {
        const ProbeWord lamp{sample.lamp, 2.32f, -3.45f, 20};
        std::array<AdaptivePatch, 2> runs;
        std::array<double, 2> wallMs{};
        for (int pass = 0; pass < 2; ++pass)
        {
            const bool reduced = (pass == 0) == gpuFirst;
            auto& run = runs[reduced];
            const auto begin = std::chrono::steady_clock::now();
            run.Begin(receivers);
            ASSERT_NO_FATAL_FAILURE(run.Update(patch, lamp, RVX_POINTS, reduced));
            wallMs[reduced] = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - begin).count();
            ASSERT_TRUE(run.Complete());
            ASSERT_EQ(run.Evaluations(), cold.Evaluations());
            ASSERT_EQ(run.EvaluatedSites(), cold.EvaluatedSites());
            ASSERT_EQ(run.Rays(), cold.Rays());
        }
        ASSERT_EQ(runs[0].Values(), cold.Values());
        float32 worst = 0;
        Score quality;
        for (size_t i = 0; i < RVX_POINTS; ++i)
        {
            const auto a = cold.Values()[i][3];
            const auto b = runs[1].Values()[i][3];
            ASSERT_NO_FATAL_FAILURE(quality.Add(b, sample.truth[i], sample.clear));
            if (a == 0)
                ASSERT_EQ(b, 0);
            else
                worst = std::max(worst, std::abs(b / a - 1));
        }
        ASSERT_LE(worst, 1e-5f);
        ASSERT_EQ(quality.outside + quality.unsupported, 0U);
        RVX_CORE_INFO("G25Reduce kind={} p={} q={} lamp={} gpuFirst={} sites={} rays={} "
                      "before_ms={} after_ms={} cpuWall_ms={} gpuWall_ms={} worst={} error={} leak={}",
                      static_cast<uint32>(sample.kind), sample.p, sample.q, sample.lamp, gpuFirst,
                      cold.Evaluations(), cold.Rays(), runs[0].GpuMs(), runs[1].GpuMs(),
                      wallMs[0], wallMs[1], worst, quality.maxRelative, quality.maxLeak);
    }

    void Compare(ProbePatch& patch, const Case& sample, const Samples& receivers, uint64 lighting, bool adaptiveFirst, ResidentTrial& resident)
    {
        const ProbeWord lamp{sample.lamp, 2.32f, -3.45f, 20};
        const ProbePatch::Revision rev{patch.Device().GeometryGeneration(), lighting};
        for (auto rate : {Rate::Reduced, Rate::Reference, Rate::Dense})
        {
            ASSERT_NO_FATAL_FAILURE(patch.Illuminate(rev, lamp, rate));
            Samples output{};
            ASSERT_NO_FATAL_FAILURE(patch.Gather(rev, receivers, output));
            Score score;
            for (size_t i = 0; i < receivers.size(); ++i)
                ASSERT_NO_FATAL_FAILURE(score.Add(output[i][2], sample.truth[i], sample.clear));
            const auto* name = rate == Rate::Reduced ? "patch8" : rate == Rate::Reference ? "patch32" : "patch128";
            ASSERT_NO_FATAL_FAILURE(Report(sample, name, score, patch.segments, patch.lightingMs, patch.gatherMs));
        }

        // Isolate integration error by evaluating at receivers, with no interpolation.
        Samples direct = receivers;
        uint32 rays = 0;
        double gpuMs = 0;
        ASSERT_NO_FATAL_FAILURE(patch.Integrate(direct, lamp, Rate::Dense, rays, gpuMs));
        Score score;
        for (size_t i = 0; i < direct.size(); ++i)
            ASSERT_NO_FATAL_FAILURE(score.Add(direct[i][3], sample.truth[i], sample.clear));
        ASSERT_NO_FATAL_FAILURE(Report(sample, "direct128", score, rays, gpuMs, 0));
        EXPECT_EQ(score.unsupported, 0U);
        EXPECT_LE(score.maxLeak, 0.01f);

        // Alternate order without changing the input, evaluation or scoring.
        AdaptivePatch candidate;
        Samples evaluated = receivers;
        candidate.Begin(receivers);
        for (int pass = 0; pass < 2; ++pass)
        {
            if ((pass == 0) == adaptiveFirst)
            {
                ASSERT_NO_FATAL_FAILURE(candidate.Update(patch, lamp, RVX_POINTS));
                ASSERT_TRUE(candidate.Complete());
            }
            else
                ASSERT_NO_FATAL_FAILURE(Tiled(patch, lamp, evaluated, rays, gpuMs));
        }
        Score tiled, adaptive;
        for (size_t i = 0; i < receivers.size(); ++i)
        {
            ASSERT_NO_FATAL_FAILURE(tiled.Add(evaluated[i][3], sample.truth[i], sample.clear));
            ASSERT_NO_FATAL_FAILURE(adaptive.Add(candidate.Values()[i][3], sample.truth[i], sample.clear));
        }
        ASSERT_NO_FATAL_FAILURE(Report(sample, "tiled", tiled, rays, gpuMs, 0));
        ASSERT_NO_FATAL_FAILURE(Report(sample, "adaptive", adaptive, candidate.Rays(), candidate.GpuMs(), 0));
        EXPECT_EQ(tiled.outside, 0U);
        EXPECT_EQ(tiled.unsupported, 0U);
        if (sample.kind == Blocker::Screen && sample.p == 1.04f && sample.lamp == 1.05f)
        {
            const auto at = [&](size_t x, size_t z) { return evaluated[x * 17 + z][3]; };
            const float32 corners = (at(4, 0) + at(8, 0) + at(4, 4) + at(8, 4)) * 0.25f;
            const auto [low, high] = std::minmax({at(4, 0), at(8, 0), at(4, 4), at(8, 4)});
            ASSERT_LE(high, 1.25f * low);
            ASSERT_GT(at(6, 2), 0);
            EXPECT_GT(std::abs(corners / at(6, 2) - 1.0f), 0.05f);
        }
        EXPECT_EQ(adaptive.outside, 0U);
        EXPECT_EQ(adaptive.unsupported, 0U);
        EXPECT_GT(candidate.Rays(), 0U);
        EXPECT_LE(candidate.Rays(), rays);
        ASSERT_NO_FATAL_FAILURE(CheckTemporal(patch, receivers, sample, candidate));
        ASSERT_NO_FATAL_FAILURE(CheckReduction(patch, sample, receivers, candidate, adaptiveFirst));
        ASSERT_NO_FATAL_FAILURE(resident.Compare(lamp, candidate));
        RVX_CORE_INFO("G23Sites kind={} p={} lamp={} evaluated={} adaptiveFirst={}",
                      static_cast<uint32>(sample.kind), sample.p, sample.lamp, candidate.Evaluations(),
                      adaptiveFirst);
    }
}

void RunExtendedProbes(ProbeDevice& device, std::span<const Position> room)
{
    Cases cases{};
    ASSERT_NO_FATAL_FAILURE(Load(cases));
    Samples receivers{};
    size_t index = 0;
    for (int x = -8; x <= 8; ++x)
        for (int z = -8; z <= 8; ++z)
            receivers[index++] = {1.05f + x * 0.0075f, ProbePatch::RVX_CEILING - 0.0001f,
                                  -3.03f + z * 0.0075f, 0};

    char flag[2]{};
    size_t length = 0;
    ASSERT_EQ(getenv_s(&length, flag, sizeof(flag), "RVX_PROBE_REVERSE"), 0);
    const bool reverse = length == 2 && flag[0] == '1';
    ProbePatch patch(device);
    ResidentTrial resident(device);
    ASSERT_NO_FATAL_FAILURE(resident.Initialize(receivers, reverse));
    for (size_t i = 0; i < cases.size(); ++i)
    {
        SCOPED_TRACE(i);
        if (i % 2 == 0)
        {
            ASSERT_NO_FATAL_FAILURE(SetBlocker(device, room, cases[i]));
            ASSERT_NO_FATAL_FAILURE(patch.Place());
        }
        ASSERT_NO_FATAL_FAILURE(Compare(patch, cases[i], receivers, i + 1, reverse != (i % 2 == 1), resident));
        if (i == 0)
            ASSERT_NO_FATAL_FAILURE(CheckDispositions(patch, receivers));
    }
    ASSERT_NO_FATAL_FAILURE(resident.Finish());
    ASSERT_NO_FATAL_FAILURE(CheckMotion(device, room, cases, receivers));
}
}
