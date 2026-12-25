#pragma once

#include "ReceiverPatch.h"
#include "RHI/RHIPresentation.h"

#include <memory>
#include <optional>

namespace RVX::Test
{
    // The fixture's grid and material are fixed. Lighting identifies the
    // transport revision, not the intensity of the single white emitter.
    struct ProbeTarget
    {
        uint64 geometry = 0;
        uint64 lighting = 0;
        uint64 viewEpoch = 0;
        ProbeWord lamp{};
        bool operator==(const ProbeTarget&) const = default;
    };

    class ProbeHistory
    {
    public:
        static constexpr size_t RVX_BUDGET = 32;
        static constexpr float32 RVX_REFERENCE_POWER = 20.0f;
        using Snapshot = std::shared_ptr<const Samples>;

        // Shared tag identity prevents cross-instance or recycled-address
        // receipts from confirming an unrelated candidate.
        struct Attempt {};
        struct Ticket
        {
            std::shared_ptr<const Attempt> attempt;
            uint64 sequence = 0;
            bool operator==(const Ticket&) const = default;
        };

        ProbeHistory(ProbePatch& patch, const Samples& receivers)
            : m_patch(patch), m_receivers(receivers) {}

        ProbeHistory(const ProbeHistory&) = delete;
        ProbeHistory& operator=(const ProbeHistory&) = delete;

        void Select(const ProbeTarget& target)
        {
            if (target == m_target && Current())
                return;
            // The normalized single-bounce integral is linear in intensity.
            // Reuse only a fully qualified basis, never an unpublished result.
            auto adjusted = m_target;
            adjusted.lamp[3] = target.lamp[3];
            const bool retain = Current() && m_confirmedBasis && adjusted == target;
            m_attempt = std::make_shared<const Attempt>();
            m_offer.reset();
            m_published.reset();
            m_target = target;
            m_confirmedBasis = retain && Current();
            if (!m_confirmedBasis)
                m_build.Begin(m_receivers);
        }

        void Advance(uint64 tick, uint64 sequence)
        {
            if (!Current() || tick <= m_tick || sequence <= m_sequence)
                return;
            m_tick = tick;
            m_sequence = sequence;
            // One outstanding offer. A late result survives later ticks
            // until explicit disposition or target invalidation.
            if (m_published || m_offer)
                return;
            if (!m_build.Complete())
            {
                auto lamp = m_target.lamp;
                lamp[3] = RVX_REFERENCE_POWER;
                ASSERT_NO_FATAL_FAILURE(m_build.Update(m_patch, lamp, RVX_BUDGET));
            }
            if (m_build.Complete())
                m_offer = Ticket{m_attempt, sequence};
        }

        [[nodiscard]] std::optional<Ticket> Offer() const
        {
            return Current() ? m_offer : std::nullopt;
        }

        bool Resolve(Ticket ticket, bool qualified, RHIPresentResult result)
        {
            if (!Current() || !m_offer || *m_offer != ticket)
                return false;
            m_offer.reset();
            if (!qualified || !IsRHIPresentAccepted(result))
                return false;
            auto snapshot = std::make_shared<Samples>(m_build.Values());
            const float32 multiplier = m_target.lamp[3] / RVX_REFERENCE_POWER;
            for (auto& site : *snapshot)
                site[3] *= multiplier;
            m_published = std::move(snapshot);
            m_confirmedBasis = true;
            return true;
        }

        [[nodiscard]] Snapshot Read(const Snapshot& fallback) const
        {
            return Current() && m_published ? m_published : fallback;
        }

        size_t Evaluations() const { return m_build.Evaluations(); }
        uint32 Rays() const { return m_build.Rays(); }
        double GpuMs() const { return m_build.GpuMs(); }

    private:
        bool Current() const
        {
            return m_target.geometry && m_target.lighting && m_target.viewEpoch &&
                   m_target.geometry == m_patch.Device().GeometryGeneration() &&
                   std::all_of(m_target.lamp.begin(), m_target.lamp.end(),
                               [](float32 x) { return std::isfinite(x); }) &&
                   m_target.lamp[3] >= 0 && m_target.lamp[3] <= 40.0f;
        }

        ProbePatch& m_patch;
        const Samples m_receivers;
        ProbeTarget m_target{};
        uint64 m_tick = 0;
        uint64 m_sequence = 0;
        std::shared_ptr<const Attempt> m_attempt;
        AdaptivePatch m_build;
        std::optional<Ticket> m_offer;
        bool m_confirmedBasis = false;
        Snapshot m_published;
    };
}
