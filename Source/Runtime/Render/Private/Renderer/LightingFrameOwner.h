#pragma once

#include "RHI/RHIResources.h"
#include "Render/Lighting/LightingFramePlan.h"
#include "Render/Lighting/LocalShadowAtlas.h"
#include "Render/Lighting/LocalShadowFramePlan.h"

#include <memory>
#include <string>

namespace RVX
{
    class ClusteredLighting;
    class LightManager;
    class ParticleFeaturePass;
    class PipelineCache;
    class RenderGraph;
    class RenderResourceRegistry;
    class RenderScene;
    struct RenderLightingFrameResourceSnapshot;
    struct SceneClusteredLightingStats;
    struct SceneLocalLightingStats;
    struct ShadowPassConfig;
    struct ViewData;

    // Borrowed for a single upload or graph-recording call.
    struct LightingFrameRuntime
    {
        LightManager* lights = nullptr;
        ClusteredLighting* clusters = nullptr;
        PipelineCache* pipelines = nullptr;
    };

    struct LightingEnvironmentViews
    {
        const RHITextureViewRef& irradiance;
        const RHITextureViewRef& prefiltered;
        const RHITextureViewRef& brdfLUT;
    };

    struct LightingFrameInput
    {
        const RenderScene& scene;
        const ViewData& view;
        const ShadowPassConfig& shadowConfig;
        const RenderResourceRegistry* resources = nullptr;
        ParticleFeaturePass* particles = nullptr;
        bool environmentIBLRequested = false;
    };

    /** Owns immutable light selection and generation-qualified local atlas plans. */
    class LightingFrameOwner final
    {
    public:
        [[nodiscard]] bool PrepareLighting(const LightingFrameInput& input,
            std::string& outDiagnostic);
        [[nodiscard]] bool PrepareLocalShadows(std::string& outDiagnostic, bool fullCapacity = false);
        void UploadLighting(const LightingFrameRuntime& runtime, const ViewData& view,
            SceneLocalLightingStats& local, SceneClusteredLightingStats& clustered,
            std::string& outDiagnostic);
        [[nodiscard]] std::shared_ptr<const RenderLightingFrameResourceSnapshot>
            FreezeLighting(const LightingFrameRuntime& runtime, RenderGraph& graph,
                const ViewData& view, const LightingEnvironmentViews& environment,
                std::string& outDiagnostic) const;
        [[nodiscard]] const std::shared_ptr<const LightingFramePlan>& GetLightingPlan() const noexcept
        { return m_lightingFramePlan; }
        [[nodiscard]] const std::shared_ptr<const LocalShadowFramePlan>& GetLocalShadowPlan() const noexcept
        { return m_localShadowFramePlan; }
        [[nodiscard]] const std::shared_ptr<const LocalShadowAtlasPlan>& GetLocalShadowAtlasPlan() const noexcept
        { return m_localShadowAtlasPlan; }
        void ClearLightingPlan() noexcept
        {
            m_uploadedPlanIdentity = 0;
            m_lightingFramePlan.reset();
        }
        void ClearLocalShadowPlan() noexcept
        {
            m_uploadedPlanIdentity = 0;
            m_localShadowFramePlan.reset();
        }
        void ClearLocalShadowAtlasPlan() noexcept
        {
            m_uploadedPlanIdentity = 0;
            m_localShadowAtlasPlan.reset();
        }

    private:
        friend class SceneRendererTestAccess;
        std::shared_ptr<const LightingFramePlan> m_lightingFramePlan;
        std::shared_ptr<const LocalShadowFramePlan> m_localShadowFramePlan;
        std::shared_ptr<const LocalShadowAtlasPlan> m_localShadowAtlasPlan;
        // Set only after light, cluster and index data all reached the current frame.
        uint64 m_uploadedPlanIdentity = 0;
        uint64 m_clusterUploadIdentity = 0;
        uint64 m_localShadowAtlasGeneration = 1;
        uint64 m_localShadowAtlasConfigurationHash = 0;
    };
} // namespace RVX
