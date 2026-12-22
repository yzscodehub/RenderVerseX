#pragma once

#include "Render/Lighting/LightingFramePlan.h"
#include "Render/Reflection/ReflectionFramePlan.h"
#include "Render/PostProcess/SSR.h"

#include <memory>
#include <string>
#include <vector>

namespace RVX
{
    class PipelineCache;
    class RenderScene;
    class RenderSceneDatabase;
    struct ViewData;
    struct SSRPipelineIdentityResolution
    {
        uint64 identity = 0;
        bool ready = false;
    };
    [[nodiscard]] SSRPipelineIdentityResolution ResolveSSRPipelineIdentity(
        const PipelineCache* pipelineCache) noexcept;

    struct ReflectionFrameInput
    {
        const RenderScene& scene;
        const ViewData& view;
        const std::shared_ptr<const LightingFramePlan>& lightingPlan;
        const PipelineCache* pipelines = nullptr;
    };

    /** Owns accepted probe snapshots and each view's immutable reflection route. */
    class ReflectionFrameOwner final
    {
    public:
        void CaptureProbeSnapshots(const RenderSceneDatabase& scene);
        [[nodiscard]] bool Prepare(const ReflectionFrameInput& input,
            std::string& outDiagnostic);
        [[nodiscard]] const std::shared_ptr<const ReflectionFramePlan>& GetPlan() const noexcept
        { return m_reflectionFramePlan; }
        void ClearPlan() noexcept { m_reflectionFramePlan.reset(); }

    private:
        friend class SceneRendererTestAccess;
        std::shared_ptr<const ReflectionFramePlan> m_reflectionFramePlan;
        std::vector<RenderProbeSnapshot> m_reflectionProbeSnapshots;
        uint64 m_reflectionProbeStateHash = 1;
    };
} // namespace RVX
