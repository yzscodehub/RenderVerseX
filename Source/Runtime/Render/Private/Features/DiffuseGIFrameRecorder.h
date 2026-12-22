#pragma once

#include "Render/Features/RenderFeatureTypes.h"
#include "Render/Passes/RenderPassRecordContext.h"

#include <cstddef>
#include <string>

namespace RVX
{
    class DiffuseGI;
    class DiffuseGIHistory;
    class RenderFeatureGraphBuilder;
    struct LightingOutputs;

    struct DiffuseGIFrameRecording
    {
        uint64 graphIdentity = 0;
        uint64 recordingGeneration = 0;
        RenderFrameIdentity frameIdentity{};
        RenderViewIdentity viewIdentity{};
        size_t recordedPassCount = 0;

        [[nodiscard]] bool MatchesExecution(
            const RenderFeatureGraphExecutionEvidence& evidence) const noexcept;
    };

    /** Records the deferred GI transport, filtering, history and IBL replacement. */
    class DiffuseGIFrameRecorder final
    {
    public:
        DiffuseGIFrameRecorder(DiffuseGI* transport, DiffuseGIHistory* history) noexcept;
        void BeginRecording() noexcept;
        [[nodiscard]] bool Record(RenderFeatureGraphBuilder& builder,
                                  const RenderPassRecordContext& context,
                                  RenderPipelineRecipe recipe,
                                  const LightingOutputs& lighting,
                                  RGTextureHandle& resolvedColor,
                                  std::string& failure);
        void FinalizeGraphExecution(const RenderFeatureGraphExecutionEvidence& evidence) noexcept;

    private:
        DiffuseGI* m_transport = nullptr;
        DiffuseGIHistory* m_history = nullptr;
        DiffuseGIFrameRecording m_recording{};
    };
}
