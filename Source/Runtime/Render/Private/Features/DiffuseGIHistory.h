#pragma once

#include "RayTracing/PointBounceDiagnostics.h"
#include "RayTracing/PointLightGI.h"
#include "RayTracing/SceneGILights.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/PostProcess/TAA.h"
#include "Render/RenderDiagnostics.h"

namespace RVX
{
    class DiffuseGI;
    struct LightingOutputs;

    [[nodiscard]] bool MatchesSceneGIExposure(
        const RenderPassRecordContext& context, const LightingOutputs& lighting) noexcept;

    struct SceneGISamplingIdentity
    {
        uint32 version = RenderSceneGISamplingSettings::RVX_VERSION;
        uint32 flags = 0;
        uint32 deterministicSeed = 0;
        uint32 samples = 1;
        RenderSceneGISurfaceMode surfaceMode = RenderSceneGISurfaceMode::Disabled;
        RenderSceneGIRadianceMode radianceMode = RenderSceneGIRadianceMode::Disabled;
        RenderSceneGIAdaptiveMode adaptiveMode = RenderSceneGIAdaptiveMode::Disabled;

        // Within one frame, classification and tracing must use the exact
        // sequence agreed by the composition. Cross-frame reuse excludes tick.
        [[nodiscard]] static bool SameFrameInputs(
            const EffectFrameTime& recording, const EffectFrameTime& prepared) noexcept
        {
            return recording.deterministicSeed == prepared.deterministicSeed &&
                   recording.simulationTick == prepared.simulationTick;
        }

        [[nodiscard]] static SceneGISamplingIdentity From(const RenderPassRecordContext& context) noexcept
        {
            // Tick, jitter and the rotating anchor phase vary within a single sampling sequence.
            const uint32 flags = context.sceneGISampling.Flags();
            return {.version = RenderSceneGISamplingSettings::VersionForFlags(flags),
                    .flags = flags,
                    .deterministicSeed = context.effectTime.deterministicSeed,
                    .samples = context.diffuseGISamplesPerPixel,
                    .surfaceMode = context.sceneGISampling.surfaceMode,
                    .radianceMode = context.sceneGISampling.radianceMode,
                    .adaptiveMode = context.sceneGISampling.adaptiveMode};
        }

        [[nodiscard]] bool operator==(const SceneGISamplingIdentity&) const noexcept = default;
    };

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
        PointLightGI::Snapshot pointLights{};
        RenderPresentedSceneReceipt sceneReceipt{};
        uint64 resourceRevision = 0;
        RHIResourceInstanceId environmentTexture{};
        RHISubresourceRange environmentRange{};
        Vec3 cameraPosition = Vec3(0.0f);
        uint64 exposureConfigurationHash = 0;
        bool splitPointLight = false;
        bool fixedReceiverInputs = false;
        uint32 irradianceAge = 0;
        bool sceneGI = false;
        bool qualifiedPresentation = false;
        SceneGILights::Snapshot sceneLights{};
        SceneGISamplingIdentity sceneSampling{};
        uint64 sceneStructureHash = 0;
        RenderExposureMode exposureMode = RenderExposureMode::ManualEV100;
    };

    [[nodiscard]] DiffuseGIReprojection SelectDiffuseGIReprojection(
        const DiffuseGIHistoryFrame& committed,
        const DiffuseGIHistoryFrame& candidate,
        const PostProcessFrameInputs& inputs,
        const Mat4& inverseCurrentJitteredViewProjection) noexcept;

    struct SplitDiffuseGIReprojection
    {
        DiffuseGIReprojection environment{};
        DiffuseGIReprojection pointLight{};
    };

    [[nodiscard]] SplitDiffuseGIReprojection SelectSplitDiffuseGIReprojection(
        const DiffuseGIHistoryFrame& committed,
        const DiffuseGIHistoryFrame& candidate,
        const PostProcessFrameInputs& inputs) noexcept;

    /** Receiver-owned stochastic transport history. Output-domain changes between
     * diffuse irradiance and materialized indirect radiance invalidate history. */
    class DiffuseGIHistory final
    {
    public:
        DiffuseGIHistory();
        void SetResources(PipelineCache* cache, ResourceViewCache* views);
        void SetTransport(DiffuseGI* transport) noexcept
        {
            if (m_transport != transport &&
                (m_committed.sceneSampling.surfaceMode != RenderSceneGISurfaceMode::Disabled ||
                 m_committed.sceneSampling.radianceMode != RenderSceneGIRadianceMode::Disabled ||
                 m_committed.sceneSampling.adaptiveMode != RenderSceneGIAdaptiveMode::Disabled))
                m_committed.qualifiedPresentation = false;
            m_transport = transport;
        }
        // Only private compositions with a compatible spatial program enable this.
        void EnableIrradianceRecovery(bool enabled) noexcept { m_recoverIrradiance = enabled; }
        [[nodiscard]] bool IrradianceRecoveryEnabled() const noexcept { return m_recoverIrradiance; }
        [[nodiscard]] uint32 CandidateAge() const noexcept
        {
            return m_recorded ? m_candidate.irradianceAge : 0;
        }
        void Prepare(RenderFrameIdentity frame, RenderViewIdentity view,
                     const PostProcessFrameInputs& inputs);
        [[nodiscard]] bool MatchesPreparedExposure(const RenderPassRecordContext& context) const noexcept;
        [[nodiscard]] uint64 SurfaceSourceSequence(const RenderPassRecordContext& context) const noexcept;
        bool Record(RenderFeatureGraphBuilder& builder,
                    const RenderPassRecordContext& context,
                    RenderFrameIdentity frame, RenderViewIdentity view,
                    RGTextureHandle& output, std::string& failure,
                    RGTextureHandle pointInput = {}, RGTextureHandle* pointOutput = nullptr,
                    uint64 resourceRevision = 0);
        void FinalizeGraphExecution(bool accepted) noexcept { m_graphExecutionAccepted = accepted; }
        bool RequiresCommit() const noexcept;
        bool CanCommit(const RenderViewHistoryIdentity& identity) const noexcept;
        bool Commit(const RenderViewHistoryIdentity& identity) noexcept;
        void Abandon() noexcept;
        // Post-process resources are built after the composition selects its
        // policy. Rebinding retires the history, not the configured policy.
        void ReleaseResources();
        void Shutdown();
        bool WasExecuted() const noexcept
        {
            return m_recorded && m_resolve.GetLastResolveStats().executed &&
                   (!m_candidate.splitPointLight || m_environmentResolve.GetLastResolveStats().executed);
        }
        const TAAResolveStats& GetStats() const noexcept { return m_presentedStats; }
        const TAAResolveStats& GetEnvironmentStats() const noexcept { return m_presentedEnvironmentStats; }
    private:
        friend struct DiffuseGIHistoryTestAccess;
        friend struct DiffuseGISurfaceHistoryTestAccess;

        [[nodiscard]] uint64 PreparedSourceSequence(const RenderPassRecordContext& context) const noexcept;

        TAA m_resolve{TemporalResolvePurpose::DiffuseGI};
        TAA m_environmentResolve{TemporalResolvePurpose::DiffuseGI};
        PostProcessFrameInputs m_inputs{};
        RenderFrameIdentity m_frame{};
        RenderViewIdentity m_view{};
        DiffuseGIHistoryFrame m_candidate{};
        DiffuseGIHistoryFrame m_committed{};
        bool m_recordAttempted = false;
        bool m_recorded = false;
        bool m_committedRecording = false;
        bool m_graphExecutionAccepted = false;
        bool m_recoverIrradiance = false;
        DiffuseGI* m_transport = nullptr;
        TAAResolveStats m_presentedStats{};
        TAAResolveStats m_presentedEnvironmentStats{};
    };
}
