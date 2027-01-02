#pragma once

#include "RayTracing/CoatSettings.h"
#include "RayTracing/IncidentObserver.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Passes/RenderPassRecordContext.h"

#include <atomic>
#include <cstdio>

namespace RVX::CoatStudy
{
    // Ordinary queue runs use no query pool, transfer, camera journal or
    // per-frame I/O. Prove each measured frame recorded both dispatches and
    // presented the same identity. Publish one summary at host shutdown.
    class ExecutionProof final : public IIncidentObserver
    {
    public:
        explicit ExecutionProof(CoatSettings settings) noexcept : m_key(settings.Key()) {}
        ~ExecutionProof() override
        {
            std::printf("RVX_COAT_EXECUTED %u %llu %llu %llu %u\n", m_key, m_first, m_last, m_count,
                        uint32(!m_failed && !m_pending.load() && m_count != 0));
            std::fflush(stdout);
        }

        bool Register(RenderFeatureGraphBuilder& builder, const RenderPassRecordContext& ctx,
                      RGBufferHandle counters) override
        {
            const auto& g = builder.GetGraph();
            const auto* depth = g.GetTextureDesc(ctx.view.depthTarget);
            const auto sequence = ctx.identity.frameSequence;
            if (m_pending.load() || !ctx.MatchesTargetGraph(g) || !g.GetBufferDesc(counters) ||
                !ctx.featureFrameIdentity.IsValid() || !ctx.featureViewIdentity.IsValid() ||
                sequence != ctx.featureFrameIdentity.frameSequence || !sequence ||
                ctx.featureViewIdentity.role != ViewRole::Main || ctx.featureViewIdentity.subViewIndex ||
                !depth || depth->width != 2560 || depth->height != 1440 || ctx.diffuseGISamplesPerPixel != 4)
                return false;
            m_frame = ctx.featureFrameIdentity;
            m_view = ctx.featureViewIdentity;
            m_seen.store(0);
            m_pending.store(sequence);
            return true;
        }

        bool End(RHICommandContext&, uint64 sequence, IncidentStage stage) override
        {
            const uint32 bit = stage == IncidentStage::Trace ? 1u : stage == IncidentStage::Resolve ? 2u : 0u;
            return bit && sequence && m_pending.load() == sequence && !(m_seen.fetch_or(bit) & bit);
        }

        void Presented(const RenderViewHistoryIdentity& identity) noexcept override
        {
            const auto sequence = m_pending.exchange(0);
            if (!sequence || !identity.IsValid() || identity.previousFrame != m_frame || identity.view != m_view ||
                m_seen.load() != 3u || (m_count && sequence != m_last+1))
            {
                m_failed = true;
                return;
            }
            if (!m_count) m_first = sequence;
            m_last = sequence;
            ++m_count;
        }

        void Abandoned(uint64) noexcept override
        {
            m_failed = true;
            m_pending.store(0);
        }

    private:
        const uint32 m_key;
        RenderFrameIdentity m_frame{};
        RenderViewIdentity m_view{};
        std::atomic<uint64> m_pending{0};
        std::atomic<uint32> m_seen{0};
        uint64 m_first = 0, m_last = 0, m_count = 0;
        bool m_failed = false;
    };
}
