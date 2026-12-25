#pragma once

#include "RayTracing/ResidentProbePasses.h"
#include "Resources/RenderSubmissionTracker.h"

#include <array>
#include <optional>

namespace RVX
{
    // One render owner, one native graphics timeline. The GPU layout is a
    // 17x17 receiver patch, stored X-major. Revisions cover changes to the
    // scene and transport other than intensity of the single linear emitter.
    struct ResidentProbeTarget
    {
        uint64 world = 0;
        uint64 geometry = 0;
        uint64 lighting = 0;
        uint64 viewEpoch = 0;
        uint64 surface = 0;
        std::array<float32, 3> lightPosition{};
        float32 power = 0;
        bool operator==(const ResidentProbeTarget&) const = default;
    };

    class ResidentProbeCache final
    {
    public:
        static constexpr uint32 RVX_SIDE = 17;
        static constexpr uint32 RVX_SITES = RVX_SIDE * RVX_SIDE;
        static constexpr uint32 RVX_SLICE = 32;
        static constexpr uint32 RVX_ANCHORS = 41;
        using Word = std::array<float32, 4>;
        using Grid = std::array<Word, RVX_SITES>;

        // A non-transferable presentation identity. The execution owns
        // the actual GPU resources and may outlive both cache and ticket.
        struct Ticket
        {
            uint64 graph = 0;
            uint64 generation = 0;
            uint64 sequence = 0;
            RHIResourceInstanceId field{};
            bool operator==(const Ticket&) const = default;
        };

        enum class Schedule : uint8 { Fixed, EarlyExit, Compact, Overlap };

        struct Recording
        {
            Ticket ticket;
            // Read only. Do not write or override the export state. The
            // consumer must check its own pass outcomes before submission.
            RGBufferHandle output;
            uint32 first = 0;
            uint32 count = 0;
            bool usesHistory = false;
            bool direct = false;
            bool classification = false;
            bool validation = false;
            bool speculative = false;
        };

        ResidentProbeCache(IRHIDevice& device, RenderSubmissionTracker& tracker,
                           ResidentProbeKernels kernels, const Grid& positions,
                           Schedule schedule = Schedule::Fixed);
        ResidentProbeCache(const ResidentProbeCache&) = delete;
        ResidentProbeCache& operator=(const ResidentProbeCache&) = delete;

        // Call once per frame. The caller supplies the current TLAS import,
        // consumes output in the same definition and adopts the execution.
        // After Prepare, verify Recorded() before submitting. Abort an
        // unsubmitted definition with Cancel, never by advancing the cursor.
        [[nodiscard]] std::optional<Recording> Record(
            RenderGraph& graph, uint64 sequence, const ResidentProbeTarget& target,
            const ResidentProbeScene& scene, float32 staticFallback);
        [[nodiscard]] bool Recorded(const RenderGraph& graph, Ticket ticket) const;
        [[nodiscard]] bool Submitted(const RenderGraph& graph, Ticket ticket, GPUCompletionPoint point);
        [[nodiscard]] bool Cancel(Ticket ticket);
        [[nodiscard]] bool Presented(Ticket ticket, RHIPresentResult result, bool qualified);
        void Invalidate();
        [[nodiscard]] uint64 ScratchBytes() const
        {
            return (m_workList ? m_workList->GetSize() : 0) +
                   (m_tiles ? m_tiles->GetSize() : 0) +
                   (m_planned ? m_planned->GetSize() : 0);
        }
        // Counts dispatched sites, not the number of resolved output cells.
        [[nodiscard]] uint32 Scheduled() const { return m_scheduled; }

    private:
        struct Receipt;
        struct Work
        {
            Ticket ticket;
            uint32 count = 0;
            size_t passOffset = 0;
            std::shared_ptr<Receipt> receipt;
            bool classification = false;
            bool validation = false;
            bool speculative = false;
        };

        struct Candidate
        {
            Ticket ticket;
            GPUCompletionPoint completion;
            bool presented = false;
        };

        void ReleaseScratch();
        bool Poll();
        bool Start(const ResidentProbeTarget& target, RHIResourceInstanceId tlas);

        IRHIDevice& m_device;
        RenderSubmissionTracker& m_tracker;
        const ResidentProbeKernels m_kernels;
        const Grid m_positions;
        const Schedule m_schedule;
        ResidentProbeTarget m_target{};
        RHIResourceInstanceId m_tlas{};
        RHIBufferRef m_sites;
        RHIBufferRef m_radiance;
        RHIBufferRef m_planned;
        RHIBufferRef m_tiles;
        RHIBufferRef m_status;
        RHIBufferRef m_workList;
        GPUCompletionPoint m_statusPoint{};
        uint32 m_scheduled = 0;
        uint32 m_limit = RVX_SITES;
        bool m_classifying = false;
        bool m_speculated = false;
        uint64 m_lastSequence = 0;
        std::optional<Work> m_recording;
        std::optional<Candidate> m_candidate;
        bool m_ready = false;
    };
}
