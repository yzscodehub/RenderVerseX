#pragma once

#include "Features/ReflectionRecording.h"
#include "RayTracing/SceneGIScreenSurfaces.h"

#include <cstddef>
#include <string>

namespace RVX
{
    class DiffuseGI;
    class DiffuseGIHistory;
    class RenderFeatureGraphBuilder;
    struct LightingOutputs;
    struct SceneTextures;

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
                                  std::string& failure,
                                  const SceneTextures* screenSurfaces = nullptr);
        void FinalizeGraphExecution(const RenderFeatureGraphExecutionEvidence& evidence) noexcept;

    private:
        DiffuseGI* m_transport = nullptr;
        DiffuseGIHistory* m_history = nullptr;
        ReflectionRecording m_recording{};
    };
}
