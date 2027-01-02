#pragma once

#include "Core/Assert.h"
#include "Core/MathTypes.h"
#include "Render/Material/MaterialClassification.h"
#include "Render/Renderer/ShadowConstants.h"
#include "RenderContracts/RenderFrameTypes.h"
#include "RHI/RHI.h"

#include <array>
#include <cstddef>
#include <limits>
#include <vector>

namespace RVX
{
    class RenderSubmissionResourceBatch;
    constexpr uint32 RVX_GPU_SCENE_LEGACY_SKINNING_MATRIX_CAPACITY = 128;

    /**
     * @brief Strong, immutable palette resources selected for one recording.
     *
     * A skinned draw always consumes the two buffers as a pair. An empty pair
     * denotes the rigid/default binding and is resolved to cache-owned palette
     * buffers before a descriptor is created. Rigid objects never read them.
     */
    struct SkinningPaletteBufferBinding
    {
        RHIBufferRef currentPaletteBuffer;
        RHIBufferRef previousPaletteBuffer;

        [[nodiscard]] bool IsWellFormed() const noexcept
        {
            return static_cast<bool>(currentPaletteBuffer) ==
                   static_cast<bool>(previousPaletteBuffer);
        }

        [[nodiscard]] bool HasPalettes() const noexcept
        {
            return currentPaletteBuffer && previousPaletteBuffer;
        }
    };

    /** @brief Per-object view into one current/previous palette pair. */
    struct SkinningPaletteSliceBinding
    {
        uint32 currentOffset = 0;
        uint32 previousOffset = 0;
        uint32 matrixCount = 0;
        bool previousValid = false;

        [[nodiscard]] bool IsRigid() const noexcept { return matrixCount == 0; }

        [[nodiscard]] bool IsWellFormed() const noexcept
        {
            if (matrixCount == 0)
            {
                return currentOffset == 0 && previousOffset == 0;
            }

            return currentOffset <= std::numeric_limits<uint32>::max() - matrixCount &&
                   previousOffset <= std::numeric_limits<uint32>::max() - matrixCount;
        }
    };

    /** @brief Vertex-stream contract for DefaultLit direct graphics pipelines. */
    enum class DefaultLitDirectVertexInputMode : uint8
    {
        Rigid = 0,
        Skinned = 1,
    };

    /**
     * @brief View constants structure (matches HLSL cbuffer)
     */
    struct ViewConstants
    {
        Mat4 viewProjection;
        Vec3 cameraPosition;
        float time;
        Vec3 lightDirection;
        float directionalLightIntensity;
        Vec3 directionalLightColor;
        /** 1 for reverse-Z device depth, 0 for forward-Z. */
        float reverseZ = 0.0f;
        Vec4 iblDiffuseAmbient;
        Vec4 iblSpecularAmbient;
        Vec4 iblTextureParams;
        Vec4 cameraForwardAndShadowCascadeCount;
        std::array<Mat4, RVX_MAX_DIRECTIONAL_SHADOW_CASCADES> directionalShadowViewProjections;
        Vec4 directionalShadowParams;
        /** x: normal bias, y: PCSS angular radius, z: specular AA, w: PCSS texel size. */
        Vec4 directionalShadowReceiverParams;
        Vec4 directionalShadowCascadeSplits;
        Vec4 directionalShadowCascadeFadeDistances;
        Vec4 rayTracedShadowParams;
        // xy shifts raster UV to stable scene color. z maps uploaded clip Y
        // back to semantic clip Y when projecting a refracted world point.
        Vec4 opaqueSceneColorUVTransform{0.0f};
        Vec4 currentVegetationWind{0.0f};
        Vec4 previousVegetationWind{0.0f};
        Mat4 previousVegetationViewProjection = Mat4Identity();
        Vec4 froxelDepthRange{0.0f};
    };

    // DepthOnly and ObjectVelocity address this tail of the shared view buffer.
    static_assert(offsetof(ViewConstants, currentVegetationWind) == 528u);
    static_assert(offsetof(ViewConstants, previousVegetationViewProjection) == 560u);

    enum class DirectionalShadowFallbackReason : uint8
    {
        None = 0,
        DisabledNoDirectionalLight,
        MissingShadowSRV,
        MissingSampler,
        ReverseZUnsupported,
        FallbackUnavailable,
    };

    struct DirectionalShadowFrameResources
    {
        bool enabled = false;
        RHITextureView* shadowMapView = nullptr;
    };

    struct DirectionalShadowFrameBindingResult
    {
        bool shadowSamplingEnabled = false;
        DirectionalShadowFallbackReason fallbackReason = DirectionalShadowFallbackReason::DisabledNoDirectionalLight;
    };

    enum class RayTracedShadowFallbackReason : uint8
    {
        None = 0,
        Disabled,
        MissingShadowMaskSRV,
        FallbackUnavailable,
    };

    struct RayTracedShadowFrameResources
    {
        bool enabled = false;
        RHITextureView* shadowMaskView = nullptr;
    };

    struct RayTracedShadowFrameBindingResult
    {
        bool shadowMaskSamplingEnabled = false;
        RayTracedShadowFallbackReason fallbackReason = RayTracedShadowFallbackReason::Disabled;
    };

    /** Exact graph-owned point/spot depth-array view for one lighting plan. */
    struct LocalShadowFrameResources
    {
        bool enabled = false;
        RHITextureView* depthAtlasView = nullptr;

        uint64 localShadowPlanIdentity = 0;
        uint64 atlasPlanIdentity = 0;
        uint64 atlasGeneration = 0;
        uint32 pageCount = 0;
        uint32 pageResolution = 0;
        uint32 pageCapacity = 0;

        [[nodiscard]] bool IsValid() const noexcept
        {
            return enabled
                ? depthAtlasView != nullptr && localShadowPlanIdentity != 0 &&
                    atlasPlanIdentity != 0 && atlasGeneration != 0 &&
                    pageCount != 0 && pageResolution != 0 &&
                    pageCapacity != 0 && pageCount <= pageCapacity
                : depthAtlasView == nullptr && localShadowPlanIdentity == 0 &&
                    atlasPlanIdentity == 0 && atlasGeneration == 0 &&
                    pageCount == 0 && pageResolution == 0 &&
                    pageCapacity == 0;
        }
    };

    enum class EnvironmentIBLFallbackReason : uint8
    {
        None = 0,
        Disabled,
        MissingIrradianceSRV,
        MissingPrefilteredEnvironmentSRV,
        MissingBRDFLUTSRV,
        MissingSampler,
        FallbackUnavailable,
    };

    struct EnvironmentIBLFrameResources
    {
        bool enabled = false;
        RHITextureView* irradianceView = nullptr;
        RHITextureView* prefilteredEnvironmentView = nullptr;
        RHITextureView* brdfLUTView = nullptr;
    };

    struct EnvironmentIBLFrameBindingResult
    {
        bool textureIBLSamplingEnabled = false;
        EnvironmentIBLFallbackReason fallbackReason =
            EnvironmentIBLFallbackReason::Disabled;
    };

    enum class FrameLightFallbackReason : uint8
    {
        None = 0,
        MissingLightConstants,
        MissingPointLights,
        MissingSpotLights,
        FallbackUnavailable,
    };

    enum class FrameClusteredLightFallbackReason : uint8
    {
        None = 0,
        MissingClusterConstants,
        MissingClusterData,
        MissingClusterLightIndices,
        FallbackUnavailable,
    };

    struct FrameLightResources
    {
        RHIBuffer* lightConstantsBuffer = nullptr;
        RHIBuffer* pointLightsBuffer = nullptr;
        RHIBuffer* spotLightsBuffer = nullptr;
        RHIBuffer* clusterConstantsBuffer = nullptr;
        RHIBuffer* clusterBuffer = nullptr;
        RHIBuffer* clusterLightIndexBuffer = nullptr;
    };

    /**
     * @brief Value-owned, byte-frozen realization of one frame light selection.
     *
     * Source light buffers are mutable upload allocations. This structure owns
     * copies made before graph composition, so graph imports and descriptor
     * binding snapshots can reference the exact same allocations.
     */
    struct FrozenFrameLightResources
    {
        RHIBufferRef lightConstantsBuffer;
        RHIBufferRef pointLightsBuffer;
        RHIBufferRef spotLightsBuffer;
        RHIBufferRef clusterConstantsBuffer;
        RHIBufferRef clusterBuffer;
        RHIBufferRef clusterLightIndexBuffer;
        /** Value decoded while copying the exact LightConstants bytes. */
        uint32 localShadowPageCount = 0;

        [[nodiscard]] bool IsComplete() const noexcept
        {
            return lightConstantsBuffer && pointLightsBuffer &&
                   spotLightsBuffer && clusterConstantsBuffer &&
                   clusterBuffer && clusterLightIndexBuffer;
        }

        [[nodiscard]] FrameLightResources Borrow() const noexcept
        {
            return FrameLightResources{
                lightConstantsBuffer.Get(), pointLightsBuffer.Get(),
                spotLightsBuffer.Get(), clusterConstantsBuffer.Get(),
                clusterBuffer.Get(), clusterLightIndexBuffer.Get()};
        }
    };

    struct FrameLightBindingResult
    {
        bool lightResourcesBound = false;
        bool clusteredLightResourcesBound = false;
        FrameLightFallbackReason fallbackReason = FrameLightFallbackReason::FallbackUnavailable;
        FrameClusteredLightFallbackReason clusteredFallbackReason =
            FrameClusteredLightFallbackReason::FallbackUnavailable;
    };

    /**
     * @brief All explicit inputs for one immutable record-owned lighting binding.
     *
     * The caller supplies the exact resources selected by its per-view lighting
     * plan.  This deliberately does not read PipelineCache's mutable current
     * frame bindings: a later frame may update those bindings before this
     * record executes.
     */
    struct LightingBindingSnapshotRequest
    {
        uint64 lightingPlanIdentity = 0;
        FrozenFrameLightResources frozenLightResources{};
        DirectionalShadowFrameResources directionalShadow{};
        RayTracedShadowFrameResources rayTracedShadow{};
        LocalShadowFrameResources localShadow{};
        EnvironmentIBLFrameResources environmentIBL{};
        /** Exact committed state used by deferred HDR lighting, set 0 / b21. */
        RHIBufferRef exposureStateBuffer;
        /**
         * Exact graph-owned GTAO visibility field used by this lighting record.
         * When omitted, the cache binds its immutable neutral-white R8 fallback.
         */
        RHITextureViewRef ambientOcclusionView;
        /** Content identity for ambientOcclusionView; required when a view is supplied. */
        uint64 ambientOcclusionFieldHash = 0;
        /** Late opaque-scene refraction pyramid (all-mip SRV). */
        RHITextureViewRef opaqueSceneColorPyramidView;
        RHISamplerRef opaqueSceneColorPyramidSampler;
        RenderOutputExtent opaqueSceneColorPyramidSourceExtent{};
        RenderOutputExtent opaqueSceneColorPyramidBaseExtent{};
        uint32 opaqueSceneColorPyramidMipCount = 0;
        Vec2 opaqueSceneColorRasterToUV{0.0f};
        /**
         * Exact graph-owned canonical R32_FLOAT depth pyramid paired with the
         * opaque scene-color pyramid. ThinTransmission reads matching mips to
         * reject foreground and depth-discontinuous refraction samples.
         * Omission retains the stable neutral fallback for non-transmission
         * draws, which never read this binding.
         */
        RHITextureViewRef transmissionDepthPyramidView;
        /**
         * Exact graph-owned RGBA16F Texture3D with integrated in-scattering
         * in rgb and transmittance in alpha.  Omission binds the immutable
         * (0, 0, 0, 1) neutral volume.
         */
        RHITextureViewRef froxelVolumetricLightingView;
        /** Non-zero only for a realized, non-neutral froxel plan. */
        uint64 froxelVolumetricLightingPlanIdentity = 0;
    };

    /**
     * @brief Strongly-owned set-0 lighting state for one exact lighting plan.
     *
     * The descriptor contains the frame view constants, CSM, local/clustered
     * lights, the mandatory fallback ray-traced mask, and IBL.  Every raw RHI
     * binding is paired with a strong owner here, so the descriptor remains
     * valid even when PipelineCache moves on to another frame.
     */
    struct LightingBindingSnapshot
    {
        uint64 lightingPlanIdentity = 0;
        RHIBufferRef viewConstantBuffer;
        RHITextureViewRef directionalShadowView;
        RHISamplerRef directionalShadowSampler;
        RHIBufferRef lightConstantsBuffer;
        RHIBufferRef pointLightsBuffer;
        RHIBufferRef spotLightsBuffer;
        RHITextureViewRef rayTracedShadowMaskView;
        bool rayTracedShadowEnabled = false;
        RHITextureViewRef localShadowAtlasView;
        bool localShadowEnabled = false;
        RHIBufferRef clusterConstantsBuffer;
        RHIBufferRef clusterBuffer;
        RHIBufferRef clusterLightIndexBuffer;
        RHITextureViewRef environmentIBLIrradianceView;
        RHITextureViewRef environmentIBLPrefilteredView;
        RHITextureViewRef environmentIBLBRDFLUTView;
        RHISamplerRef environmentIBLSampler;
        RHIBufferRef exposureStateBuffer;
        RHITextureViewRef ambientOcclusionView;
        uint64 ambientOcclusionFieldHash = 0;
        RHITextureViewRef opaqueSceneColorPyramidView;
        RHISamplerRef opaqueSceneColorPyramidSampler;
        RenderOutputExtent opaqueSceneColorPyramidSourceExtent{};
        RenderOutputExtent opaqueSceneColorPyramidBaseExtent{};
        uint32 opaqueSceneColorPyramidMipCount = 0;
        RHITextureViewRef transmissionDepthPyramidView;
        RHITextureViewRef froxelVolumetricLightingView;
        uint64 froxelVolumetricLightingPlanIdentity = 0;
        RHIDescriptorSetLayoutRef frameSetLayout;
        RHIDescriptorSetRef frameDescriptorSet;
        // Exact immutable set-0/b0 range, also consumed by Deferred b20.
        uint64 viewConstantOffset = 0;
        uint64 viewConstantSize = 0;

        [[nodiscard]] bool IsValid() const noexcept
        {
            return lightingPlanIdentity != 0 && viewConstantBuffer &&
                   viewConstantSize >= sizeof(ViewConstants) &&
                   viewConstantOffset <= viewConstantBuffer->GetSize() &&
                   viewConstantSize <= viewConstantBuffer->GetSize() - viewConstantOffset &&
                   directionalShadowView && directionalShadowSampler &&
                   lightConstantsBuffer && pointLightsBuffer &&
                   spotLightsBuffer && rayTracedShadowMaskView &&
                   localShadowAtlasView &&
                   clusterConstantsBuffer && clusterBuffer &&
                   clusterLightIndexBuffer && environmentIBLIrradianceView &&
                   environmentIBLPrefilteredView && environmentIBLBRDFLUTView &&
                   environmentIBLSampler && exposureStateBuffer &&
                   ambientOcclusionView && ambientOcclusionFieldHash != 0 &&
                   opaqueSceneColorPyramidView &&
                   opaqueSceneColorPyramidSampler &&
                   opaqueSceneColorPyramidSourceExtent.IsValid() &&
                   opaqueSceneColorPyramidBaseExtent.IsValid() &&
                   opaqueSceneColorPyramidMipCount != 0 &&
                   transmissionDepthPyramidView &&
                   froxelVolumetricLightingView &&
                   frameSetLayout && frameDescriptorSet;
        }

        [[nodiscard]] bool MatchesLightingPlan(uint64 expectedIdentity) const noexcept
        {
            return expectedIdentity != 0 && lightingPlanIdentity == expectedIdentity;
        }
    };

    struct ShadowDepthBiasState
    {
        float constantBias = 0.0f;
        float slopeScaledBias = 0.0f;
        float biasClamp = 0.0f;
    };

    /** @brief Direct-raster set-1/b0 ABI. */
    struct ObjectConstants
    {
        Mat4 world;
        Mat4 normalMatrix;
        Mat4 previousWorldViewProjection;
        Vec4 objectVelocityParams;
        Vec4 skinningParams;
    };

    /**
     * @brief GPU-scene-only compatibility payload required by its private b0.
     *
     * This intentionally preserves GPUSceneRaster.hlsli's historical fixed
     * palette tail without imposing that storage cost on direct object uploads.
     */
    struct alignas(16) GPUSceneLegacyObjectConstants
    {
        Mat4 world{};
        Mat4 normalMatrix{};
        Mat4 previousWorldViewProjection{};
        Vec4 objectVelocityParams{};
        Vec4 skinningParams{};
        Mat4 legacySkinningMatrices[RVX_GPU_SCENE_LEGACY_SKINNING_MATRIX_CAPACITY]{};
    };

    /** @brief Private set-1/b0 payload for one sealed GPU-scene raster record. */
    struct alignas(16) GPUSceneRasterObjectConstants
    {
        GPUSceneLegacyObjectConstants legacyObjectConstants{};
        std::array<uint32, 4> gpuSceneRasterCounts{};
    };

    static_assert(sizeof(ObjectConstants) == 224u);
    static_assert(offsetof(GPUSceneLegacyObjectConstants, world) ==
                  offsetof(ObjectConstants, world));
    static_assert(offsetof(GPUSceneLegacyObjectConstants, normalMatrix) ==
                  offsetof(ObjectConstants, normalMatrix));
    static_assert(offsetof(GPUSceneLegacyObjectConstants, previousWorldViewProjection) ==
                  offsetof(ObjectConstants, previousWorldViewProjection));
    static_assert(offsetof(GPUSceneLegacyObjectConstants, objectVelocityParams) ==
                  offsetof(ObjectConstants, objectVelocityParams));
    static_assert(offsetof(GPUSceneLegacyObjectConstants, skinningParams) ==
                  offsetof(ObjectConstants, skinningParams));
    static_assert(offsetof(GPUSceneLegacyObjectConstants, legacySkinningMatrices) ==
                  sizeof(ObjectConstants));
    static_assert(offsetof(GPUSceneRasterObjectConstants, legacyObjectConstants) == 0);
    static_assert(offsetof(GPUSceneRasterObjectConstants, gpuSceneRasterCounts) ==
                  sizeof(GPUSceneLegacyObjectConstants));

    /**
     * @brief Strongly-owned private GPU-scene raster binding state for one seal.
     *
     * This has no route-selection behavior.  It only preserves the resources
     * that a later renderer pass must bind at set 1 and retain for submission.
     */
    struct GPUSceneRasterBindingSnapshot
    {
        RHIBufferRef objectConstantBuffer;
        RHIBufferRef candidateBuffer;
        RHIBufferRef primitiveBuffer;
        RHIBufferRef transformBuffer;
        RHIDescriptorSetRef objectDescriptorSet;
        RHIDescriptorSetLayoutRef frameSetLayout;
        RHIDescriptorSetLayoutRef objectSetLayout;
        RHIDescriptorSetLayoutRef materialSetLayout;
        RHIPipelineLayoutRef pipelineLayout;
        RHIPipelineRef opaquePipeline;
        RHIPipelineRef instancedMaterialOpaquePipeline;
        RHIPipelineRef maskedPipeline;
        RHIPipelineRef depthPipeline;
        uint64 leaseVersion = 0;
        uint32 candidateCount = 0;
        uint32 primitiveCapacity = 0;
        uint32 transformCapacity = 0;

        [[nodiscard]] bool IsReadyForBinding() const;
        [[nodiscard]] bool RetainSubmissionResources(
            RenderSubmissionResourceBatch& batch) const;
    };

    /**
     * @brief Per-recording frame/object bindings used by graphics passes.
     *
     * The regular PipelineCache bindings are frame-global mutable rings.  A
     * graph recording that may execute after another recording therefore needs
     * private constant buffers and immutable descriptor-set snapshots.  The
     * snapshot owns both buffers/sets and assigns fixed object offsets without
     * touching the cache's current-frame cursors.
     */
    struct RasterDrawBindingSnapshot
    {
        RHIBufferRef viewConstantBuffer;
        RHIBufferRef objectConstantBuffer;
        SkinningPaletteBufferBinding skinningPalettes;
        RHIDescriptorSetRef frameDescriptorSet;
        RHIDescriptorSetRef objectDescriptorSet;
        std::vector<Ref<RefCounted>> retainedResources;
        uint64 objectConstantStride = 0;
        uint32 objectCapacity = 0;
        uint32 objectCursor = 0;
        bool hasExplicitSkinningPalettes = false;

        [[nodiscard]] bool IsValid() const noexcept
        {
            return viewConstantBuffer && objectConstantBuffer &&
                   skinningPalettes.IsWellFormed() && skinningPalettes.HasPalettes() &&
                   frameDescriptorSet && objectDescriptorSet &&
                   objectConstantStride != 0 && objectCapacity != 0;
        }
    };

    /**
     * @brief Record-owned set-1 bindings with no set-0/frame dependency.
     *
     * Transparent raster work binds a LightingBindingSnapshot at set 0. This
     * companion owns only object constants and its optional instance fallback,
     * so it cannot observe mutable frame descriptors or IBL state.
     */
    struct RasterObjectBindingSnapshot
    {
        RHIBufferRef objectConstantBuffer;
        SkinningPaletteBufferBinding skinningPalettes;
        RHIDescriptorSetRef objectDescriptorSet;
        std::vector<Ref<RefCounted>> retainedResources;
        uint64 objectConstantStride = 0;
        uint32 objectCapacity = 0;
        uint32 objectCursor = 0;
        bool hasExplicitSkinningPalettes = false;

        [[nodiscard]] bool IsValid() const noexcept
        {
            return objectConstantBuffer && skinningPalettes.IsWellFormed() &&
                   skinningPalettes.HasPalettes() && objectDescriptorSet &&
                   objectConstantStride != 0 && objectCapacity != 0;
        }
    };

    /**
     * @brief Immutable frame bindings for all cascades of one directional shadow record.
     *
     * A single upload page contains one aligned ViewConstants record per
     * cascade. Each descriptor set fixes binding 0 to a distinct range in that
     * page, so command recording cannot observe a later cascade overwrite.
     */
    struct DirectionalShadowCascadeBindingSnapshot
    {
        RHIBufferRef viewConstantPageBuffer;
        std::vector<RHIDescriptorSetRef> frameDescriptorSets;
        std::vector<Ref<RefCounted>> retainedResources;
        uint64 viewConstantStride = 0;

        [[nodiscard]] bool IsValid() const noexcept
        {
            return viewConstantPageBuffer && !frameDescriptorSets.empty() &&
                   viewConstantStride != 0;
        }
    };

    /** @brief One non-instanced, non-skinned object in a direct raster batch. */
    struct RigidObjectConstantInput
    {
        Mat4 worldMatrix{1.0f};
        Mat4 normalMatrix{1.0f};
        Mat4 previousWorldMatrix{1.0f};
        bool previousWorldViewProjectionValid = false;
        bool receivesShadow = false;
    };

    /** @brief One page-local object binding captured while a graph is recorded. */
    struct ObjectConstantBinding
    {
        RHIBufferRef constantBuffer;
        RHIBufferRef instanceBuffer;
        SkinningPaletteBufferBinding skinningPalettes;
        RHIDescriptorSetRef descriptorSet;
        uint64 pageIdentity = 0;
        std::array<uint32, 1> dynamicOffsets = {0};
        bool requiresInstanceBuffer = false;

        [[nodiscard]] bool IsValid() const noexcept
        {
            return constantBuffer && skinningPalettes.IsWellFormed() &&
                   skinningPalettes.HasPalettes() && descriptorSet && pageIdentity != 0 &&
                   (!requiresInstanceBuffer || instanceBuffer);
        }
    };

} // namespace RVX
