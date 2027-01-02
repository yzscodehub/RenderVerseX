#pragma once

/**
 * @file PipelineCache.h
 * @brief Pipeline cache for managing graphics pipelines and frame/object sets
 *
 * PipelineCache handles:
 * - Runtime shader-program loading through an injected provider
 * - Stable frame/object/material descriptor set layouts
 * - Graphics pipeline creation and caching
 * - Frame and object constant buffer management
 */

#include "Core/Assert.h"
#include "Core/MathTypes.h"
#include "Render/Material/MaterialClassification.h"
#include "Render/Pipelines/DeferredLightingPipelines.h"
#include "Render/Pipelines/LightingEffectPipelines.h"
#include "Render/Pipelines/MaterialPipelineLayout.h"
#include "Render/Pipelines/PipelineStateStore.h"
#include "Render/Pipelines/RasterBindingTypes.h"
#include "Render/Renderer/ShadowConstants.h"
#include "RenderContracts/RenderFrameTypes.h"
#include "RHI/RHI.h"

#include <array>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace RVX
{
    // Forward declarations
    struct GPUCompletionToken;
    class IShaderProgramProvider;
    class IRayTracingPipelineProvider;
    class IRayTracingPipelines;
    class IToneBloomPipelineProvider;
    class IRasterPipelines;
    enum class ShadowDepthPipelineUsage : uint8;
    struct RasterPipelineBinding;
    struct RasterPipelineFeedback;
    struct RasterPipelineInputs;
    class IToneBloomPipelines;
    class IPostProcessPipelines;
    class IPostProcessPipelineProvider;
    class RenderGraphPassContext;
    class RenderSubmissionTracker;
    class RenderSubmissionResourceBatch;
    class RenderRetirementQueue;
    class RenderShaderProgramLoader;
    class FrameBindingResources;
    class ClusteredLighting;
    class ObjectConstantBindings;
    struct ShaderProgramMetadata;
    struct GPUSceneRasterResourceSnapshot;
    struct ViewData;

    struct PipelineCacheConfig
    {
        RHIFormat renderTargetFormat = RHIFormat::RGBA8_UNORM;
        RHIFormat postProcessIntermediateFormat = RHIFormat::RGBA8_UNORM;
        RHIFormat toneMappingOutputFormat = RHIFormat::RGBA8_UNORM;
        RHIFormat depthStencilFormat = RHIFormat::D32_FLOAT;
        bool reverseZ = false;
        std::filesystem::path manifestDirectory;
    };

    struct PipelineCacheStats
    {
        uint64 lastPipelineStateHash = 0;
        uint64 opaquePipelineHash = 0;
        uint64 maskedPipelineHash = 0;
        uint64 transparentPipelineHash = 0;
        uint64 weightedBlendedOITAccumulationPipelineHash = 0;
        uint64 weightedBlendedOITCompositePipelineHash = 0;
        uint64 skyboxPipelineHash = 0;
        uint64 toneMappingPipelineHash = 0;
        uint64 screenSpaceOutlinePipelineHash = 0;
        uint64 screenSpaceOutlineVerifierPipelineHash = 0;
        uint64 bloomPipelineHash = 0;
        uint64 opaqueSceneColorPyramidPipelineHash = 0;
        uint64 gtaoSurfacePipelineHash = 0;
        uint64 gtaoHorizonPipelineHash = 0;
        uint64 gtaoBilateralHorizontalPipelineHash = 0;
        uint64 gtaoBilateralVerticalPipelineHash = 0;
        uint64 gtaoTemporalPipelineHash = 0;
        uint64 ssrHiZBasePipelineHash = 0;
        uint64 ssrHiZReducePipelineHash = 0;
        uint64 ssrTracePipelineHash = 0;
        uint64 ssrResolvePipelineHash = 0;
        uint64 colorGradingPipelineHash = 0;
        uint64 chromaticAberrationPipelineHash = 0;
        uint64 filmGrainPipelineHash = 0;
        uint64 fxaaPipelineHash = 0;
        uint64 taaResolvePipelineHash = 0;
        uint64 vignettePipelineHash = 0;
        uint64 uiPipelineHash = 0;
        uint32 pipelineCreateCount = 0;
        uint32 pipelineCacheHitCount = 0;
        uint32 pipelineCacheMissCount = 0;
        bool manifestLoaded = false;
        bool manifestValid = false;
        bool manifestInvalidated = false;
    };

    /**
     * @brief Pipeline cache for graphics pipelines
     *
     * The default material pipeline uses three descriptor sets:
     * set 0 = frame, set 1 = object, set 2 = material.
     */
    class PipelineCache
    {
    public:
        // Compatibility constructors are defined in RenderComposition. A
        // Foundation consumer supplies its pipeline family explicitly.
        PipelineCache();
        explicit PipelineCache(IShaderProgramProvider& shaderProgramProvider);
        PipelineCache(std::unique_ptr<IToneBloomPipelines> toneBloom,
                      std::unique_ptr<IDeferredLightingPipelines> deferredLighting,
                      std::unique_ptr<IRayTracingPipelines> rayTracing,
                      std::unique_ptr<IRasterPipelines> raster,
                      std::unique_ptr<IPostProcessPipelines> postProcess);
        PipelineCache(IShaderProgramProvider& shaderProgramProvider,
                      std::unique_ptr<IToneBloomPipelines> toneBloom,
                      std::unique_ptr<IDeferredLightingPipelines> deferredLighting,
                      std::unique_ptr<IRayTracingPipelines> rayTracing,
                      std::unique_ptr<IRasterPipelines> raster,
                      std::unique_ptr<IPostProcessPipelines> postProcess);
        ~PipelineCache();

        PipelineCache(const PipelineCache&) = delete;
        PipelineCache& operator=(const PipelineCache&) = delete;

        // =====================================================================
        // Initialization
        // =====================================================================

        /**
         * @brief Initialize the pipeline cache
         * @param device RHI device
         * @param shaderDir Directory containing shader files
         * @return true if initialization succeeded
         */
        bool Initialize(IRHIDevice* device, const std::string& shaderDir);

        /**
         * @brief Shutdown and release resources
         */
        void Shutdown();

        /** @brief Transfer replaced descriptor snapshots using exact submission evidence. */
        void RetireOwnerSnapshots(const GPUCompletionToken& completion,
                                  RenderRetirementQueue& retirement);

        /** @brief Completion evidence for the private paged object upload arena. */
        void SetObjectConstantSubmissionTracker(RenderSubmissionTracker* tracker) noexcept;
        /** Pin an allocated object page in the current recording, or return null.
         * Frozen commands and each graph replay must independently hold the lease
         * through retirement. Discard cached commands when the timeline changes. */
        [[nodiscard]] std::shared_ptr<const void> PinRecordedObjectPage(RHIBuffer* buffer);
        /** Validate the original submitted lease before each read-only replay.
         * A successful query does not transfer ownership to the replay graph. */
        [[nodiscard]] bool IsRecordedObjectPageReusable(
            RHIBuffer* buffer, const std::shared_ptr<const void>& pin) const noexcept;
        [[nodiscard]] bool NotifyObjectConstantSubmission(const GPUCompletionToken& completion) noexcept;
        void ReleaseUnsubmittedObjectConstants() noexcept;

        /** Upload one immutable, 256-byte aligned constant buffer during graph setup.
         * Retain the returned buffer through submission. Without a tracker each
         * call allocates independent storage. A failed upload returns null. */
        [[nodiscard]] RHIBufferRef CreateRecordingConstants(
            const char* debugName, std::span<const std::byte> payload) const;

        /**
         * @brief Check if initialized
         */
        bool IsInitialized() const { return m_initialized; }

        /**
         * @brief Configure pipeline cache inputs. Must be called before Initialize().
         */
        void SetConfig(const PipelineCacheConfig& config);

        const PipelineCacheConfig& GetConfig() const { return m_config; }
        const PipelineCacheStats& GetStats() const { return m_stats; }
        const std::string& GetLastError() const { return m_lastError; }

        uint64 GetPipelineStateHashForVariant(MaterialPipelineVariant variant) const;

        static constexpr const char* GetManifestFileName() { return "PipelineCacheManifest.txt"; }
        static constexpr RHIFormat GetDefaultDepthStencilFormat() { return RHIFormat::D32_FLOAT; }
        static constexpr float GetDepthClearValue(bool reverseZ) { return reverseZ ? 0.0f : 1.0f; }
        static RHIDepthStencilState BuildDepthStencilState(bool reverseZ, bool depthWrite);
        static constexpr RHIFormat GetWeightedBlendedOITAccumulationFormat()
        {
            return RHIFormat::RGBA16_FLOAT;
        }
        static constexpr RHIFormat GetWeightedBlendedOITRevealageFormat()
        {
            return RHIFormat::R16_FLOAT;
        }
        static constexpr RHIFormat GetWeightedBlendedOITReactiveMaskFormat()
        {
            return RHIFormat::R8_UNORM;
        }
        /** Exact independent blend ABI shared by mesh and particle contributors. */
        static RHIBlendState BuildWeightedBlendedOITAccumulationBlendState();
        float GetDepthClearValue() const { return GetDepthClearValue(m_config.reverseZ); }

        // =====================================================================
        // Pipeline Access
        // =====================================================================

        /**
         * @brief Get the default opaque pipeline
         * @return Graphics pipeline or nullptr if not available
         */
        RHIPipeline* GetOpaquePipeline() const { return m_opaquePipeline.Get(); }

        /**
         * @brief Get the alpha-masked pipeline
         * @return Graphics pipeline or nullptr if not available
         */
        RHIPipeline* GetMaskedPipeline() const { return m_maskedPipeline.Get(); }

        /**
         * @brief Get the alpha-blended transparent pipeline
         * @return Graphics pipeline or nullptr if not available
         */
        RHIPipeline* GetTransparentPipeline() const { return m_transparentPipeline.Get(); }
        [[nodiscard]] RHISamplerRef GetEnvironmentIBLSamplerRef() const;

        /**
         * @brief Get a pipeline for a material variant
         */
        RHIPipeline* GetPipelineForVariant(MaterialPipelineVariant variant) const;
        RHIPipeline* GetPipelineForVariant(MaterialPipelineVariant variant, RHIFormat renderTargetFormat);
        RHIPipeline* GetPipelineForVariant(MaterialPipelineVariant variant,
                                           RHIFormat renderTargetFormat,
                                           DefaultLitDirectVertexInputMode inputMode,
                                           MaterialCullMode cullMode = MaterialCullMode::Back,
                                           bool reverseWinding = false,
                                           bool materialTransport = false);
        /**
         * Get the transparent HDR + reactive-mask MRT pipeline for the exact
         * material blend policy.  This is intentionally separate from the
         * legacy one-target Transparent variant.
         */
        RHIPipeline* GetTransparentMrtPipeline(
            RHIFormat hdrFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            MaterialBlendMode blendMode,
            bool materialTransport = false);
        /**
         * Graph-owned weighted-blended accumulation for eligible mesh draws.
         * The attachment ABI is fixed to RGBA16_FLOAT accumulation followed by
         * R16_FLOAT revealage; routing is resolved before this API is called.
         */
        RHIPipeline* GetWeightedBlendedOITAccumulationPipeline(
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        /**
         * Fullscreen resolve into a distinct RGBA16_FLOAT scene-HDR target and
         * an R8_UNORM reactive mask combined with the existing mask by max.
         */
        RHIPipeline* GetWeightedBlendedOITCompositePipeline(
            RHIFormat sceneHDRFormat = RHIFormat::RGBA16_FLOAT);
        RHIPipeline* GetGPUDrivenPipelineForVariant(
            MaterialPipelineVariant variant,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipeline* GetInstancedMaterialPipelineForVariant(
            MaterialPipelineVariant variant,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);

        /**
         * @brief Get the GPU-scene raster pipeline for opaque or masked materials.
         *
         * This uses a private set-1 layout and never mutates the Direct/Tier1
         * object descriptor set or its instance-buffer binding.
         */
        RHIPipeline* GetGPUScenePipelineForVariant(MaterialPipelineVariant variant,
                                                    RHIFormat renderTargetFormat,
                                                    MaterialCullMode cullMode = MaterialCullMode::Back,
                                                    bool reverseWinding = false);
        /** @brief GPU-scene opaque pipeline sourcing scalar material parameters per instance. */
        RHIPipeline* GetGPUSceneInstancedMaterialPipelineForVariant(
            MaterialPipelineVariant variant,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);

        /**
         * @brief Forward HDR pipelines that also export canonical surface data.
         *
         * The attachment ABI is scene HDR, RGBA8 oct-normal/roughness/metallic,
         * R32_UINT material-table identity, RGBA16F pre-exposed base indirect
         * specular, and RGBA16F dimensionless specular response. These
         * variants are selected only when a typed screen-space consumer needs
         * exact surface data for the view.
         */
        RHIPipeline* GetForwardSurfaceDataPipelineForVariant(
            MaterialPipelineVariant variant,
            RHIFormat renderTargetFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false,
            bool materialTransport = false);
        RHIPipeline* GetGPUDrivenForwardSurfaceDataPipelineForVariant(
            MaterialPipelineVariant variant,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipeline* GetInstancedMaterialForwardSurfaceDataPipelineForVariant(
            MaterialPipelineVariant variant,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipeline* GetGPUSceneForwardSurfaceDataPipelineForVariant(
            MaterialPipelineVariant variant,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipeline*
        GetGPUSceneInstancedMaterialForwardSurfaceDataPipelineForVariant(
            MaterialPipelineVariant variant,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);

        [[nodiscard]] bool IsForwardSurfaceDataPipelineFamilyReady()
            const noexcept
        {
            return m_initialized && m_forwardSurfaceDataPixelShader &&
                   m_materialLayout.GetLayout();
        }

        /**
         * @brief Deferred GBuffer pipelines using the canonical four-target ABI.
         *
         * The formats are fixed by the renderer contract: RGBA8_UNORM_SRGB,
         * RGBA8_UNORM, RGBA16_FLOAT and R32_UINT. Only opaque and masked
         * StandardLit packets may select this family.
         */
        RHIPipeline* GetGBufferPipelineForVariant(
            MaterialPipelineVariant variant,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipeline* GetGPUDrivenGBufferPipelineForVariant(
            MaterialPipelineVariant variant,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipeline* GetInstancedMaterialGBufferPipelineForVariant(
            MaterialPipelineVariant variant,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipeline* GetGPUSceneGBufferPipelineForVariant(
            MaterialPipelineVariant variant,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipeline* GetGPUSceneInstancedMaterialGBufferPipelineForVariant(
            MaterialPipelineVariant variant,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);

        [[nodiscard]] bool IsGBufferPipelineFamilyReady() const noexcept
        {
            return m_initialized && m_gBufferPixelShader && m_materialLayout.GetLayout();
        }

        /**
         * @brief Return the deferred opaque-lighting compute pipeline.
         *
         * The pipeline is created lazily so compatibility-path startup never
         * requests a compute pipeline.  DX12, Vulkan, and Metal callers must
         * treat a null result as a required deferred-recipe failure.
         */
        [[nodiscard]] IDeferredLightingPipelineProvider* GetDeferredLightingPipelines() noexcept
        {
            return m_deferredLighting.get();
        }
        RHIPipeline* GetDeferredLightingPipeline();
        /** Opt-in cooked variant exporting exact indirect diffuse at UAV 27/28. */
        RHIPipeline* GetDeferredDiffuseSurfacePipeline();
        RHIPipeline* GetDiffuseGIPipeline();
        RHIPipeline* GetDiffuseGICompositePipeline();
        RHIPipeline* GetDiffuseGISpatialPipeline();
        RHIDescriptorSetLayout* GetDiffuseGISpatialSetLayout() const;
        RHIDescriptorSetLayout* GetDiffuseGICompositeSetLayout() const;
        RHIShaderTable* GetDiffuseGIShaderTable() const;
        RHIDescriptorSetLayout* GetDiffuseGISetLayout() const;
        RHIDescriptorSetLayout* GetDeferredDiffuseSurfaceSetLayout() const;

        /** @brief Descriptor layout for deferred GBuffer SRVs and HDR UAV. */
        RHIDescriptorSetLayout* GetDeferredLightingSetLayout() const;

        /** @brief True only after a native deferred-lighting compute pipeline exists. */
        [[nodiscard]] bool IsDeferredLightingPipelineReady() const noexcept;

        /**
         * @brief Return the four cooked compute programs that realize the
         * froxel volumetric-lighting primitive.
         *
         * The family is created lazily because compatibility backends may not
         * expose compute.  A non-null program is never a placeholder: every
         * stage owns a concrete descriptor ABI and records an actual dispatch.
         */
        [[nodiscard]] ILightingEffectPipelines* GetLightingEffectPipelines() const noexcept
        {
            return m_deferredLighting ? &m_deferredLighting->GetEffects() : nullptr;
        }

        RHIPipeline* GetFroxelVolumetricInjectionPipeline();
        RHIPipeline* GetFroxelVolumetricIntegrationPipeline();
        RHIPipeline* GetFroxelVolumetricTemporalPipeline();
        RHIPipeline* GetFroxelVolumetricCompositePipeline();
        RHIDescriptorSetLayout* GetFroxelVolumetricSetLayout() const;
        RHIPipelineLayout* GetFroxelVolumetricLayout() const;
        [[nodiscard]] bool IsFroxelVolumetricPipelineReady() const noexcept;

        /** Fixed HDR producer binding ABI for pre-exposure state and GTAO visibility. */
        static constexpr uint32 DefaultLitExposureStateBinding = MaterialPipelineLayout::DefaultLitExposureStateBinding;
        static constexpr uint32 DefaultLitAmbientOcclusionBinding = MaterialPipelineLayout::DefaultLitAmbientOcclusionBinding;
        static constexpr uint32 DefaultLitOpaqueSceneColorPyramidBinding = MaterialPipelineLayout::DefaultLitOpaqueSceneColorPyramidBinding;
        static constexpr uint32 DefaultLitLocalShadowAtlasBinding = MaterialPipelineLayout::DefaultLitLocalShadowAtlasBinding;
        /**
         * Immutable froxel-scattering/transmittance Texture3D SRV.  The
         * texture is sampled by transparent, water, and particle raster work
         * through the existing frame-set linear-clamp sampler at s13.
         */
        static constexpr uint32 DefaultLitFroxelVolumetricLightingBinding = MaterialPipelineLayout::DefaultLitFroxelVolumetricLightingBinding;
        /**
         * Canonical R32_FLOAT transmission-depth pyramid paired with the
         * opaque scene-color pyramid. ThinTransmission uses integer loads and
         * intentionally consumes no sampler pair for this binding.
         */
        static constexpr uint32 DefaultLitTransmissionDepthPyramidBinding = MaterialPipelineLayout::DefaultLitTransmissionDepthPyramidBinding;
        /**
         * Strong immutable fallback for non-volumetric/identity paths.  The
         * texel is exactly (0, 0, 0, 1) in RGBA16F and has Texture3D shape.
         */
        [[nodiscard]] RHITextureViewRef GetNeutralVolumetricLightingView() const;
        static constexpr uint32 DeferredLightingExposureStateBinding = RVX_DEFERRED_LIGHTING_EXPOSURE_STATE_BINDING;
        static constexpr uint32 DeferredLightingAmbientOcclusionBinding = RVX_DEFERRED_LIGHTING_AMBIENT_OCCLUSION_BINDING;
        static constexpr uint32 DeferredLightingLocalShadowAtlasBinding = RVX_DEFERRED_LIGHTING_LOCAL_SHADOW_ATLAS_BINDING;
        static constexpr uint32 DeferredLightingBaseIndirectSpecularBinding = RVX_DEFERRED_LIGHTING_BASE_INDIRECT_SPECULAR_BINDING;
        static constexpr uint32 DeferredLightingSpecularResponseBinding = RVX_DEFERRED_LIGHTING_SPECULAR_RESPONSE_BINDING;
        static constexpr uint32 DeferredLightingReflectionGuideBinding = RVX_DEFERRED_LIGHTING_REFLECTION_GUIDE_BINDING;
        static constexpr uint32 SkyboxExposureStateBinding = 3u;

        RHIPipeline* GetExposureHistogramClearPipeline();
        RHIPipeline* GetExposureHistogramBuildPipeline();
        RHIPipeline* GetExposureAdaptationPipeline();
        RHIDescriptorSetLayout* GetExposureComputeSetLayout() const;
        [[nodiscard]] bool IsExposureComputePipelineReady() const noexcept;

        /**
         * @brief Get the depth-only pipeline for depth prepass
         * @return Depth-only pipeline or nullptr if not available
         */
        RHIPipeline* GetDepthOnlyPipeline() const { return m_depthOnlyPipeline.Get(); }
        RHIPipeline* GetDepthOnlyPipeline(
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        /** @brief Get the alpha-masked depth-only pipeline. */
        RHIPipeline* GetMaskedDepthOnlyPipeline() const
        {
            return m_maskedDepthOnlyPipeline.Get();
        }
        RHIPipeline* GetMaskedDepthOnlyPipeline(
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipeline* GetGPUDrivenDepthOnlyPipeline(
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        /** @brief Get the GPU-scene depth-only raster pipeline. */
        RHIPipeline* GetGPUSceneDepthOnlyPipeline(
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);

        /** @brief Whether the independent GPU-scene raster shader/layout substrate is usable. */
        [[nodiscard]] bool IsGPUSceneRasterReady() const;
        /** @brief Why the optional GPU-scene raster substrate is unavailable. Empty when ready. */
        [[nodiscard]] const std::string& GetGPUSceneRasterUnavailableReason() const
        {
            return m_gpuSceneRasterUnavailableReason;
        }

        /**
         * @brief Get the shadow-map depth-only pipeline for caster raster bias
         */
        RHIPipeline* GetShadowDepthPipeline(const ShadowDepthBiasState& biasState);
        RHIPipeline* GetShadowDepthPipeline(
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        /** @brief Alpha-tested shadow depth pipeline with material set 2. */
        RHIPipeline* GetMaskedShadowDepthPipeline(
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipeline* GetInstancedShadowDepthPipeline(
            const ShadowDepthBiasState& biasState,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);

        /**
         * @brief Forward-Z depth-only pipelines dedicated to local-light atlases.
         *
         * These pipelines deliberately ignore the renderer's main-view
         * reverse-Z setting. LocalShadowAtlas owns a fixed forward-Z [0,1]
         * producer/receiver contract, so sharing the directional-shadow PSO
         * would make the caster compare disagree with its clear and sampler.
         */
        RHIPipeline* GetLocalShadowDepthPipeline(
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipeline* GetMaskedLocalShadowDepthPipeline(
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipeline* GetInstancedLocalShadowDepthPipeline(
            const ShadowDepthBiasState& biasState,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        static ShadowDepthBiasState SanitizeShadowDepthBiasState(const ShadowDepthBiasState& biasState);

        /**
         * @brief Get the procedural skybox fullscreen pipeline
         */
        RHIPipeline* GetSkyboxPipeline() const { return m_skyboxPipeline.Get(); }
        RHIPipeline* GetSkyboxPipeline(RHIFormat outputFormat);
        RHIPipeline* GetSkyboxPipeline(RHIFormat outputFormat, bool depthTest);

        /**
         * @brief Get the fullscreen ToneMapping post-process pipeline
         */
        RHIPipeline* GetToneMappingPipeline() const;
        [[nodiscard]] IRayTracingPipelineProvider* GetRayTracingPipelineProvider() const noexcept;
        IToneBloomPipelineProvider* GetToneBloomPipelines() noexcept;
        IPostProcessPipelineProvider* GetPostProcessPipelines() noexcept;
        [[nodiscard]] RasterPipelineBinding GetRasterPipelineBinding(
            const RHIPipeline* pipeline) const;
        RHIPipeline* GetToneMappingPipeline(RHIFormat outputFormat);

        /**
         * @brief Get the typed HDR ToonLit screen-space outline pipeline.
         *
         * Screen-space outlines are defined only for the scene-linear
         * RGBA16_FLOAT surface consumed before ToneMapping. Other output
         * formats are rejected rather than silently changing color domains.
         */
        RHIPipeline* GetScreenSpaceOutlinePipeline(RHIFormat outputFormat);

        /**
         * @brief Get the qualification-only R8 mask verifier for screen-space outlines.
         *
         * This pipeline is intentionally separate from the visible outline
         * pass. It writes 0 for unchanged pixels, 1 for changed ToonLit pixels,
         * and 2 for changed non-Toon pixels.
         */
        RHIPipeline* GetScreenSpaceOutlineVerifierPipeline(RHIFormat outputFormat);

        /**
         * @brief Get the fullscreen Bloom post-process pipeline.
         *
         * Bloom owns a narrow descriptor ABI because its final composite
         * samples the source HDR plus three pyramid levels. Tone mapping
         * continues to use the smaller exposure post-process layout.
         */
        RHIPipeline* GetBloomPipeline() const;
        RHIPipeline* GetBloomPipeline(RHIFormat outputFormat);

        /** @brief Build the late opaque-scene color pyramid for refraction. */
        RHIPipeline* GetOpaqueSceneColorPyramidPipeline(
            RHIFormat outputFormat = RHIFormat::RGBA16_FLOAT);

        /**
         * Build the conservative canonical R32 transmission-depth pyramid.
         * It reuses the opaque color-pyramid fullscreen descriptor and layout
         * ABI: b0 SourceParameters, t1 source, s2 reserved.
         */
        RHIPipeline* GetTransmissionDepthPyramidPipeline();

        /** Fixed RG16F motion + R8 reactive + R32F paired depth, prepared before execution. */
        RHIPipeline* GetTransparentTemporalResolvePipeline(bool allowHistory = true);
        RHIPipeline* GetTransparentTemporalCandidateResolvePipeline();
        RHIDescriptorSetLayout* GetTransparentTemporalCandidateResolveSetLayout() const;
        /** Raw RGBA16F motion/contribution/depth + R32_UINT candidates + R16F layers.
         * Not final admitted temporal inputs; single-sample, read-only depth. */
        RHIPipeline* GetTransparentTemporalRasterPipeline(
            DefaultLitDirectVertexInputMode inputMode, MaterialCullMode cullMode,
            bool reverseWinding = false, bool weighted = false);
        RHIDescriptorSetLayout* GetTransparentTemporalResolveSetLayout() const;

        /**
         * @brief Get the fail-closed Ground Truth Ambient Occlusion pipeline family.
         *
         * Surface preparation preserves exact device depth in R32_FLOAT.
         * Horizon, bilateral, and temporal visibility fields are
         * contractually R8_UNORM; callers cannot select arbitrary output
         * formats.
         */
        RHIPipeline* GetGTAOSurfacePipeline() const;
        RHIPipeline* GetGTAOHorizonPipeline() const;
        RHIPipeline* GetGTAOBilateralHorizontalPipeline() const;
        RHIPipeline* GetGTAOBilateralVerticalPipeline() const;
        RHIPipeline* GetGTAOTemporalPipeline() const;

        /** @brief Fail-closed Hi-Z screen-space reflection pipeline family. */
        RHIPipeline* GetSSRHiZBasePipeline() const;
        RHIPipeline* GetSSRHiZReducePipeline() const;
        RHIPipeline* GetSSRTracePipeline() const;
        RHIPipeline* GetSSRResolvePipeline() const;

        /**
         * @brief Get the camera/depth motion-vector pipeline
         */
        RHIPipeline* GetCameraVelocityPipeline() const;
        RHIPipeline* GetCameraVelocityPipeline(RHIFormat outputFormat);

        /**
         * @brief Get the object motion-vector pipeline
         */
        RHIPipeline* GetObjectVelocityPipeline() const { return m_objectVelocityPipeline.Get(); }
        RHIPipeline* GetObjectVelocityPipeline(RHIFormat outputFormat);
        RHIPipeline* GetObjectVelocityPipeline(
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipeline* GetMaskedObjectVelocityPipeline() const { return m_maskedObjectVelocityPipeline.Get(); }
        RHIPipeline* GetMaskedObjectVelocityPipeline(RHIFormat outputFormat);
        RHIPipeline* GetMaskedObjectVelocityPipeline(
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);

        /**
         * @brief Get the fullscreen alpha-composite pipeline for ray-traced reflections
         */
        RHIPipeline* GetRayTracedReflectionCompositePipeline() const;
        RHIPipeline* GetRayTracedReflectionCompositePipeline(RHIFormat outputFormat);

        /**
         * @brief Get the fullscreen spatial denoise pipeline for ray-traced reflections
         */
        RHIPipeline* GetRayTracedReflectionDenoisePipeline() const;
        RHIPipeline* GetRayTracedReflectionDenoisePipeline(RHIFormat outputFormat);

        /**
         * @brief Get the fullscreen ColorGrading LDR post-process pipeline
         */
        RHIPipeline* GetColorGradingPipeline() const;
        RHIPipeline* GetColorGradingPipeline(RHIFormat outputFormat);

        /**
         * @brief Get the fullscreen ChromaticAberration LDR post-process pipeline
         */
        RHIPipeline* GetChromaticAberrationPipeline() const;
        RHIPipeline* GetChromaticAberrationPipeline(RHIFormat outputFormat);

        /**
         * @brief Get the fullscreen FXAA LDR post-process pipeline
         */
        RHIPipeline* GetFXAAPipeline() const;
        RHIPipeline* GetFXAAPipeline(RHIFormat outputFormat);

        /** @brief Get the HDR temporal resolve pipeline. */
        RHIPipeline* GetTAAResolvePipeline() const;
        RHIPipeline* GetTAAResolvePipeline(RHIFormat outputFormat);

        /**
         * @brief Get the fullscreen FilmGrain LDR post-process pipeline
         */
        RHIPipeline* GetFilmGrainPipeline() const;
        RHIPipeline* GetFilmGrainPipeline(RHIFormat outputFormat);

        /**
         * @brief Get the fullscreen Vignette LDR post-process pipeline
         */
        RHIPipeline* GetVignettePipeline() const;
        RHIPipeline* GetVignettePipeline(RHIFormat outputFormat);

        /**
         * @brief Get the RHI-backed UI overlay pipeline
         */
        RHIPipeline* GetUIPipeline() const { return m_uiPipeline.Get(); }
        RHIPipeline* GetUIPipeline(RHIFormat outputFormat);

        /**
         * @brief Get the ray-traced directional shadow pipeline, when supported by the backend.
         */
        RHIPipeline* GetRayTracedShadowPipeline() const;

        /**
         * @brief Get the ray-traced reflection pipeline, when supported by the backend.
         */
        RHIPipeline* GetRayTracedReflectionPipeline() const;

        /**
         * @brief Get the shader table for the ray-traced directional shadow pipeline.
         */
        RHIShaderTable* GetRayTracedShadowShaderTable() const;

        /**
         * @brief Get the shader table for the ray-traced reflection pipeline.
         */
        RHIShaderTable* GetRayTracedReflectionShaderTable() const;

        /**
         * @brief Get the default pipeline layout
         */
        RHIPipelineLayout* GetDefaultLayout() const { return m_materialLayout.GetLayout().Get(); }

        /** @brief Get the GPU-scene raster layout (frame, private object, material). */
        RHIPipelineLayout* GetGPUSceneRasterLayout() const
        {
            return m_gpuSceneRasterPipelineLayout.Get();
        }
        /** @brief Get the private set-1 b0 + candidate/primitive/transform layout. */
        RHIDescriptorSetLayout* GetGPUSceneRasterObjectSetLayout() const
        {
            return m_gpuSceneRasterObjectSetLayout.Get();
        }

        /**
         * @brief Get the post-process fullscreen pipeline layout
         */
        RHIPipelineLayout* GetPostProcessLayout() const;

        /** Descriptor ABI: t0 accumulation, t1 revealage. */
        RHIPipelineLayout* GetWeightedBlendedOITCompositeLayout() const;

        /** Layout for fullscreen consumers that read the candidate exposure state. */
        RHIPipelineLayout* GetExposurePostProcessLayout() const;

        /** @brief Layout for Bloom source plus the fixed three-level pyramid. */
        RHIPipelineLayout* GetBloomLayout() const;

        /** @brief Layout for the opaque-scene color pyramid fullscreen pass. */
        RHIPipelineLayout* GetOpaqueSceneColorPyramidLayout() const;

        /** @brief Layout for the three-target temporal resolve fullscreen pass. */
        RHIPipelineLayout* GetTAALayout() const;

        /** @brief Layout for the five-pass GTAO reconstruction and filtering family. */
        RHIPipelineLayout* GetGTAOLayout() const;

        /** @brief Layout for Hi-Z construction, trace, and reflection resolve. */
        RHIPipelineLayout* GetSSRLayout() const;

        /** @brief Layout for the typed screen-space outline HDR pass. */
        RHIPipelineLayout* GetScreenSpaceOutlineLayout() const;

        /** @brief Layout for the qualification-only outline verifier. */
        RHIPipelineLayout* GetScreenSpaceOutlineVerifierLayout() const;

        /**
         * @brief Get the runtime UI overlay pipeline layout
         */
        RHIPipelineLayout* GetUILayout() const { return m_uiPipelineLayout.Get(); }
        RHIDescriptorSetLayout* GetUITextureSetLayout() const { return m_uiTextureSetLayout.Get(); }

        /**
         * @brief Get the ray-traced reflection denoise fullscreen pipeline layout
         */
        RHIPipelineLayout* GetRayTracedReflectionDenoiseLayout() const;

        /**
         * @brief Get the procedural skybox fullscreen pipeline layout
         */
        RHIPipelineLayout* GetSkyboxLayout() const { return m_skyboxPipelineLayout.Get(); }

        /**
         * @brief Get the ray-traced shadow global pipeline layout.
         */
        RHIPipelineLayout* GetRayTracedShadowLayout() const;

        /**
         * @brief Get the ray-traced reflection global pipeline layout.
         */
        RHIPipelineLayout* GetRayTracedReflectionLayout() const;

        /**
         * @brief Get the descriptor set layout used by fullscreen post-process passes
         */
        RHIDescriptorSetLayout* GetPostProcessSetLayout() const;

        RHIDescriptorSetLayout* GetWeightedBlendedOITCompositeSetLayout() const;

        RHIDescriptorSetLayout* GetExposurePostProcessSetLayout() const;

        RHIDescriptorSetLayout* GetBloomSetLayout() const;

        RHIDescriptorSetLayout* GetOpaqueSceneColorPyramidSetLayout() const;

        /** @brief Descriptor layout for current/history/depth/velocity/reactive TAA inputs. */
        RHIDescriptorSetLayout* GetTAASetLayout() const;

        /** @brief Descriptor layout for current surface, AO filtering, and temporal inputs. */
        RHIDescriptorSetLayout* GetGTAOSetLayout() const;

        /** @brief Closed descriptor ABI shared by every screen-space reflection stage. */
        RHIDescriptorSetLayout* GetSSRSetLayout() const;

        /** @brief Strong neutral cubemap used when no admitted reflection source exists. */
        RHITextureRef GetFallbackEnvironmentIBLCubemapTexture() const;

        /** @brief Descriptor layout for screen HDR/depth/normal/material outline inputs. */
        RHIDescriptorSetLayout* GetScreenSpaceOutlineSetLayout() const;

        /** @brief Descriptor ABI for the qualification-only outline verifier. */
        RHIDescriptorSetLayout* GetScreenSpaceOutlineVerifierSetLayout() const;

        /**
         * @brief Get the descriptor set layout used by ray-traced reflection denoise pass
         */
        RHIDescriptorSetLayout* GetRayTracedReflectionDenoiseSetLayout() const;

        /**
         * @brief Get the descriptor set layout used by the procedural skybox pass
         */
        RHIDescriptorSetLayout* GetSkyboxSetLayout() const { return m_skyboxSetLayout.Get(); }

        /**
         * @brief Get the descriptor set layout used by ray-traced shadow dispatch.
         */
        RHIDescriptorSetLayout* GetRayTracedShadowSetLayout() const;

        /**
         * @brief Get the descriptor set layout used by ray-traced reflection dispatch.
         */
        RHIDescriptorSetLayout* GetRayTracedReflectionSetLayout() const;

        /**
         * @brief Get the owning RHI device for pass-local resources
         */
        IRHIDevice* GetDevice() const { return m_device; }

        // =====================================================================
        // Descriptor Sets
        // =====================================================================

        /**
         * @brief Reset transient per-draw constant slots for a new frame
         */
        void BeginFrame();

        /**
         * @brief Reset frame-scope resource bindings to internal fallbacks.
         */
        void ResetFrameResourceBindings();

        /**
         * @brief Get the frame constants descriptor set (set 0)
         */
        RHIDescriptorSet* GetFrameDescriptorSet();

        /** @brief Acquire the current frame-set snapshot for submission ownership. */
        RHIDescriptorSetRef GetFrameDescriptorSetSnapshot() const;

        /**
         * @brief Update frame-scope directional shadow texture/sampler bindings.
         */
        DirectionalShadowFrameBindingResult UpdateDirectionalShadowFrameResources(
            const DirectionalShadowFrameResources& resources);

        /**
         * @brief Update frame-scope ray-traced shadow mask binding.
         */
        RayTracedShadowFrameBindingResult UpdateRayTracedShadowFrameResources(
            const RayTracedShadowFrameResources& resources);

        /**
         * @brief Update frame/view-scope environment IBL texture bindings.
         */
        EnvironmentIBLFrameBindingResult UpdateEnvironmentIBLFrameResources(
            const EnvironmentIBLFrameResources& resources);

        /**
         * @brief Update frame-scope local light buffer bindings.
         */
        FrameLightBindingResult UpdateFrameLightResources(const FrameLightResources& resources);

        /** Publish the next record's committed structured exposure state. */
        [[nodiscard]] bool UpdateFrameExposureStateBuffer(RHIBuffer* exposureStateBuffer);
        [[nodiscard]] RHIBuffer* GetFrameExposureStateBuffer() const noexcept;

        /**
         * @brief Create a complete immutable set-0 snapshot for one lighting plan.
         *
         * `view.directionalShadowEnabled` and `view.textureIBLEnabled` are
         * readiness declarations.  When either is enabled, its matching
         * request resources must be complete; otherwise creation fails without
         * publishing a partial snapshot.  Disabled shadow/IBL paths bind only
         * stable internal fallbacks.  Local and clustered-light buffers are
         * always required, including frames with zero admitted lights.  The
         * output argument changes only after a complete descriptor set is
         * ready for binding.
         */
        [[nodiscard]] bool CreateLightingBindingSnapshot(
            const ViewData& view,
            const LightingBindingSnapshotRequest& request,
            LightingBindingSnapshot& outSnapshot);

        /** Borrow the current recording for upload only. Failure never retries on a standalone buffer. */
        [[nodiscard]] bool CreateLightingBindingSnapshot(
            const ViewData& view,
            const LightingBindingSnapshotRequest& request,
            LightingBindingSnapshot& outSnapshot,
            const RenderGraphPassContext* recording);

        /** @brief Freeze the six required upload buffers before graph composition. */
        [[nodiscard]] bool FreezeFrameLightResources(
            const FrameLightResources& source,
            FrozenFrameLightResources& outFrozenResources);

        /** @brief Use the producer's CPU payload only for the matching live cluster upload. */
        [[nodiscard]] bool FreezeFrameLightResources(
            const FrameLightResources& source,
            FrozenFrameLightResources& outFrozenResources,
            const ClusteredLighting* uploadedClusters);

        const DirectionalShadowFrameBindingResult& GetLastDirectionalShadowFrameBindingResult() const;

        const FrameLightBindingResult& GetLastFrameLightBindingResult() const;

        const RayTracedShadowFrameBindingResult& GetLastRayTracedShadowFrameBindingResult() const;

        const EnvironmentIBLFrameBindingResult& GetLastEnvironmentIBLFrameBindingResult() const;

        static const char* GetDirectionalShadowFallbackReasonName(DirectionalShadowFallbackReason reason);
        static const char* GetRayTracedShadowFallbackReasonName(RayTracedShadowFallbackReason reason);
        static const char* GetEnvironmentIBLFallbackReasonName(EnvironmentIBLFallbackReason reason);
        static const char* GetFrameLightFallbackReasonName(FrameLightFallbackReason reason);

        /**
         * @brief Backward-compatible alias for frame constants
         */
        RHIDescriptorSet* GetViewDescriptorSet() { return GetFrameDescriptorSet(); }

        /**
         * @brief Get the object constants descriptor set (set 1)
         */
        RHIDescriptorSet* GetObjectDescriptorSet();
        RHIDescriptorSetLayout* GetObjectSetLayout() const;

        /**
         * @brief Bind the GPU-driven instance buffer in the object descriptor set.
         *
         * Passing nullptr restores the internal fallback binding. The dynamic
         * object constants binding remains valid for non-GPU-driven draws.
         */
        bool UpdateObjectInstanceBuffer(RHIBuffer* instanceBuffer);

        /**
         * @brief Allocate one completion-tracked page-local object constant record.
         *
         * The returned binding owns b0 from the selected page and preserves
         * set-1/b1 as either the supplied instance buffer or the stable fallback.
         * Set-1/b2 and b3 bind the exact current/previous palette pair selected
         * for this record (or stable identity buffers for rigid objects).
         */
        bool CreateObjectConstantBinding(
            const Mat4& worldMatrix,
            const Mat4& normalMatrix,
            const Mat4& previousWorldMatrix,
            const Mat4& previousViewProjectionMatrix,
            bool previousWorldViewProjectionValid,
            bool receivesShadow,
            const SkinningPaletteBufferBinding& skinningPalettes,
            const SkinningPaletteSliceBinding& skinningSlice,
            RHIBuffer* instanceBuffer,
            ObjectConstantBinding& outBinding);

        /** @brief Upload rigid records in input order. Failure leaves no output bindings. */
        [[nodiscard]] bool CreateRigidObjectConstantBindings(
            std::span<const RigidObjectConstantInput> inputs,
            const Mat4& previousViewProjectionMatrix,
            std::vector<ObjectConstantBinding>& outBindings);

        /**
         * @brief Get the material descriptor set layout (set 2)
         */
        RHIDescriptorSetLayout* GetMaterialSetLayout() const;

        /**
         * @brief Get dynamic constant-buffer offset for the current object slot
         */
        std::array<uint32, 1> GetCurrentObjectDynamicOffset() const;

        /** @brief Create immutable per-record frame/object bindings. */
        bool CreateRasterDrawBindingSnapshot(const ViewData& view,
                                             uint32 objectCapacity,
                                             RasterDrawBindingSnapshot& outSnapshot) const;

        /** @brief Create immutable per-record frame/object bindings with exact palettes. */
        bool CreateRasterDrawBindingSnapshot(
            const ViewData& view,
            uint32 objectCapacity,
            const SkinningPaletteBufferBinding& skinningPalettes,
            RasterDrawBindingSnapshot& outSnapshot) const;

        /** @brief Create record-owned set-1 bindings without reading set 0. */
        bool CreateRasterObjectBindingSnapshot(
            uint32 objectCapacity,
            RasterObjectBindingSnapshot& outSnapshot) const;

        /** @brief Create record-owned set-1 bindings with exact palettes. */
        bool CreateRasterObjectBindingSnapshot(
            uint32 objectCapacity,
            const SkinningPaletteBufferBinding& skinningPalettes,
            RasterObjectBindingSnapshot& outSnapshot) const;

        /**
         * @brief Create immutable set-0 bindings for every directional-shadow cascade.
         *
         * All cascade constants are copied into one recording-owned page before
         * descriptors are created. The caller must retain retainedResources in
         * the RenderGraph execution ownership batch.
         */
        bool CreateDirectionalShadowCascadeBindingSnapshot(
            std::span<const ViewData> cascadeViews,
            DirectionalShadowCascadeBindingSnapshot& outSnapshot) const;

        /**
         * @brief Create the independent set-1 binding for one sealed GPU-scene raster view.
         *
         * The snapshot supplies its own strong b0/descriptor/table references;
         * this never updates the cache's normal object buffer or descriptor.
         */
        bool CreateGPUSceneRasterBindingSnapshot(
            const GPUSceneRasterResourceSnapshot& resources,
            const ObjectConstants& objectConstants,
            GPUSceneRasterBindingSnapshot& outSnapshot);

        /**
         * @brief Create isolated transparent frame/object bindings.
         *
         * Local-light and cluster buffers are single mutable upload allocations.
         * This overload copies their contents into the recording-owned frame
         * descriptor so later frames cannot rewrite an already registered graph.
         * Directional and ray-traced shadow sampling remain explicitly disabled
         * for transparent shading.
         */
        bool CreateTransparentRasterDrawBindingSnapshot(
            const ViewData& view,
            uint32 objectCapacity,
            const FrameLightResources& lightResources,
            RasterDrawBindingSnapshot& outSnapshot) const;

        /** @brief Create transparent record bindings with exact palette resources. */
        bool CreateTransparentRasterDrawBindingSnapshot(
            const ViewData& view,
            uint32 objectCapacity,
            const FrameLightResources& lightResources,
            const SkinningPaletteBufferBinding& skinningPalettes,
            RasterDrawBindingSnapshot& outSnapshot) const;

        /** @brief Upload one object slot in a recording-owned snapshot. */
        bool UpdateRasterDrawBindingSnapshotObject(
            RasterDrawBindingSnapshot& snapshot,
            const Mat4& worldMatrix,
            const Mat4& normalMatrix,
            const Mat4& previousWorldMatrix,
            const Mat4& previousViewProjectionMatrix,
            bool previousWorldViewProjectionValid,
            bool receivesShadow,
            const SkinningPaletteSliceBinding& skinningSlice = {},
            bool temporalSurfaceHistoryQualified = false) const;

        /** @brief Upload an object slot in a set-1-only recording snapshot. */
        bool UpdateRasterObjectBindingSnapshotObject(
            RasterObjectBindingSnapshot& snapshot,
            const Mat4& worldMatrix,
            const Mat4& normalMatrix,
            const Mat4& previousWorldMatrix,
            const Mat4& previousViewProjectionMatrix,
            bool previousWorldViewProjectionValid,
            bool receivesShadow,
            const SkinningPaletteSliceBinding& skinningSlice = {},
            bool temporalSurfaceHistoryQualified = false) const;

        /**
         * @brief Build a single dynamic offset span for descriptor sets with one dynamic binding
         */
        static std::array<uint32, 1> BuildSingleDynamicOffset(uint64 offset)
        {
            return {ToRHIConstantDynamicOffset(offset)};
        }

        /**
         * @brief Update view constants from ViewData
         * @param view The current view data
         */
        void UpdateViewConstants(const ViewData& view);

        /**
         * @brief Update per-object constants without previous-frame motion data.
         * @return True when a new constant slot was uploaded successfully.
         */
        bool UpdateObjectConstants(const Mat4& worldMatrix, const Mat4& normalMatrix);

        /**
         * @brief Update per-object constants with previous-frame motion data.
         * @return True when a new constant slot was uploaded successfully.
         */
        bool UpdateObjectConstants(const Mat4& worldMatrix,
                                   const Mat4& normalMatrix,
                                   const Mat4& previousWorldMatrix,
                                   const Mat4& previousViewProjectionMatrix,
                                   bool previousWorldViewProjectionValid);

        /** @brief Rigid-object convenience overload with explicit shadow policy. */
        bool UpdateObjectConstants(const Mat4& worldMatrix,
                                   const Mat4& normalMatrix,
                                   const Mat4& previousWorldMatrix,
                                   const Mat4& previousViewProjectionMatrix,
                                   bool previousWorldViewProjectionValid,
                                   bool receivesShadow);

        /** @brief Upload per-object constants with structured skin palette metadata. */
        bool UpdateObjectConstants(const Mat4& worldMatrix,
                                   const Mat4& normalMatrix,
                                   const Mat4& previousWorldMatrix,
                                   const Mat4& previousViewProjectionMatrix,
                                   bool previousWorldViewProjectionValid,
                                   const SkinningPaletteBufferBinding& skinningPalettes,
                                   const SkinningPaletteSliceBinding& skinningSlice);

        /**
         * @brief Update per-object constants with previous-frame motion and render flags.
         * @return True when a new constant slot was uploaded successfully.
         */
        bool UpdateObjectConstants(const Mat4& worldMatrix,
                                   const Mat4& normalMatrix,
                                   const Mat4& previousWorldMatrix,
                                   const Mat4& previousViewProjectionMatrix,
                                   bool previousWorldViewProjectionValid,
                                   bool receivesShadow,
                                   const SkinningPaletteBufferBinding& skinningPalettes,
                                   const SkinningPaletteSliceBinding& skinningSlice);

        // =====================================================================
        // Render Target Format
        // =====================================================================

        /**
         * @brief Set the render target format (call before Initialize or recreate pipeline)
         */
        void SetRenderTargetFormat(RHIFormat format)
        {
            m_renderTargetFormat = format;
            m_postProcessIntermediateFormat = format;
            m_toneMappingOutputFormat = format;
            m_config.renderTargetFormat = format;
            m_config.postProcessIntermediateFormat = format;
            m_config.toneMappingOutputFormat = format;
        }

        /**
         * @brief Set distinct render target formats for scene and post-process pipelines
         */
        void SetRenderTargetFormats(RHIFormat sceneFormat,
                                    RHIFormat postProcessIntermediateFormat,
                                    RHIFormat toneMappingOutputFormat)
        {
            m_renderTargetFormat = sceneFormat;
            m_postProcessIntermediateFormat = postProcessIntermediateFormat;
            m_toneMappingOutputFormat = toneMappingOutputFormat;
            m_config.renderTargetFormat = sceneFormat;
            m_config.postProcessIntermediateFormat = postProcessIntermediateFormat;
            m_config.toneMappingOutputFormat = toneMappingOutputFormat;
        }

        RHIFormat GetSceneRenderTargetFormat() const { return m_renderTargetFormat; }
        RHIFormat GetPostProcessIntermediateFormat() const { return m_postProcessIntermediateFormat; }
        RHIFormat GetToneMappingOutputFormat() const { return m_toneMappingOutputFormat; }

        void SetDepthStencilFormat(RHIFormat format) { m_config.depthStencilFormat = format; }
        void SetReverseZ(bool enabled);
        bool IsReverseZ() const { return m_config.reverseZ; }

    private:

        static uint32 ToRHIConstantDynamicOffset(uint64 offset)
        {
            constexpr uint64 maxDynamicOffset = static_cast<uint64>(std::numeric_limits<uint32>::max());
            if (offset > maxDynamicOffset)
            {
                RVX_VERIFY(false, "PipelineCache: dynamic constant offset {} exceeds the RHI uint32 offset limit",
                           offset);
                return 0;
            }

            return static_cast<uint32>(offset);
        }

        bool CompileShaders();
        bool CreatePipelineLayout();
        bool CreateGPUSceneRasterPipelineLayout();
        bool CreatePostProcessPipelineLayout();
        bool CreateBloomPipelineLayout();
        bool CreateOpaqueSceneColorPyramidPipelineLayout();
        bool CreateWeightedBlendedOITCompositePipelineLayout();
        bool CreateTAAPipelineLayout();

        bool CreateSSRPipelineLayout();
        bool CreateScreenSpaceOutlinePipelineLayout();
        bool CreateScreenSpaceOutlineVerifierPipelineLayout();
        bool CreateUIPipelineLayout();
        bool CreateSkyboxPipelineLayout();
        bool CreatePipeline();
        enum class TransportPixel : uint8 { Main, Surface, Translucency, Count };
        [[nodiscard]] RHIShader* GetTransportPixelShader(TransportPixel program);
        RHIPipelineRef GetOrCreateDefaultLitPipeline(MaterialPipelineVariant variant,
                                                     const char* debugName,
                                                     const RHIDepthStencilState& depthStencilState,
                                                     const RHIBlendState& blendState,
                                                      RHIFormat renderTargetFormat,
                                                      DefaultLitDirectVertexInputMode inputMode,
                                                      MaterialCullMode cullMode,
                                                      bool reverseWinding,
                                                      bool updatePrimaryStats,
                                                      RHIShader* pixelShaderOverride = nullptr,
                                                      bool reactiveMaskMrt = false,
                                                      bool materialTransport = false);
        RHIPipelineRef GetOrCreateWeightedBlendedOITAccumulationPipeline(
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding);
        RHIPipelineRef GetOrCreateGPUDrivenDefaultLitPipeline(MaterialPipelineVariant variant,
                                                              const char* debugName,
                                                              const RHIDepthStencilState& depthStencilState,
                                                              const RHIBlendState& blendState,
                                                              RHIFormat renderTargetFormat,
                                                              MaterialCullMode cullMode,
                                                              bool reverseWinding);
        RHIPipelineRef GetOrCreateInstancedMaterialDefaultLitPipeline(
            MaterialPipelineVariant variant,
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode,
            bool reverseWinding);
        RHIPipelineRef GetOrCreateGPUSceneDefaultLitPipeline(MaterialPipelineVariant variant,
                                                              const char* debugName,
                                                              const RHIDepthStencilState& depthStencilState,
                                                              const RHIBlendState& blendState,
                                                              RHIFormat renderTargetFormat,
                                                              bool instancedMaterial,
                                                              MaterialCullMode cullMode,
                                                              bool reverseWinding);
        RHIPipelineRef GetOrCreateGBufferPipeline(
            RHIGraphicsPipelineDesc pipelineDesc,
            MaterialPipelineVariant variant,
            uint32 purposeSalt,
            const char* debugName);
        RHIPipelineRef GetOrCreateForwardSurfaceDataPipeline(
            RHIGraphicsPipelineDesc pipelineDesc,
            MaterialPipelineVariant variant,
            uint32 purposeSalt,
            const char* debugName,
            bool materialTransport = false);
        [[nodiscard]] RHIGraphicsPipelineDesc MakeGBufferPipelineDesc(
            RHIGraphicsPipelineDesc pipelineDesc,
            const char* debugName) const;
        [[nodiscard]] RHIGraphicsPipelineDesc
        MakeForwardSurfaceDataPipelineDesc(
            RHIGraphicsPipelineDesc pipelineDesc,
            const char* debugName) const;
        RHIPipelineRef GetOrCreateDepthOnlyPipeline(
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipelineRef GetOrCreateRigidDepthOnlyPipeline(
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipelineRef GetOrCreateMaskedDepthOnlyPipeline(
            DefaultLitDirectVertexInputMode inputMode =
                DefaultLitDirectVertexInputMode::Skinned,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipelineRef GetOrCreateGPUDrivenDepthOnlyPipeline(
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipelineRef GetOrCreateGPUSceneDepthOnlyPipeline(
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipelineRef GetOrCreateShadowDepthPipeline(
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage);
        RHIPipelineRef GetOrCreateMaskedShadowDepthPipeline(
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage);
        RHIPipelineRef GetOrCreateInstancedShadowDepthPipeline(
            const ShadowDepthBiasState& biasState,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage);
        RHIPipelineRef GetOrCreateSkyboxPipeline(RHIFormat outputFormat,
                                                 bool depthTest = true,
                                                 bool updatePrimaryStats = true);

        RHIPipelineRef GetOrCreateObjectVelocityPipeline(
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode =
                DefaultLitDirectVertexInputMode::Skinned,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipelineRef GetOrCreateMaskedObjectVelocityPipeline(
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode =
                DefaultLitDirectVertexInputMode::Skinned,
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false);
        RHIPipelineRef GetOrCreateUIPipeline(RHIFormat outputFormat);
        bool CreateExposurePostProcessPipelineLayout();
        RHIGraphicsPipelineDesc BuildDefaultLitPipelineDesc(const char* debugName,
                                                            const RHIDepthStencilState& depthStencilState,
                                                            const RHIBlendState& blendState,
                                                            RHIFormat renderTargetFormat,
                                                            DefaultLitDirectVertexInputMode inputMode,
                                                            MaterialCullMode cullMode,
                                                            bool reverseWinding) const;
        RHIGraphicsPipelineDesc BuildGPUDrivenDefaultLitPipelineDesc(const char* debugName,
                                                                     const RHIDepthStencilState& depthStencilState,
                                                                     const RHIBlendState& blendState,
                                                                     RHIFormat renderTargetFormat,
                                                                     MaterialCullMode cullMode,
                                                                     bool reverseWinding) const;
        RHIGraphicsPipelineDesc BuildInstancedMaterialDefaultLitPipelineDesc(
            const char* debugName,
            const RHIDepthStencilState& depthStencilState,
            const RHIBlendState& blendState,
            RHIFormat renderTargetFormat,
            MaterialCullMode cullMode,
            bool reverseWinding) const;
        RHIGraphicsPipelineDesc BuildGPUSceneDefaultLitPipelineDesc(const char* debugName,
                                                                     const RHIDepthStencilState& depthStencilState,
                                                                     const RHIBlendState& blendState,
                                                                     RHIFormat renderTargetFormat,
                                                                     bool instancedMaterial,
                                                                     MaterialCullMode cullMode,
                                                                     bool reverseWinding) const;
        RHIGraphicsPipelineDesc BuildDepthOnlyPipelineDesc(
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false) const;
        RHIGraphicsPipelineDesc BuildRigidDepthOnlyPipelineDesc(
            MaterialCullMode cullMode = MaterialCullMode::Back,
            bool reverseWinding = false) const;
        RHIGraphicsPipelineDesc BuildMaskedDepthOnlyPipelineDesc(
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) const;
        RHIGraphicsPipelineDesc BuildGPUDrivenDepthOnlyPipelineDesc(
            MaterialCullMode cullMode,
            bool reverseWinding) const;
        RHIGraphicsPipelineDesc BuildGPUSceneDepthOnlyPipelineDesc(
            MaterialCullMode cullMode,
            bool reverseWinding) const;
        RHIGraphicsPipelineDesc BuildShadowDepthPipelineDesc(
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) const;
        RHIGraphicsPipelineDesc BuildMaskedShadowDepthPipelineDesc(
            const ShadowDepthBiasState& biasState,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) const;
        RHIGraphicsPipelineDesc BuildInstancedShadowDepthPipelineDesc(
            const ShadowDepthBiasState& biasState,
            MaterialCullMode cullMode,
            bool reverseWinding,
            ShadowDepthPipelineUsage usage) const;
        RHIGraphicsPipelineDesc BuildSkyboxPipelineDesc(RHIFormat outputFormat, bool depthTest = true) const;

        RHIGraphicsPipelineDesc BuildObjectVelocityPipelineDesc(
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) const;
        RHIGraphicsPipelineDesc BuildMaskedObjectVelocityPipelineDesc(
            RHIFormat outputFormat,
            DefaultLitDirectVertexInputMode inputMode,
            MaterialCullMode cullMode,
            bool reverseWinding) const;
        RHIGraphicsPipelineDesc BuildUIPipelineDesc(RHIFormat outputFormat) const;
        bool CreateObjectConstantBuffer();
        bool EnsureObjectInstanceFallbackBuffer();
        bool EnsureObjectSkinningPaletteFallbackBuffers();
        [[nodiscard]] bool ResolveSkinningPaletteBuffers(
            const SkinningPaletteBufferBinding& requested,
            SkinningPaletteBufferBinding& outResolved) const;
        [[nodiscard]] bool BuildObjectConstants(
            const Mat4& worldMatrix,
            const Mat4& normalMatrix,
            const Mat4& previousWorldMatrix,
            const Mat4& previousViewProjectionMatrix,
            bool previousWorldViewProjectionValid,
            bool receivesShadow,
            const SkinningPaletteBufferBinding& skinningPalettes,
            const SkinningPaletteSliceBinding& skinningSlice,
            ObjectConstants& outConstants) const;
        bool CreateRasterDrawBindingSnapshotInternal(
            const ViewData& view,
            uint32 objectCapacity,
            const FrameLightResources* transparentLightResources,
            const SkinningPaletteBufferBinding& skinningPalettes,
            RasterDrawBindingSnapshot& outSnapshot) const;

        void ProcessPipelineManifest();
        void SetLastError(std::string message);
        RHIPipelineRef TrackGPUSceneRasterPipeline(uint64 stateHash,
                                                   RHIPipelineRef pipeline);
        void ResetGPUSceneRasterState();
        void DisableGPUSceneRaster(std::string reason);
        uint64 ComputePipelineStateHash(const RHIGraphicsPipelineDesc& desc, MaterialPipelineVariant variant) const;
        uint64 ComputePipelineStateHash(const RHIGraphicsPipelineDesc& desc,
                                        MaterialPipelineVariant variant,
                                        uint32 purposeSalt) const;
        [[nodiscard]] uint64 GetGraphicsShaderProgramHash(const RHIShader* shader) const;
        [[nodiscard]] RasterPipelineInputs GetRasterPipelineInputs() const;
        void ObserveRasterPipelineFeedback(
            const RasterPipelineFeedback& feedback, MaterialPipelineVariant variant);
        uint64 ComputeShaderHash(const ShaderProgramMetadata* result) const;
        uint64 StoreVariantHash(MaterialPipelineVariant variant, uint64 hash);

        IRHIDevice* m_device = nullptr;
        std::string m_shaderDir;
        bool m_initialized = false;
        PipelineCacheConfig m_config;
        PipelineCacheStats m_stats;
        std::string m_lastError;
        std::string m_gpuSceneRasterUnavailableReason;

        // Renderer-owned provider, borrowed for the cache lifetime.
        IShaderProgramProvider* m_shaderProgramProvider = nullptr;
        std::unique_ptr<RenderShaderProgramLoader> m_shaderProgramLoader;

        // Shaders
        RHIShaderRef m_vertexShader;
        RHIShaderRef m_rigidVertexShader;
        RHIShaderRef m_gpuDrivenVertexShader;
        RHIShaderRef m_instancedMaterialVertexShader;
        RHIShaderRef m_gpuSceneVertexShader;
        RHIShaderRef m_gpuSceneInstancedMaterialVertexShader;
        RHIShaderRef m_pixelShader;
        RHIShaderRef m_translucencyPixelShader;
        RHIShaderRef m_weightedBlendedOITAccumulationPixelShader;
        RHIShaderRef m_weightedBlendedOITCompositeVertexShader;
        RHIShaderRef m_weightedBlendedOITCompositePixelShader;
        RHIShaderRef m_forwardSurfaceDataPixelShader;
        RHIShaderRef m_gBufferPixelShader;
        RHIShaderRef m_exposureHistogramClearComputeShader;
        RHIShaderRef m_exposureHistogramBuildComputeShader;
        RHIShaderRef m_exposureAdaptationComputeShader;
        RHIShaderRef m_depthOnlyVertexShader;
        RHIShaderRef m_rigidDepthOnlyVertexShader;
        RHIShaderRef m_maskedDepthOnlyVertexShader;
        RHIShaderRef m_rigidMaskedDepthOnlyVertexShader;
        RHIShaderRef m_maskedDepthOnlyPixelShader;
        RHIShaderRef m_gpuDrivenDepthOnlyVertexShader;
        RHIShaderRef m_gpuSceneDepthOnlyVertexShader;
        RHIShaderRef m_skyboxVertexShader;
        RHIShaderRef m_skyboxPixelShader;
        RHIShaderRef m_toneMappingVertexShader;
        RHIShaderRef m_screenSpaceOutlinePixelShader;
        RHIShaderRef m_screenSpaceOutlineVerifierPixelShader;
        RHIShaderRef m_opaqueSceneColorPyramidVertexShader;
        RHIShaderRef m_opaqueSceneColorPyramidPixelShader;
        std::array<RHIShaderRef, 4> m_transparentTemporalRasterShaders;
        std::array<std::unique_ptr<ShaderProgramMetadata>, 4> m_transparentTemporalRasterMetadata;
        static constexpr size_t RVX_TRANSPORT_PIXEL_COUNT = static_cast<size_t>(TransportPixel::Count);
        std::array<RHIShaderRef, RVX_TRANSPORT_PIXEL_COUNT> m_transportPixelShaders;
        std::array<std::unique_ptr<ShaderProgramMetadata>, RVX_TRANSPORT_PIXEL_COUNT>
            m_transportPsCompileResults;
        RHIShaderRef m_ssrHiZBasePixelShader;
        RHIShaderRef m_ssrHiZReducePixelShader;
        RHIShaderRef m_ssrTracePixelShader;
        RHIShaderRef m_ssrResolvePixelShader;
        RHIShaderRef m_cameraVelocityPixelShader;
        RHIShaderRef m_objectVelocityVertexShader;
        RHIShaderRef m_rigidObjectVelocityVertexShader;
        RHIShaderRef m_objectVelocityPixelShader;
        RHIShaderRef m_maskedObjectVelocityVertexShader;
        RHIShaderRef m_rigidMaskedObjectVelocityVertexShader;
        RHIShaderRef m_maskedObjectVelocityPixelShader;
        RHIShaderRef m_colorGradingVertexShader;
        RHIShaderRef m_colorGradingPixelShader;
        RHIShaderRef m_chromaticAberrationVertexShader;
        RHIShaderRef m_chromaticAberrationPixelShader;
        RHIShaderRef m_filmGrainVertexShader;
        RHIShaderRef m_filmGrainPixelShader;
        RHIShaderRef m_fxaaVertexShader;
        RHIShaderRef m_fxaaPixelShader;
        RHIShaderRef m_taaVertexShader;
        RHIShaderRef m_taaResolvePixelShader;
        RHIShaderRef m_vignetteVertexShader;
        RHIShaderRef m_vignettePixelShader;
        RHIShaderRef m_uiVertexShader;
        RHIShaderRef m_uiPixelShader;
        std::unique_ptr<ShaderProgramMetadata> m_vsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rigidVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_gpuDrivenVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_instancedMaterialVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_gpuSceneVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_gpuSceneInstancedMaterialVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_psCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_translucencyPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata>
            m_weightedBlendedOITAccumulationPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata>
            m_weightedBlendedOITCompositeVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata>
            m_weightedBlendedOITCompositePsCompileResult;
        std::unique_ptr<ShaderProgramMetadata>
            m_forwardSurfaceDataPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_gBufferPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_exposureHistogramClearCsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_exposureHistogramBuildCsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_exposureAdaptationCsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_depthOnlyVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rigidDepthOnlyVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_maskedDepthOnlyVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rigidMaskedDepthOnlyVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_maskedDepthOnlyPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_gpuDrivenDepthOnlyVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_gpuSceneDepthOnlyVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_skyboxVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_skyboxPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_toneMappingVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_screenSpaceOutlinePsCompileResult;
        std::unique_ptr<ShaderProgramMetadata>
            m_screenSpaceOutlineVerifierPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata>
            m_opaqueSceneColorPyramidVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata>
            m_opaqueSceneColorPyramidPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_ssrHiZBasePsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_ssrHiZReducePsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_ssrTracePsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_ssrResolvePsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_cameraVelocityPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_objectVelocityVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rigidObjectVelocityVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_objectVelocityPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_maskedObjectVelocityVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_rigidMaskedObjectVelocityVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_maskedObjectVelocityPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_colorGradingVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_colorGradingPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_chromaticAberrationVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_chromaticAberrationPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_filmGrainVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_filmGrainPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_fxaaVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_fxaaPsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_taaVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_taaResolvePsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_vignetteVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_vignettePsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_uiVsCompileResult;
        std::unique_ptr<ShaderProgramMetadata> m_uiPsCompileResult;

        // Descriptor set layouts and pipeline layout
        MaterialPipelineLayout m_materialLayout;
        RHIDescriptorSetLayoutRef m_gpuSceneRasterObjectSetLayout;
        RHIPipelineLayoutRef m_gpuSceneRasterPipelineLayout;
        RHIDescriptorSetLayoutRef m_uiTextureSetLayout;
        RHIPipelineLayoutRef m_uiPipelineLayout;
        RHIDescriptorSetLayoutRef m_skyboxSetLayout;
        RHIPipelineLayoutRef m_skyboxPipelineLayout;

        // Graphics pipelines
        RHIPipelineRef m_opaquePipeline;
        RHIPipelineRef m_maskedPipeline;
        RHIPipelineRef m_transparentPipeline;
        RHIPipelineRef m_depthOnlyPipeline;
        RHIPipelineRef m_rigidDepthOnlyPipeline;
        RHIPipelineRef m_maskedDepthOnlyPipeline;
        RHIPipelineRef m_rigidMaskedDepthOnlyPipeline;
        RHIPipelineRef m_gpuDrivenDepthOnlyPipeline;
        RHIPipelineRef m_gpuSceneOpaquePipeline;
        RHIPipelineRef m_gpuSceneInstancedMaterialOpaquePipeline;
        RHIPipelineRef m_gpuSceneMaskedPipeline;
        RHIPipelineRef m_gpuSceneDepthOnlyPipeline;
        // Every GPU-scene raster pipeline is tracked independently from the
        // Back-cull convenience members above.  Cull variants are created on
        // demand, so those members alone cannot describe the complete set
        // whose layout/shader substrate must be retired together.
        std::unordered_map<uint64, RHIPipelineRef> m_gpuSceneRasterPipelines;
        RHIPipelineRef m_skyboxPipeline;
        RHIPipelineRef m_objectVelocityPipeline;
        RHIPipelineRef m_rigidObjectVelocityPipeline;
        RHIPipelineRef m_maskedObjectVelocityPipeline;
        RHIPipelineRef m_rigidMaskedObjectVelocityPipeline;
        RHIPipelineRef m_uiPipeline;
        PipelineStateStore m_pipelineStateStore;
        std::unique_ptr<IToneBloomPipelines> m_toneBloom;
        std::unique_ptr<IPostProcessPipelines> m_postProcessPipelines;
        std::unique_ptr<IRasterPipelines> m_rasterPipelines;
        std::unique_ptr<IRayTracingPipelines> m_rayTracingPipelines;
        std::unique_ptr<IDeferredLightingPipelines> m_deferredLighting;

        // Frame and object constants
        std::unique_ptr<FrameBindingResources> m_frameBindings;
        std::unique_ptr<ObjectConstantBindings> m_objectBindings;

        // Render target format
        RHIFormat m_renderTargetFormat = RHIFormat::RGBA8_UNORM;
        RHIFormat m_postProcessIntermediateFormat = RHIFormat::RGBA8_UNORM;
        RHIFormat m_toneMappingOutputFormat = RHIFormat::RGBA8_UNORM;
    };

} // namespace RVX
