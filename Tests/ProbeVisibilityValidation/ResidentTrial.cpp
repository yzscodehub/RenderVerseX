#include "ResidentTrial.h"

#include "Context/RenderContextInternal.h"
#include "Core/Log.h"
#include "Render/Graph/RenderGraphCompiler.h"
#include "Render/Graph/RenderGraphExecutor.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>

namespace RVX::Test
{
    namespace
    {
        constexpr float32 RVX_PROBE_FALLBACK = 0.125f;
        struct CopyData { RGBufferHandle source, target; };
    }

    void ResidentTrial::Initialize(const Samples& receivers, bool reverse)
    {
        m_reverse = reverse;
        m_receivers = receivers;
        ASSERT_NO_FATAL_FAILURE(m_host.OpenSurface());
        auto& context = m_host.Context();
        ASSERT_NO_FATAL_FAILURE(m_display.Initialize(context));
        m_tracker = RenderContextInternalAccess::GetSubmissionTracker(context);
        ASSERT_NE(m_tracker, nullptr);
        m_cache = std::make_unique<ResidentProbeCache>(*context.GetDevice(), *m_tracker,
                                                       m_host.Kernels(), receivers);
        ASSERT_TRUE(m_timing.Initialize(*context.GetDevice(), 8192));
        m_target.world = 1;
        m_target.viewEpoch = 1;
        m_target.surface = context.GetSurface().generation;
    }

    // Only this independent test consumer reads a full field. The cache
    // polls a status word after classification and after any refinement.
    void ResidentTrial::AddReadback(RenderGraph& graph, RGBufferHandle source, Readback& readback)
    {
        RHIBufferDesc desc;
        desc.size = sizeof(Samples);
        desc.usage = RHIBufferUsage::CopyDst;
        desc.memoryType = RHIMemoryType::Readback;
        readback.buffer = m_host.Context().GetDevice()->CreateBuffer(desc);
        ASSERT_TRUE(readback.buffer);
        const auto target = graph.ImportBuffer(readback.buffer, RHIResourceState::CopyDest);
        graph.SetExportState(target, RHIResourceState::CopyDest);
        graph.AddPass<CopyData>("ProbeValidationReadback", RenderGraphPassType::Copy,
            [source, target](RenderGraphBuilder& b, CopyData& data)
            {
                data.source = b.Read(source, RHIResourceState::CopySource);
                data.target = b.Write(target, RHIResourceState::CopyDest);
            },
            [](const CopyData& d, RenderGraphPassContext& pass)
            {
                auto* from = pass.GetBuffer(d.source);
                auto* to = pass.GetBuffer(d.target);
                if (!from || !to)
                {
                    pass.MarkExecutionFailed("Probe comparison lost a buffer");
                    return;
                }
                pass.Commands().CopyBuffer(from, to, 0, 0, sizeof(Samples));
            });
    }

    void ResidentTrial::Submit(Frame& frame, Check check, const AdaptivePatch& reference)
    {
        auto& context = m_host.Context();
        auto* device = context.GetDevice();
        ASSERT_TRUE(context.BeginFrame());
        RenderGraph graph;
        ResidentProbeScene scene{m_host.Tlas(), {m_host.Blas()}, {}};
        ASSERT_TRUE(scene.tlas && scene.tlas->GetStorageBuffer());
        const auto access = MakeRHIBufferAccessSnapshot(
            RHIResourceState::AccelerationStructureRead, RHIShaderStage::AllRayTracing);
        scene.storage = graph.ImportBuffer(RHIBufferRef(scene.tlas->GetStorageBuffer()), access);
        graph.SetExportAccess(scene.storage, access.uniformAccess);

        const auto work = m_cache->Record(graph, ++m_sequence, m_target, scene, RVX_PROBE_FALLBACK);
        ASSERT_TRUE(work);
        ASSERT_FALSE(m_cache->Record(graph, m_sequence, m_target, scene, RVX_PROBE_FALLBACK));
        frame.ticket = work->ticket;
        frame.history = work->usesHistory;
        frame.validation = work->validation;
        frame.speculative = work->speculative;
        frame.count = work->count;
        ASSERT_LE(work->count, ResidentProbeCache::RVX_SLICE);
        ASSERT_NO_FATAL_FAILURE(m_display.Record(graph, context, work->output));
        const bool fallback = check == Check::Fallback || check == Check::Motion;
        const bool read = fallback || (check == Check::Published && frame.history);
        if (read)
        {
            ASSERT_EQ(work->count, check == Check::Motion ? 32u : 0u);
            auto& checkData = m_checks.emplace_back();
            checkData.expected = reference.Values();
            checkData.evaluated = reference.EvaluatedSites();
            checkData.rays = reference.Rays();
            checkData.siteRays = reference.RaysBySite();
            checkData.scale = m_target.power / 20;
            checkData.fallback = fallback;
            ASSERT_EQ(checkData.fallback, !work->usesHistory);
            ASSERT_NO_FATAL_FAILURE(AddReadback(graph, work->output, checkData));
        }

        if (m_measure)
            ASSERT_TRUE(m_timing.Retain(graph));
        RenderGraphCompileOptions options;
        options.queuePolicy = RGQueuePolicy::GraphicsOnly;
        options.capabilities = device->GetCapabilities();
        options.hasCapabilitySnapshot = true;
        auto plan = RenderGraphCompiler{}.Compile(graph, options);
        for (const auto& issue : graph.GetCompileDiagnostics())
            RVX_CORE_INFO("Probe graph diagnostic {}", issue);
        ASSERT_TRUE(plan);
        RenderGraphExecutionEnvironment env;
        env.device = device;
        env.graphicsContext = context.GetGraphicsContext();
        if (m_measure)
            ASSERT_TRUE(m_timing.Begin(*env.graphicsContext));
        auto execution = RenderGraphExecutor{}.Prepare(plan, env);
        // Close native recording while execution still owns the resources
        // referenced by deferred barriers, including on a failed assertion.
        if (!execution || !context.AdoptRenderGraphExecution(std::move(execution)))
        {
            EXPECT_TRUE(context.AbortFrame());
            FAIL() << "Could not retain the recorded probe graph";
        }
        if (m_measure)
            ASSERT_TRUE(m_timing.End(*env.graphicsContext));
        const auto outcomes = graph.GetPassOutcomes();
        if (!m_trial)
            ASSERT_EQ(work->validation, work->count && work->first + work->count == RVX_POINTS);
        ASSERT_EQ(work->direct, frame.history && m_target.power == 20);
        const uint32 passes = work->direct ? 1U : (work->count ? 5U : 2U);
        ASSERT_EQ(outcomes.size(), passes + unsigned(read) + unsigned(work->validation) +
                                   (work->classification ? 2U : 0U));
        if (work->direct && !m_trial)
            ++m_direct;
        for (const auto& pass : outcomes)
        {
            ASSERT_TRUE(pass.executedLastRun && !pass.culled &&
                        pass.semanticExecutionSucceededLastRun)
                << pass.name << " " << pass.semanticExecutionDiagnostic;
        }
        ASSERT_TRUE(m_cache->Recorded(graph, work->ticket));
        frame.point = context.EndFrame();
        ASSERT_NE(frame.point.value, 0U);
        ASSERT_TRUE(m_cache->Submitted(graph, work->ticket, frame.point));
        ASSERT_FALSE(m_cache->Submitted(graph, work->ticket, frame.point));
        constexpr uint64 scratch = (32 * 1024 + 33) * sizeof(ProbeWord);
        if (!m_trial)
            ASSERT_EQ(m_cache->ScratchBytes(), m_cache->Scheduled() == RVX_POINTS ? 0u : scratch);
        if (frame.history)
            ASSERT_EQ(m_cache->ScratchBytes(), 0U);
        if (read)
            m_checks.back().point = frame.point;
        if (!m_trial && m_tracker->Query(frame.point) == GPUCompletionStatus::Pending)
            ++m_pending;
        frame.result = context.PresentForFrame(m_sequence);
        frame.presented = Clock::now();
        ASSERT_TRUE(IsRHIPresentAccepted(frame.result));
        if (m_trial)
            return;
        if (work->count)
            ++m_updates;
        if (!frame.history)
            ++m_fallback;
    }

    void ResidentTrial::ExpectPublished(const AdaptivePatch& reference)
    {
        // Render normal frames while the terminal point is pending. There is
        // no CPU fence wait here, aside from normal RenderContext slot pacing.
        for (uint32 i = 0; i != 8; ++i)
        {
            Frame frame;
            ASSERT_NO_FATAL_FAILURE(Submit(frame, Check::Published, reference));
            ASSERT_EQ(frame.count, 0U);
            if (frame.history)
                return;
        }
        FAIL() << "No resident result became consumable";
    }

    void ResidentTrial::CheckAbort()
    {
        auto& context = m_host.Context();
        auto& device = *context.GetDevice();
        RenderGraph graph;
        ResidentProbeScene scene{m_host.Tlas(), {m_host.Blas()}, {}};
        const auto access = MakeRHIBufferAccessSnapshot(
            RHIResourceState::AccelerationStructureRead, RHIShaderStage::AllRayTracing);
        scene.storage = graph.ImportBuffer(RHIBufferRef(scene.tlas->GetStorageBuffer()), access);
        graph.SetExportAccess(scene.storage, access.uniformAccess);
        const auto work = m_cache->Record(graph, ++m_sequence, m_target, scene, RVX_PROBE_FALLBACK);
        ASSERT_TRUE(work);
        graph.SetExportState(work->output, RHIResourceState::ShaderResource);
        RenderGraphCompileOptions options;
        options.capabilities = device.GetCapabilities();
        options.hasCapabilitySnapshot = true;
        auto plan = RenderGraphCompiler{}.Compile(graph, options);
        ASSERT_TRUE(plan);
        ASSERT_TRUE(context.BeginFrame());
        auto execution = RenderGraphExecutor{}.Prepare(plan, {&device, nullptr, context.GetGraphicsContext()});
        // Close native recording while execution still owns the resources
        // referenced by deferred barriers, including on a failed assertion.
        if (!execution || !context.AdoptRenderGraphExecution(std::move(execution)))
        {
            EXPECT_TRUE(context.AbortFrame());
            FAIL() << "Could not retain the recorded probe graph";
        }
        ASSERT_TRUE(m_cache->Recorded(graph, work->ticket));
        ASSERT_TRUE(context.AbortFrame());
        // The next real Graphics point cannot stand in for an aborted plan.
        ASSERT_TRUE(context.BeginFrame());
        const auto unrelated = context.EndFrame();
        ASSERT_NE(unrelated.value, 0U);
        EXPECT_FALSE(m_cache->Submitted(graph, work->ticket, unrelated));
        EXPECT_EQ(m_cache->Scheduled(), 0U);
        ASSERT_TRUE(IsRHIPresentAccepted(context.PresentForFrame(++m_sequence)));
    }

    void ResidentTrial::CheckLifetime(const AdaptivePatch& reference)
    {
        // No new traces on intensity-only edits. An unqualified disposition
        // cannot publish even if the physical Present was accepted.
        Frame offer;
        m_target.power = 40;
        ASSERT_NO_FATAL_FAILURE(Submit(offer, Check::Fallback, reference));
        EXPECT_FALSE(m_cache->Presented(offer.ticket, offer.result, false));
        Frame retry;
        ASSERT_NO_FATAL_FAILURE(Submit(retry, Check::Fallback, reference));
        ASSERT_FALSE(m_cache->Presented(offer.ticket, offer.result, true));
        ASSERT_FALSE(m_cache->Presented(retry.ticket, RHIPresentResult::NotPresented, true));
        ASSERT_NO_FATAL_FAILURE(Submit(offer, Check::Fallback, reference));
        Frame late;
        ASSERT_NO_FATAL_FAILURE(Submit(late, Check::Fallback, reference));
        ASSERT_FALSE(m_cache->Presented(late.ticket, late.result, true));
        ASSERT_TRUE(m_cache->Presented(offer.ticket, offer.result, true));
        ASSERT_NO_FATAL_FAILURE(ExpectPublished(reference));

        m_target.power = 0;
        ASSERT_NO_FATAL_FAILURE(Submit(offer, Check::Fallback, reference));
        ASSERT_TRUE(m_cache->Presented(offer.ticket, offer.result, true));
        ASSERT_NO_FATAL_FAILURE(ExpectPublished(reference));
        m_target.power = 20;
        ASSERT_NO_FATAL_FAILURE(Submit(offer, Check::Fallback, reference));
        ++m_target.viewEpoch;
        Frame first;
        ASSERT_NO_FATAL_FAILURE(Submit(first, Check::None, reference));
        ASSERT_EQ(first.count, 32U);
        ASSERT_NE(first.ticket.field, offer.ticket.field);
        ASSERT_FALSE(m_cache->Presented(offer.ticket, offer.result, true));
        ++m_target.world;
        Frame replacement;
        ASSERT_NO_FATAL_FAILURE(Submit(replacement, Check::None, reference));
        ASSERT_EQ(replacement.count, 32U);
        ASSERT_NE(first.ticket.field, replacement.ticket.field);
        // Dropping the CPU cache now must not destroy graph-owned UAVs.
        m_cache->Invalidate();
    }

    void ResidentTrial::CheckInvalidField(const Samples& receivers, const AdaptivePatch& reference)
    {
        auto kernels = m_host.Kernels();
        kernels.reduce = m_host.InvalidReduction();
        ASSERT_TRUE(kernels.reduce);
        auto& device = *m_host.Context().GetDevice();
        m_cache = std::make_unique<ResidentProbeCache>(device, *m_tracker, kernels, receivers);
        Frame bad;
        for (uint32 i = 0; i != 10; ++i)
        {
            ASSERT_NO_FATAL_FAILURE(Submit(bad, Check::None, reference));
            ASSERT_FALSE(bad.history);
        }
        ASSERT_TRUE(m_cache->Presented(bad.ticket, bad.result, true));
        for (uint32 i = 0; i != 8; ++i)
        {
            Frame next;
            ASSERT_NO_FATAL_FAILURE(Submit(next, Check::None, reference));
            ASSERT_FALSE(next.history);
            if (next.count)
            {
                ASSERT_EQ(next.count, 32U);
                ASSERT_NE(next.ticket.field, bad.ticket.field);
                m_cache = std::make_unique<ResidentProbeCache>(
                    device, *m_tracker, m_host.Kernels(), receivers);
                return;
            }
        }
        FAIL() << "Invalid resident field failed to re-arm";
    }

    void ResidentTrial::Compare(const ProbeWord& lamp, const AdaptivePatch& reference)
    {
        m_target.geometry = m_host.GeometryGeneration();
        m_target.lightPosition = {lamp[0], lamp[1], lamp[2]};
        m_target.power = lamp[3];
        ++m_target.lighting;
        if (m_verified == 0)
            ASSERT_NO_FATAL_FAILURE(CheckAbort());
        Frame frame;
        uint32 cursor = 0;
        RHIResourceInstanceId field{};
        for (uint32 i = 0; i < 10; ++i)
        {
            ASSERT_NO_FATAL_FAILURE(Submit(frame, Check::None, reference));
            ASSERT_FALSE(frame.history);
            if (i == 0)
                field = frame.ticket.field;
            ASSERT_EQ(field, frame.ticket.field);
            ASSERT_EQ(frame.count, std::min(32u, (cursor < 41 ? 41u : 289u) - cursor));
            cursor += frame.count;
            ASSERT_EQ(m_cache->Scheduled(), cursor);
            if (cursor < RVX_POINTS)
                ASSERT_FALSE(m_cache->Presented(frame.ticket, frame.result, true));
        }
        ASSERT_EQ(cursor, RVX_POINTS);
        ASSERT_TRUE(m_cache->Presented(frame.ticket, frame.result, true));
        ASSERT_FALSE(m_cache->Presented(frame.ticket, frame.result, true));
        ASSERT_NO_FATAL_FAILURE(ExpectPublished(reference));
        for (uint32 i = 0; i < 3; ++i)
        {
            Frame stable;
            ASSERT_NO_FATAL_FAILURE(Submit(stable, i == 2 ? Check::Published : Check::None, reference));
            ASSERT_TRUE(stable.history);
            ASSERT_EQ(stable.count, 0U);
            ASSERT_EQ(stable.ticket.field, field);
        }
        if (m_verified == 0)
        {
            ASSERT_NO_FATAL_FAILURE(CheckLifetime(reference));
            ASSERT_NO_FATAL_FAILURE(CheckInvalidField(m_receivers, reference));
        }
        if (m_verified % 2 == 0)
        {
            m_leftLamp = lamp;
            m_left = reference;
        }
        else
        {
            m_trial = true;
            ASSERT_NO_FATAL_FAILURE(CompareSchedules(lamp, reference));
            m_trial = false;
        }
        ++m_verified;
    }

    void ResidentTrial::Measure(const ProbeWord& lamp, const AdaptivePatch& reference,
                                Schedule schedule, const char* change, bool move)
    {
        SCOPED_TRACE(change ? change : "warmup");
        Measurement measurement;
        measurement.geometry = m_verified / 2;
        measurement.schedule = schedule;
        measurement.change = change;
        measurement.sites = static_cast<uint32>(reference.Evaluations());
        measurement.first = m_timing.Count();
        m_measure = change != nullptr; // The initial left-hand pose is warm-up.
        const auto started = Clock::now();
        m_target.lightPosition = {lamp[0], lamp[1], lamp[2]};
        m_target.power = lamp[3];
        RHIResourceInstanceId field{};
        for (uint32 i = 0; i < 20; ++i)
        {
            Frame frame;
            ASSERT_NO_FATAL_FAILURE(Submit(frame, Check::Published, reference));
            if (i == 0)
            {
                field = frame.ticket.field;
                ASSERT_EQ(frame.count, move ? 32u : 0u);
                ASSERT_FALSE(frame.history);
            }
            ASSERT_EQ(frame.ticket.field, field);
            if (frame.history)
            {
                measurement.end = m_timing.Count();
                measurement.elapsedMs = std::chrono::duration<double, std::milli>(
                    frame.presented - started).count();
                break;
            }
            measurement.speculative += frame.speculative;
            measurement.slots += frame.count;
            measurement.slices += frame.count != 0;
            measurement.statusBytes += frame.validation ? 4U : 0U;

            // A possible early exit must still earn its own presentation.
            const bool offer = frame.validation || (!move && i == 0);
            ASSERT_EQ(m_cache->Presented(frame.ticket, frame.result, true), offer);
            ASSERT_FALSE(m_cache->Presented(frame.ticket, frame.result, true));
        }
        ASSERT_GT(measurement.elapsedMs, 0.0);
        const bool early = schedule != Schedule::Fixed && measurement.sites == 41;
        const bool packed = schedule == Schedule::Compact || schedule == Schedule::Overlap;
        const uint32 slots = !move ? 0u : (early || packed ? measurement.sites : 289u);
        ASSERT_LE(measurement.speculative, schedule == Schedule::Overlap && move ? 1U : 0U);
        // A guarded dispatch can be a no-op, never count it as useful work.
        const bool skipped = measurement.speculative && measurement.sites <= 41 + 32;
        ASSERT_EQ(measurement.slots, slots + (skipped ? 32 : 0));
        if (move)
            ASSERT_EQ(m_cache->Scheduled(), slots);
        ASSERT_EQ(measurement.slices, move ? 2 + (slots - 41 + 31) / 32 + skipped : 0U);
        ASSERT_EQ(measurement.statusBytes, !move ? 0u :
            (schedule == Schedule::Fixed || early ? 4u : 8u));
        if (m_measure)
            m_measurements.push_back(measurement);
        m_measure = false;

        // Equal steady-state lead-in before the next change, without a
        // synchronous CPU drain. All transition frames are in the metric.
        for (uint32 i = 0; i < 3; ++i)
        {
            Frame stable;
            ASSERT_NO_FATAL_FAILURE(Submit(stable, Check::None, reference));
            ASSERT_TRUE(stable.history);
            ASSERT_EQ(stable.ticket.field, field);
            ASSERT_EQ(stable.count, 0U);
        }
    }

    void ResidentTrial::CheckAnchorFailure(const AdaptivePatch& reference)
    {
        auto& device = *m_host.Context().GetDevice();
        auto kernels = m_host.Kernels();
        kernels.reduce = m_host.InvalidReduction();
        m_cache = std::make_unique<ResidentProbeCache>(
            device, *m_tracker, kernels, m_receivers, Schedule::Compact);
        Frame bad;
        ASSERT_NO_FATAL_FAILURE(Submit(bad, Check::None, reference));
        ASSERT_NO_FATAL_FAILURE(Submit(bad, Check::None, reference));
        ASSERT_TRUE(bad.validation);
        ASSERT_TRUE(m_cache->Presented(bad.ticket, bad.result, true));
        bool restarted = false;
        for (uint32 i = 0; i < 8; ++i)
        {
            Frame retry;
            ASSERT_NO_FATAL_FAILURE(Submit(retry, Check::None, reference));
            ASSERT_FALSE(retry.history);
            if (retry.count)
            {
                ASSERT_NE(retry.ticket.field, bad.ticket.field);
                ASSERT_EQ(retry.count, 32U);
                restarted = true;
                break;
            }
        }
        ASSERT_TRUE(restarted);

        m_cache = std::make_unique<ResidentProbeCache>(
            device, *m_tracker, m_host.Kernels(), m_receivers, Schedule::Compact);
        Frame anchor;
        ASSERT_NO_FATAL_FAILURE(Submit(anchor, Check::None, reference));
        ASSERT_NO_FATAL_FAILURE(Submit(anchor, Check::None, reference));
        ASSERT_TRUE(anchor.validation);
        // A cut before the delayed acknowledgment must detach the list.
        ++m_target.viewEpoch;
        Frame replacement;
        ASSERT_NO_FATAL_FAILURE(Submit(replacement, Check::None, reference));
        ASSERT_NE(replacement.ticket.field, anchor.ticket.field);
        ASSERT_EQ(replacement.count, 32U);
        ASSERT_FALSE(m_cache->Presented(anchor.ticket, anchor.result, true));
    }

    void ResidentTrial::Sweep(const ProbeWord& destination, const AdaptivePatch& reference,
                              Schedule schedule, const char* change)
    {
        const auto start = m_target.lightPosition[0];
        ASSERT_NE(start, destination[0]);
        RHIResourceInstanceId previous{};
        for (uint32 i = 1; i < 4; ++i)
        {
            m_target.lightPosition[0] = std::lerp(start, destination[0], i * 0.25f);
            Frame moving;
            ASSERT_NO_FATAL_FAILURE(Submit(moving, Check::Motion, reference));
            ASSERT_NE(previous, moving.ticket.field);
            ASSERT_FALSE(moving.history);
            ASSERT_FALSE(m_cache->Presented(moving.ticket, moving.result, true));
            previous = moving.ticket.field;
        }
        // Time from the final light edit. This includes any outstanding
        // frame-slot pressure from the three immediately preceding edits.
        ASSERT_NO_FATAL_FAILURE(Measure(destination, reference, schedule, change, true));
    }

    void ResidentTrial::CompareSchedules(const ProbeWord& lamp, const AdaptivePatch& reference)
    {
        ASSERT_NE(lamp[0], m_leftLamp[0]);
        ASSERT_EQ(lamp[3], 20);
        ASSERT_EQ(m_leftLamp[3], 20);
        auto& device = *m_host.Context().GetDevice();
        if (m_verified == 1)
            ASSERT_NO_FATAL_FAILURE(CheckAnchorFailure(reference));
        // Rotate order across layouts. Each policy enters with the exact
        // same geometry, then a qualified 20 cd lamp at the first position.
        constexpr std::array modes{Schedule::Fixed, Schedule::EarlyExit, Schedule::Compact, Schedule::Overlap};
        for (size_t i = 0; i < modes.size(); ++i)
        {
            const auto order = m_reverse ? modes.size() - 1 - i : i;
            const auto mode = modes[(order + m_verified / 2) % modes.size()];
            SCOPED_TRACE(static_cast<uint32>(mode));
            m_cache = std::make_unique<ResidentProbeCache>(
                device, *m_tracker, m_host.Kernels(), m_receivers, mode);
            ASSERT_NO_FATAL_FAILURE(Measure(m_leftLamp, m_left, mode, nullptr, true));
            ASSERT_NO_FATAL_FAILURE(Measure(lamp, reference, mode, "out", true));
            ASSERT_NO_FATAL_FAILURE(Measure(m_leftLamp, m_left, mode, "back", true));
            auto intensity = m_leftLamp;
            intensity[3] = 40;
            ASSERT_NO_FATAL_FAILURE(Measure(intensity, m_left, mode, "double", false));
            intensity[3] = 0;
            ASSERT_NO_FATAL_FAILURE(Measure(intensity, m_left, mode, "off", false));
            ASSERT_NO_FATAL_FAILURE(Measure(m_leftLamp, m_left, mode, "on", false));
            ASSERT_NO_FATAL_FAILURE(Sweep(lamp, reference, mode, "settleOut"));
            ASSERT_NO_FATAL_FAILURE(Sweep(m_leftLamp, m_left, mode, "settleBack"));
        }
        m_cache = std::make_unique<ResidentProbeCache>(device, *m_tracker, m_host.Kernels(), m_receivers);
    }

    void ResidentTrial::ReportTimings()
    {
        std::vector<double> intervals;
        ASSERT_TRUE(m_timing.Read(intervals));
        uint32 cursor = 0;
        for (const auto& entry : m_measurements)
        {
            ASSERT_EQ(cursor, entry.first);
            ASSERT_GT(entry.end, entry.first + entry.slices);
            ASSERT_LE(entry.end, intervals.size());
            const auto first = intervals.begin() + entry.first;
            const auto end = intervals.begin() + entry.end;
            const auto total = std::accumulate(first, end, 0.0);
            const auto peak = *std::max_element(first, end);
            RVX_CORE_INFO("G26 layout={} mode={} edit={} sites={} slots={} slices={} statusBytes={} speculate={} "
                          "frames={} present_ms={} gpu_ms={} peak_ms={}",
                          entry.geometry, static_cast<uint32>(entry.schedule), entry.change,
                          entry.sites, entry.slots, entry.slices, entry.statusBytes, entry.speculative,
                          entry.end - entry.first, entry.elapsedMs, total, peak);
            cursor = entry.end;
        }
        ASSERT_EQ(intervals.size(), cursor);
    }

    void ResidentTrial::Finish()
    {
        ASSERT_EQ(m_verified, 38U);
        ASSERT_EQ(m_direct, 38U * 4U);
        ASSERT_EQ(m_updates, 380U + 2U + 11U);
        ASSERT_EQ(m_measurements.size(), 19U * 4U * 7U);
        ASSERT_EQ(m_checks.size(), 38U * 2U + 6U + 2U + 19U * 4U * 14U);
        // The only test-side blocking observation is at the terminal audit.
        ASSERT_EQ(m_tracker->Wait(m_checks.back().point), GPUCompletionStatus::Completed);
        ASSERT_NO_FATAL_FAILURE(ReportTimings());
        float32 peak = 0;
        for (auto& proof : m_checks)
        {
            SCOPED_TRACE(&proof - m_checks.data());
            SCOPED_TRACE(proof.point.value);
            float32 delta = 0;
            ASSERT_EQ(m_tracker->Query(proof.point), GPUCompletionStatus::Completed);
            const auto* bytes = proof.buffer->Map();
            ASSERT_NE(bytes, nullptr);
            Samples values;
            std::memcpy(values.data(), bytes, sizeof(values));
            proof.buffer->Unmap();
            uint32 rays = 0;
            for (size_t i = 0; i < values.size(); ++i)
            {
                const auto& sample = values[i];
                if (proof.fallback)
                {
                    ASSERT_EQ(sample, (ProbeWord{RVX_PROBE_FALLBACK, 0, 1, 0}));
                    continue;
                }
                ASSERT_EQ(sample[2], 0);
                ASSERT_EQ(sample[3], 1024);
                ASSERT_EQ(proof.evaluated.test(i), sample[1] > 0);
                EXPECT_EQ(sample[1], static_cast<float32>(proof.siteRays[i])) << "site=" << i;
                rays += static_cast<uint32>(sample[1]);
                const auto expected = proof.expected[i][3] * proof.scale;
                ASSERT_TRUE(std::isfinite(sample[0]));
                if (expected == 0)
                    ASSERT_EQ(sample[0], 0);
                else
                    delta = std::max(delta, std::abs(sample[0] / expected - 1));
            }
            if (!proof.fallback)
                EXPECT_EQ(rays, proof.rays) << "scale=" << proof.scale << " relative=" << delta;
            EXPECT_LE(delta, 1e-5f);
            peak = std::max(peak, delta);
        }
        EXPECT_LE(peak, 1e-5f);
        RVX_CORE_INFO("G25 cases={} fixedUpdates={} sequences={} fixedPending={} fixedFallback={} fixedDirect={} audits={} worst={}",
                      m_verified, m_updates, m_sequence, m_pending, m_fallback, m_direct, m_checks.size(), peak);
    }
}
