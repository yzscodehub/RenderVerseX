#pragma once

#include "Features/ReflectionRecording.h"
#include "RayTracing/CoatFilter.h"

namespace RVX
{
    class DiffuseGI;
    struct PostProcessFrameInputs;
    struct SSROutput;

    // Optional owner for one view. The immutable incident scene is shared,
    // but neither signal's commit, age or rejection rules are borrowed.
    class CoatReflections final
    {
    public:
        CoatReflections(const DiffuseGI& scene, IRayTracingPipelineProvider& provider,
                        CoatSettings settings, std::shared_ptr<IIncidentObserver> observer);
        void Prepare(const PostProcessFrameInputs& inputs);
        [[nodiscard]] bool Record(RenderFeatureGraphBuilder& builder, const RenderPassRecordContext& context,
                                  const LightingOutputs& lighting, const SSROutput& ssr,
                                  RGTextureHandle& resolved, std::string& error);
        void Finalize(const RenderFeatureGraphExecutionEvidence& evidence, bool published) noexcept;
        /** Failed attempts participate so they veto the entire presentation. */
        [[nodiscard]] bool RequiresCommit() const noexcept { return m_attempted; }
        [[nodiscard]] bool CanCommit(const RenderViewHistoryIdentity& identity) const noexcept;
        [[nodiscard]] bool Commit(const RenderViewHistoryIdentity& identity) noexcept;
        void Abandon() noexcept;
        void Shutdown() noexcept;

    private:
        const DiffuseGI& m_scene;
        IRayTracingPipelineProvider& m_provider;
        const CoatSettings m_settings;
        std::shared_ptr<IIncidentObserver> m_observer;
        CoatFilter m_filter;
        ReflectionRecording m_recording;
        RenderViewHistoryIdentity m_identity{};
        Mat4 m_previousJittered = Mat4Identity();
        RGBufferHandle m_exposure{};
        uint64 m_exposureHash = 0;
        bool m_offered = false;
        bool m_attempted = false;
        bool m_accepted = false;
    };
}
