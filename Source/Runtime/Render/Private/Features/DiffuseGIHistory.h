#pragma once

#include "RayTracing/PointBounceDiagnostics.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/PostProcess/TAA.h"

namespace RVX
{
    class DiffuseGI;

    struct DiffuseGIHistoryFrame
    {
        RenderViewHistoryIdentity identity{};
        Mat4 viewProjection = Mat4Identity();
        Mat4 jitteredViewProjection = Mat4Identity();
        Vec4 depthProjection = Vec4(0.0f);
        uint64 iblRevision = 0;
        float32 iblIntensity = 0;
        bool materialized = false;
        PointBounce::Light pointLight{};
    };

    [[nodiscard]] DiffuseGIReprojection SelectDiffuseGIReprojection(
        const DiffuseGIHistoryFrame& committed,
        const DiffuseGIHistoryFrame& candidate,
        const PostProcessFrameInputs& inputs,
        const Mat4& inverseCurrentJitteredViewProjection) noexcept;

    /** Receiver-owned stochastic transport history. Output-domain changes between
     * diffuse irradiance and materialized indirect radiance invalidate history. */
    class DiffuseGIHistory final
    {
    public:
        DiffuseGIHistory();
        void SetResources(PipelineCache* cache, ResourceViewCache* views);
        void SetTransport(DiffuseGI* transport) noexcept { m_transport = transport; }
        void Prepare(RenderFrameIdentity frame, RenderViewIdentity view,
                     const PostProcessFrameInputs& inputs);
        bool Record(RenderFeatureGraphBuilder& builder,
                    const RenderPassRecordContext& context,
                    RenderFrameIdentity frame, RenderViewIdentity view,
                    RGTextureHandle& output, std::string& failure);
        void FinalizeGraphExecution(bool accepted) noexcept { m_graphExecutionAccepted = accepted; }
        bool RequiresCommit() const noexcept;
        bool CanCommit(const RenderViewHistoryIdentity& identity) const noexcept;
        bool Commit(const RenderViewHistoryIdentity& identity) noexcept;
        void Abandon() noexcept;
        void Shutdown();
        bool WasExecuted() const noexcept { return m_resolve.GetLastResolveStats().executed; }
        const TAAResolveStats& GetStats() const noexcept { return m_presentedStats; }
    private:
        TAA m_resolve{TemporalResolvePurpose::DiffuseGI};
        PostProcessFrameInputs m_inputs{};
        RenderFrameIdentity m_frame{};
        RenderViewIdentity m_view{};
        DiffuseGIHistoryFrame m_candidate{};
        DiffuseGIHistoryFrame m_committed{};
        bool m_recorded = false;
        bool m_graphExecutionAccepted = false;
        DiffuseGI* m_transport = nullptr;
        TAAResolveStats m_presentedStats{};
    };
}
