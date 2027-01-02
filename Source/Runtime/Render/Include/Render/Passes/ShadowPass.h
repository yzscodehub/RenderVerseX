#pragma once

/**
 * @file ShadowPass.h
 * @brief Shadow map generation pass with CSM support
 * 
 * ShadowPass renders scene geometry to directional-light shadow maps using
 * Cascaded Shadow Maps (CSM). Point- and spot-light shadow maps are not
 * currently supported.
 */

#include "Core/MathTypes.h"
#include "Render/Lighting/LocalShadowAtlas.h"
#include "Render/Passes/IRenderPass.h"
#include "Render/Passes/DirectDrawPacketBatch.h"
#include "Render/Renderer/ShadowConstants.h"
#include "Render/Submission/RasterInstanceStream.h"
#include "Render/Submission/RenderInstanceBatchPlan.h"

#include <memory>
#include <span>
#include <string>
#include <vector>

namespace RVX
{
    class StaticLocalShadowCache;
    struct StaticLocalShadowKey;
    struct RenderPassExecutionData;
    class RenderResourceRegistry;
    class RenderScene;
    class MaterialSystem;
    class PipelineCache;
    class RenderDeformationFrameResources;
    struct DirectionalShadowCascadeBindingSnapshot;
    struct RenderPassFrameSnapshot;
    struct ObjectConstantBinding;

    /**
     * @brief Cascade info for CSM
     */
    struct ShadowCascade
    {
        Mat4 viewProjection;
        float splitDepth = 0.0f;
        Vec2 lightSpaceCenter{0.0f, 0.0f};
        float stableExtent = 0.0f;
        float texelWorldSize = 0.0f;
    };

    /**
     * @brief Shadow pass configuration
     */
    struct ShadowPassConfig
    {
        uint32_t shadowMapSize = 2048;       // Shadow map resolution
        uint32_t numCascades = 4;            // Number of CSM cascades
        float maxDistance = 200.0f;          // Maximum camera distance covered by CSM
        float cascadeSplitLambda = 0.95f;    // PSSM split scheme parameter
        float shadowBias = 0.005f;           // Depth bias to reduce shadow acne
        float normalBias = 0.02f;            // Normal offset bias
        float filterRadiusTexels = 1.0f;     // PCF radius in shadow-map texels
        float casterDepthBias = 0.0f;         // Raster depth bias when writing shadow maps
        float casterSlopeScaledDepthBias = 0.0f; // Slope-scaled raster bias for shadow casters
        float casterDepthBiasClamp = 0.0f;    // Reserved for future clamp capability; sanitized to 0 for now
        bool stabilizeCascades = true;        // Snap cascades to shadow texels
        float cascadeBlendRatio = 0.05f;      // Fraction of cascade span used for transition fade
        bool rayTracedTemporalAccumulation = true; // Enable RT shadow history blending when the view is stable
        float rayTracedLightAngularRadius = 0.00465f; // Directional-light angular radius in radians (~sun disk)
        uint32_t rayTracedSamplesPerPixel = 1; // Per-pixel RT shadow rays, clamped to [1, 8]
        float rayTracedTemporalBlendFactor = 0.75f; // Weight of previous RT shadow mask in [0, 0.95]
        float rayTracedHistoryDepthThreshold = 0.01f; // Clip-space depth delta allowed for RT history reprojection
        float rayTracedHistoryNormalThreshold = 0.85f; // Minimum normal dot product allowed for RT history reprojection
        float rayTracedHistoryVelocityRejectionScale = 8.0f; // Reduces RT shadow history weight in moving regions
        uint32_t rayTracedInstanceMask = 0xFF; // Instance visibility mask used by RT shadow rays
        RayTracedShadowMode rayTracedShadowMode = RayTracedShadowMode::ComplementRaster; // RT mask composition strategy
    };

    /**
     * @brief Shadow map generation pass
     * 
     * Generates shadow maps for scene lights.
     * 
     * Key characteristics:
     * - Runs before opaque pass (priority 200)
     * - Renders depth-only to shadow maps
     * - Supports CSM for directional lights
     */
    class ShadowPass : public IRenderPass
    {
    public:
        ShadowPass();
        ~ShadowPass() override;

        // =========================================================================
        // IRenderPass Interface
        // =========================================================================

        const char* GetName() const override { return "ShadowPass"; }
        
        int32_t GetPriority() const override { return 200; }  // Before opaque
        
        RenderGraphPassType GetPassType() const override { return RenderGraphPassType::Graphics; }

        void AddToGraph(RenderGraph& graph,
                        const RenderPassRecordContext& context) override;

        // =========================================================================
        // Configuration
        // =========================================================================

        void SetResources(PipelineCache* pipelineCache,
                          MaterialSystem* materialSystem = nullptr);
        void SetResourceRegistry(const RenderResourceRegistry* registry);
        void SetConfig(const ShadowPassConfig& config);
        /** Bind the renderer's retained atlas and synchronized RenderContext slot for graph definition.
         *  Pass nullptr and RVX_INVALID_INDEX to detach. */
        void SetStaticLocalShadowCache(StaticLocalShadowCache* cache, uint32 frameSlot) noexcept;

        /**
         * @brief Get cascade info for shader binding
         */
        const std::vector<ShadowCascade>& GetCascades() const { return m_cascades; }
        const ShadowPassConfig& GetConfig() const { return m_config; }

        RGTextureHandle GetShadowMapTextureHandle() const { return m_shadowMapTextureHandle; }
        const std::vector<RGTextureHandle>& GetCascadeTextureHandles() const { return m_cascadeTextureHandles; }
        const ShadowPassStats& GetStats() const
        {
            return m_publishedRecordResults
                ? m_publishedRecordResults->shadowStats : m_stats;
        }
        [[nodiscard]] DirectRasterMutationSnapshot GetDirectMutationSnapshot() const noexcept
        {
            return m_directInstanceStreamCache ? m_directInstanceStreamCache->GetMutationSnapshot()
                                               : DirectRasterMutationSnapshot{};
        }
        void PublishRecordResults(
            const std::shared_ptr<RenderPassRecordResults>& results,
            const RenderPassRecordIdentity& expectedIdentity)
        {
            if (results != nullptr && results->identity == expectedIdentity)
            {
                m_publishedRecordResults = results;
            }
        }

        void SetEnabled(bool enabled);
        bool IsRequestedEnabled() const override { return m_enabled; }
        bool IsSupported() const override;
        const std::string& GetUnsupportedReason() const override { return m_unsupportedReason; }
        bool IsEnabled() const override { return IsRequestedEnabled() && IsSupported(); }

    private:
        struct ValidatedCaster;
        struct CasterPreflight;
        struct PlannedShadowDraw;

        [[nodiscard]] bool BuildStaticLocalShadowKey(const RenderPassExecutionData& execution,
                                                     const CasterPreflight& preflight,
                                                     StaticLocalShadowKey& output) const;
        void Setup(RenderGraphBuilder& builder, const ViewData& view) override;
        void Execute(RHICommandContext& ctx, const ViewData& view) override;
        void InitializeGraphRecorder(
            const RenderScene* scene,
            std::shared_ptr<RasterInstanceStreamCache> directInstanceStreamCache,
            std::shared_ptr<const RenderDeformationFrameResources>
                deformationResources,
            const RenderPassRecordIdentity& recordIdentity);
        void CalculateCascades(const ViewData& view,
                               const PrimaryDirectionalLightRecordInput& primaryLight);
        void Setup(RenderGraphBuilder& builder,
                   const ViewData& view,
                   const PrimaryDirectionalLightRecordInput& primaryLight,
                   const LocalShadowAtlasPlan* localShadowAtlasPlan = nullptr,
                   const RenderPassFrameSnapshot* snapshot = nullptr);
        void Execute(RenderGraphPassContext& context,
                     const ViewData& view,
                     const PrimaryDirectionalLightRecordInput& primaryLight);
        void RenderCascade(RenderGraphPassContext& context,
                           const ViewData& view,
                           uint32_t cascadeIndex,
                           const PrimaryDirectionalLightRecordInput& primaryLight);
        bool BuildPlannedShadowDraws(RenderGraphBuilder& builder,
                                     const ViewData& view,
                                     const DirectDrawPacketBatchBuildResult& direct,
                                     bool localShadowPipelinesRequired);
        bool BuildCascadeFrameBindings(
            RenderGraphBuilder& builder,
            const ViewData& view,
            const PrimaryDirectionalLightRecordInput& primaryLight);
        bool BuildLocalShadowFrameBindings(
            RenderGraphBuilder& builder,
            const ViewData& view,
            const LocalShadowAtlasPlan& localShadowAtlasPlan);
        bool PrepareSharedCasterState(
            RenderGraphBuilder& builder,
            const ViewData& view,
            bool localShadowPipelinesRequired,
            const RenderPassFrameSnapshot* snapshot);
        bool RecordLocalShadowPage(
            RHICommandContext& context,
            const LocalShadowAtlasPage& page,
            uint32& outDrawCount,
            std::string& outDiagnostic) const;
        [[nodiscard]] bool HasPreparedLocalShadowCasterState() const noexcept;
        bool PrepareDirectInstanceStream(RenderGraphBuilder& builder,
                                         const ViewData& view,
                                         const DirectDrawPacketBatchBuildResult& direct);
        [[nodiscard]] bool ValidateCasters(const ViewData& view, const DirectDrawPacketBatch& batch,
                                           std::vector<ValidatedCaster>& casters);
        [[nodiscard]] bool TryPlanInstancedDraws(
            RenderGraphBuilder& builder, const ViewData& view,
            bool localShadowPipelinesRequired, std::span<const ValidatedCaster> casters);

        StaticLocalShadowCache* m_staticLocalShadowCache = nullptr;
        uint32 m_staticLocalShadowFrameSlot = RVX_INVALID_INDEX;
        bool m_enabled = false;
        mutable std::string m_unsupportedReason = "ShadowPass has not been configured";
        const RenderResourceRegistry* m_resourceRegistry = nullptr;
        PipelineCache* m_pipelineCache = nullptr;
        MaterialSystem* m_materialSystem = nullptr;
        const RenderScene* m_renderScene = nullptr;

        ShadowPassConfig m_config;

        std::vector<ShadowCascade> m_cascades;

        // Shadow map resources
        RGTextureHandle m_shadowMapTextureHandle;
        std::vector<RGTextureHandle> m_cascadeTextureHandles;
        std::vector<RGTextureViewHandle> m_cascadeViewHandles;
        std::vector<PlannedShadowDraw> m_plannedShadowDraws;
        std::unique_ptr<CasterPreflight> m_casterPreflight;
        std::unique_ptr<DirectionalShadowCascadeBindingSnapshot>
            m_cascadeFrameBindings;
        /** Immutable set-0 pages matching the sealed local atlas page order. */
        std::unique_ptr<DirectionalShadowCascadeBindingSnapshot>
            m_localShadowFrameBindings;
        std::vector<uint32> m_localShadowPageIndices;
        uint64 m_localShadowAtlasPlanIdentity = 0;
        uint64 m_localShadowAtlasGeneration = 0;
        RGBufferHandle m_directInstanceHandle;
        RGBufferHandle m_directInstanceIndexHandle;
        RGBufferHandle m_currentPaletteReadHandle;
        RGBufferHandle m_previousPaletteReadHandle;
        std::shared_ptr<RasterInstanceStreamCache> m_directInstanceStreamCache =
            std::make_shared<RasterInstanceStreamCache>();
        RasterInstanceStream m_directInstanceStream;
        bool m_directInstancingPreflightFailed = false;
        bool m_shadowDrawPreflightValid = false;
        bool m_localShadowPipelinePreflightValid = false;
        RenderPassRecordIdentity m_recordIdentity{};
        std::shared_ptr<const RenderDeformationFrameResources>
            m_deformationResources;
        ShadowPassStats m_stats;
        std::shared_ptr<RenderPassRecordResults> m_publishedRecordResults;
    };

} // namespace RVX
