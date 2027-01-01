#pragma once

#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Features/RenderGraphBlackboard.h"
#include "Render/Passes/RenderPassRecordContext.h"

#include <memory>
#include <vector>

namespace RVX
{
    class IRayTracingPipelineProvider;
    class PipelineCache;
    class RayTracingSceneManager;
    class RenderResourceRegistry;
    class ResourceViewCache;
    class RenderSubmissionTracker;
    struct DiffuseGIFrame;
    struct IncidentDispatch;
    struct SceneGIStaticCache;
    namespace SceneGIAdaptive { class History; }
    namespace SceneGISurface { class Cache; }

    /** Composition-owned scene transport. Diffuse-only records return irradiance;
     * lit-reflection records return materialized indirect radiance. The immutable
     * record's domain must match its history and exact-baseline composite. */
    class DiffuseGI final
    {
    public:
        DiffuseGI();
        ~DiffuseGI();
        void Initialize(IRHIDevice* device, PipelineCache* pipelines,
            RayTracingSceneManager* scene, RenderResourceRegistry* resources,
            ResourceViewCache* views, RenderSubmissionTracker* submissions);
        bool Record(RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context,
            const LightingOutputs& lighting, RGTextureHandle& irradiance, std::string& error,
            RGTextureHandle* pointIrradiance = nullptr, const SceneTextures* screenSurfaces = nullptr,
            uint64 previousSurfacePresentation = 0);
        /** Reuse the exact pending environment-only scene without consuming its submission state. */
        [[nodiscard]] bool RecordSecondary(RenderFeatureGraphBuilder& graph,
            const RenderPassRecordContext& context, const LightingOutputs& lighting,
            const IncidentDispatch& dispatch) const;
        [[nodiscard]] uint64 GetResourceContentRevision() const noexcept;
        bool NotifySubmission(uint64 frameSequence, const GPUCompletionToken& completion);
        bool HasUnsubmittedFrame(uint64 frameSequence) const noexcept;
        void NotifyPresented(uint64 frameSequence) noexcept;
        /** The final presentation decision also covers other temporal participants. */
        void NotifySurfacePresented(uint64 sequence, RenderViewIdentity view, bool qualified) noexcept;
        void AbandonPresentedCandidate(uint64 frameSequence) noexcept;
        bool Composite(RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context, const LightingOutputs& lighting,
            RGTextureHandle filteredIrradiance, RGTextureHandle& output, std::string& error,
            RGTextureHandle filteredPoint = {});
        bool Filter(RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context,
            const LightingOutputs& lighting, RGTextureHandle input, RGTextureHandle& output, std::string& error,
            bool pointLayer = false);
        /** Display-only reconstruction of environment irradiance during recovery.
         * The resolved history is never replaced. Other transport domains pass through. */
        bool FilterForDisplay(RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& context,
            const LightingOutputs& lighting, RGTextureHandle input, uint32 age,
            RGTextureHandle& output, std::string& error);
        void AbandonUnsubmitted();
        void Poll();
        void ReleaseSceneTables() noexcept;
        void Shutdown();
        const RenderDiffuseGIStats& GetCompletedStats() const noexcept { return m_completed; }
    private:
        IRHIDevice* m_device = nullptr;
        PipelineCache* m_pipelines = nullptr;
        IRayTracingPipelineProvider* m_rtPipelines = nullptr;
        RayTracingSceneManager* m_scene = nullptr;
        RenderResourceRegistry* m_resources = nullptr;
        ResourceViewCache* m_views = nullptr;
        RenderSubmissionTracker* m_submissions = nullptr;
        std::vector<Ref<DiffuseGIFrame>> m_pending;
        RenderDiffuseGIStats m_completed{};
        std::unique_ptr<SceneGIStaticCache> m_sceneTables;
        std::unique_ptr<SceneGISurface::Cache> m_surfaceCache;
        std::unique_ptr<SceneGIAdaptive::History> m_adaptiveHistory;
    };
}
