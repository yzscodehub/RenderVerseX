#pragma once

#include "ProbeDevice.h"
#include "ProbeDisplay.h"
#include "ProbeTiming.h"
#include "RayTracing/ResidentProbeCache.h"
#include "ReceiverPatch.h"

#include <chrono>

namespace RVX::Test
{
    class ResidentTrial final
    {
    public:
        explicit ResidentTrial(ProbeDevice& host) : m_host(host) {}
        void Initialize(const Samples& receivers, bool reverse);
        void Compare(const ProbeWord& lamp, const AdaptivePatch& reference);
        void Finish();

    private:
        using Clock = std::chrono::steady_clock;
        using Schedule = ResidentProbeCache::Schedule;
        using Ticket = ResidentProbeCache::Ticket;
        struct Readback
        {
            RHIBufferRef buffer;
            GPUCompletionPoint point;
            Samples expected{};
            std::bitset<RVX_POINTS> evaluated;
            SiteRays siteRays{};
            uint32 rays = 0;
            float32 scale = 1;
            bool fallback = false;
        };
        enum class Check : uint8 { None, Published, Fallback, Motion };
        struct Frame
        {
            Ticket ticket;
            RHIPresentResult result = RHIPresentResult::Failed;
            GPUCompletionPoint point;
            Clock::time_point presented{};
            bool history = false;
            bool validation = false;
            bool speculative = false;
            uint32 count = 0;
        };
        struct Measurement
        {
            uint32 geometry = 0;
            Schedule schedule{};
            const char* change = nullptr;
            uint32 sites = 0;
            uint32 first = 0;
            uint32 end = 0;
            uint32 slices = 0;
            uint32 slots = 0;
            uint32 statusBytes = 0;
            uint32 speculative = 0;
            double elapsedMs = 0;
        };
        void CheckAbort();
        void CheckLifetime(const AdaptivePatch& reference);
        void CheckInvalidField(const Samples& receivers, const AdaptivePatch& reference);
        void Submit(Frame& frame, Check check, const AdaptivePatch& reference);
        void ExpectPublished(const AdaptivePatch& reference);
        void Measure(const ProbeWord& lamp, const AdaptivePatch& reference,
                     Schedule schedule, const char* change, bool move);
        void Sweep(const ProbeWord& destination, const AdaptivePatch& reference,
                   Schedule schedule, const char* change);
        void CompareSchedules(const ProbeWord& lamp, const AdaptivePatch& reference);
        void CheckAnchorFailure(const AdaptivePatch& reference);
        void ReportTimings();
        void AddReadback(RenderGraph& graph, RGBufferHandle source, Readback& readback);

        Samples m_receivers{};
        ProbeDevice& m_host;
        ProbeDisplay m_display;
        std::unique_ptr<ResidentProbeCache> m_cache;
        RenderSubmissionTracker* m_tracker = nullptr;
        ResidentProbeTarget m_target{};
        uint64 m_sequence = 0;
        ProbeTiming m_timing;
        ProbeWord m_leftLamp{};
        AdaptivePatch m_left;
        std::vector<Measurement> m_measurements;
        bool m_reverse = false;
        bool m_trial = false;
        bool m_measure = false;
        uint32 m_verified = 0;
        uint32 m_updates = 0;
        uint32 m_pending = 0;
        uint32 m_direct = 0;
        uint32 m_fallback = 0;
        std::vector<Readback> m_checks;
    };
}
