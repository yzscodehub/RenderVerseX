#pragma once

/**
 * @file ViewData.h
 * @brief View data for rendering - contains camera, viewport, and visible objects
 */

#include "Core/MathTypes.h"
#include "Core/Types.h"
#include "RHI/RHI.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Renderer/ShadowConstants.h"
#include "RenderContracts/RenderFrameTypes.h"
#include "RenderContracts/TemporalJitter.h"

#include <array>

namespace RVX
{
    inline constexpr float32 RVX_NATURE_MAX_WIND_OFFSET_METERS = 0.12f;
    class Camera;
    struct RenderFrameExecutionPlan;
    struct RenderFrameExecutionReport;
    struct RenderViewDrawPlan;
    struct RenderVisibilityResult;
    struct SceneMeshPassPreparation;
    struct SceneRenderInstanceBatchPlans;

    /**
     * @brief View data collected for rendering a single view/camera
     *
     * ViewData encapsulates all the information needed to render from a single
     * viewpoint, including camera matrices, viewport, and render targets.
     */
    struct ViewData
    {
        // =====================================================================
        // Camera Data
        // =====================================================================

        /// View matrix (world to camera)
        Mat4 viewMatrix = Mat4Identity();

        /// Canonical unjittered projection matrix (camera to clip).
        Mat4 projectionMatrix = Mat4Identity();

        /// Canonical unjittered view-projection matrix for culling and clusters.
        Mat4 viewProjectionMatrix = Mat4Identity();

        /// Current raster projection after the deterministic temporal jitter.
        Mat4 jitteredProjectionMatrix = Mat4Identity();

        /// Current raster view-projection after the deterministic temporal jitter.
        Mat4 jitteredViewProjectionMatrix = Mat4Identity();

        /// Inverse current raster view-projection for screen-space reconstruction.
        Mat4 inverseJitteredViewProjectionMatrix = Mat4Identity();

        /// Previous presented unjittered view-projection for temporal reprojection.
        Mat4 previousViewProjectionMatrix = Mat4Identity();

        /// Previous presented jittered view-projection for temporal reprojection.
        Mat4 previousJitteredViewProjectionMatrix = Mat4Identity();

        /// Whether previousViewProjectionMatrix contains a valid rendered frame
        uint8 previousViewProjectionValid = 0;

        /** @brief Current frame's deterministic sub-pixel jitter. */
        RenderTemporalJitter currentTemporalJitter;

        /** @brief Previous presented frame's deterministic sub-pixel jitter. */
        RenderTemporalJitter previousTemporalJitter;

        /// Inverse view matrix
        Mat4 inverseViewMatrix = Mat4Identity();

        /// Inverse projection matrix
        Mat4 inverseProjectionMatrix = Mat4Identity();

        /// Camera world position
        Vec3 cameraPosition{0.0f, 0.0f, 0.0f};

        /// Camera forward direction
        Vec3 cameraForward{0.0f, 0.0f, -1.0f};

        /// Object and light layers this view is allowed to render.
        uint32 cullingMask = ~0U;

        /// Main raster color/depth policy copied from the immutable frame view.
        RenderViewClearPolicy clearPolicy = RenderViewClearPolicy::Skybox;

        /// Value-owned clear color copied from the immutable frame view.
        Vec4 clearColor{0.1f, 0.1f, 0.15f, 1.0f};

        /// Near clip plane
        float nearPlane = 0.1f;

        /// Far clip plane
        float farPlane = 1000.0f;

        /// Field of view (radians, for perspective)
        float fieldOfView = 1.0472f;  // ~60 degrees

        // =====================================================================
        // Viewport
        // =====================================================================

        /// Viewport dimensions
        uint32_t viewportWidth = 0;
        uint32_t viewportHeight = 0;

        /// Viewport offset
        int32_t viewportX = 0;
        int32_t viewportY = 0;

        /// Aspect ratio
        float aspectRatio = 1.0f;

        // =====================================================================
        // Lighting Controls
        // =====================================================================

        /// Primary directional light direction; matches the previous hard-coded DefaultLit direction
        Vec3 directionalLightDirection{0.5f, -0.8f, 0.3f};

        /// Primary directional light intensity; matches the previous hard-coded DefaultLit radiance
        float directionalLightIntensity = 4.0f;

        /// Primary directional light RGB color; defaults to white for the existing visual baseline
        Vec3 directionalLightColor{1.0f, 1.0f, 1.0f};

        /// Directional shadow matrix for the selected primary light and cascade 0
        Mat4 directionalShadowViewProjection = Mat4Identity();

        /// Directional shadow matrices for active CSM cascades
        std::array<Mat4, RVX_MAX_DIRECTIONAL_SHADOW_CASCADES> directionalShadowViewProjections{};

        /// Absolute camera-forward split distances for active CSM cascades
        Vec4 directionalShadowCascadeSplits{0.0f, 0.0f, 0.0f, 0.0f};

        /// Absolute camera-forward fade widths before active CSM split boundaries
        Vec4 directionalShadowCascadeFadeDistances{0.0f, 0.0f, 0.0f, 0.0f};

        /// Number of active CSM cascades in directionalShadowViewProjections
        uint32 directionalShadowCascadeCount = 0;

        /// Directional shadow depth bias for manual shadow compare
        float directionalShadowDepthBias = 0.005f;

        /// Directional shadow darkening strength in [0, 1]
        float directionalShadowStrength = 1.0f;

        /// Reciprocal shadow map size used to derive the UV-space shadow filter step
        float directionalShadowInvMapSize = 0.0f;

        /// Shadow PCF radius in texels; multiplied by the inverse map size during upload
        float directionalShadowFilterRadiusTexels = 1.0f;

        /// Receiver normal offset in world units before projecting into the directional shadow map
        float directionalShadowNormalBias = 0.02f;

        /** Zero keeps fixed-radius PCF. Positive values enable PCSS. */
        float directionalShadowLightAngularRadius = 0.0f;
        bool specularAntialiasing = false;

        /// Enables directional shadow sampling when the frame descriptor has a valid map
        uint8 directionalShadowEnabled = 0;

        /// Enables ray-traced directional shadow mask sampling when the frame descriptor has a valid mask
        uint8 rayTracedShadowEnabled = 0;

        /// Screen-space filter radius in pixels for ray-traced shadow mask softening
        float rayTracedShadowFilterRadiusPixels = 1.0f;

        /// Composition strategy used when a ray-traced directional shadow mask is available
        RayTracedShadowMode rayTracedShadowMode = RayTracedShadowMode::ComplementRaster;

        // =====================================================================
        // Render Targets
        // =====================================================================

        /// Main color target
        RGTextureHandle colorTarget;

        /// Depth target
        RGTextureHandle depthTarget;

        /// Optional motion-vector target for temporal reprojection
        RGTextureHandle velocityTarget;

        /// Full-resolution mask for rejecting unstable temporal history
        RGTextureHandle reactiveMaskTarget;

        /**
         * Request full-resolution normal/material identity outputs for the
         * typed Toon outline post-process. Forward+ uses this to select its
         * on-demand MRT family; DeferredQuality reuses the canonical GBuffer.
         */
        uint8 toonOutlineRequested = 0;

        /// Source cubemap sampled by SkyboxPass when the frame selects a cubemap sky.
        RGTextureHandle environmentSkyTexture;

        /// Diffuse environment convolution sampled by DefaultLit.
        RGTextureHandle environmentIrradianceTexture;

        /// Specular prefiltered environment sampled by DefaultLit.
        RGTextureHandle environmentPrefilteredTexture;

        /// Split-sum BRDF integration lookup sampled by DefaultLit.
        RGTextureHandle environmentBRDFLUTTexture;

        /**
         * Immutable, prior-presented pre-exposure state imported once for this
         * graph recording. Every HDR producer must declare an exact SRV read
         * of this handle and bind the same allocation; it is never replaced
         * with a CPU-readback approximation or an implicit unit-exposure
         * fallback.
         */
        RGBufferHandle exposureState;

        /** Graph-independent ABI identity paired with exposureState. */
        uint32 exposureStateSchemaVersion = 0;
        uint32 exposureStateStride = 0;
        RenderExposureMode exposureStateMode = RenderExposureMode::ManualEV100;
        uint64 exposureStateConfigurationHash = 0;
        /** Exact prior-presented state identity, never derived from a GPU pointer. */
        uint64 exposureStateContentHash = 0;

        // =====================================================================
        // Environment / IBL-Approximate Ambient
        // =====================================================================

        /// Diffuse ambient color multiplier for the minimum IBL-approx path
        Vec3 iblDiffuseColor{1.0f, 1.0f, 1.0f};

        /// Diffuse ambient intensity; defaults to the previous DefaultLit value
        float iblDiffuseIntensity = 0.12f;

        /// Specular ambient color multiplier for the minimum IBL-approx path
        Vec3 iblSpecularColor{1.0f, 1.0f, 1.0f};

        /// Specular ambient intensity; defaults to the previous DefaultLit value
        float iblSpecularIntensity = 0.04f;

        /// Allows callers to disable IBL-approx ambient without changing colors
        uint8 iblAmbientEnabled = 1;

        /// Enables real texture IBL sampling when irradiance/prefilter/BRDF resources are ready
        uint8 textureIBLEnabled = 0;

        /// Number of mips in the prefiltered environment map used by texture IBL
        uint32 textureIBLPrefilteredMipLevels = 1;

        /// Exposure/intensity multiplier applied to texture IBL samples
        float textureIBLIntensity = 1.0f;

        /// Legacy non-IBL ambient floor; set to zero when texture IBL is ready
        float ambientFloorIntensity = 0.08f;

        /// Borrowed frame-owned execution contract published by SceneRenderer.
        /// Passes must not retain these pointers beyond the current frame.
        const RenderFrameExecutionPlan* renderFrameExecutionPlan = nullptr;
        /// Frozen semantic draw intent. Direct/GPU policy cannot mutate it.
        const RenderViewDrawPlan* renderDrawPlan = nullptr;
        const SceneMeshPassPreparation* meshPassPreparation = nullptr;
        const SceneRenderInstanceBatchPlans* instanceBatchPlans = nullptr;
        RenderFrameExecutionReport* renderFrameExecutionReport = nullptr;
        /// Borrowed frame/view-owned visibility output. Passes must not retain it.
        const RenderVisibilityResult* renderVisibility = nullptr;

        // =====================================================================
        // Frame Info
        // =====================================================================

        /// Current frame number
        uint64_t frameNumber = 0;

        /// Backend-neutral Direct-lane instancing policy for this frame.
        RenderInstancingMode instancingMode = RenderInstancingMode::Disabled;

        /// Reset temporal histories for this view, e.g. after camera cuts or large scene jumps
        bool resetTemporalHistory = false;

        /// Time since start (seconds)
        float time = 0.0f;

        /// Delta time (seconds)
        float deltaTime = 0.0f;

        /** Owner-channel flags, packed separately from the per-frame movement bit. */
        static constexpr uint32 RVX_LANDSCAPE_ATTRIBUTES = 2u;
        static constexpr uint32 RVX_FOLIAGE_ATTRIBUTES = 4u;
        uint32 natureAttributeFlags = 0;
        /** Horizontal displacement in metres, effect-clock phase, and enable flag. */
        Vec4 currentVegetationWind{0.0f};
        Vec4 previousVegetationWind{0.0f};
        /** Last forward distance integrated by the froxel field. Zero selects identity. */
        float32 froxelFarDepthMeters = 0.0f;

        /** @brief The parts of the projection that turn device depth into the distance along the view. */
        [[nodiscard]] Vec4 GetDeviceDepthProjection() const noexcept
        {
            return {projectionMatrix[2][2], projectionMatrix[3][2], projectionMatrix[2][3], projectionMatrix[3][3]};
        }

        [[nodiscard]] bool HasVegetationWind() const noexcept
        {
            return currentVegetationWind.w > 0.0f || previousVegetationWind.w > 0.0f;
        }

        // =====================================================================
        // Methods
        // =====================================================================

        /**
         * @brief Setup view data from a camera
         * @param camera The camera to extract data from
         * @param width Viewport width
         * @param height Viewport height
         */
        void SetupFromCamera(const Camera& camera, uint32_t width, uint32_t height);

        /** @brief Setup numeric view state without retaining a Camera. */
        void SetupFromSnapshot(
            const RenderViewSnapshot& snapshot,
            const Mat4& previousRenderedViewProjection,
            bool previousRenderedViewValid,
            bool resetHistory);

        /**
         * @brief Install the exact raster and prior-presented temporal state.
         *
         * Culling, clustering, and all canonical camera consumers continue to
         * use `viewProjectionMatrix`.  Raster and temporal consumers must use
         * the explicit jittered matrices instead, avoiding an implicit camera
         * convention change.
         */
        void SetTemporalJitter(
            const RenderTemporalJitter& currentJitter,
            const RenderTemporalJitter& previousJitter,
            const Mat4& previousPresentedJitteredViewProjection,
            bool previousPresentedJitteredViewValid);

        /** @brief Skybox may contribute only for the explicit Skybox policy. */
        [[nodiscard]] bool AllowsSkybox() const noexcept
        {
            return clearPolicy == RenderViewClearPolicy::Skybox;
        }

        /**
         * @brief Whether a transient scene-color target needs deterministic initialization.
         *
         * The current single-view post-process graph cannot import a prior
         * scene-color value for DepthOnly/Nothing.  It initializes a known
         * target before the later load operation rather than issuing an
         * undefined load; the raster policy itself remains unchanged.
         */
        [[nodiscard]] bool RequiresDeterministicTransientColorInitialization() const noexcept
        {
            return clearPolicy == RenderViewClearPolicy::DepthOnly ||
                   clearPolicy == RenderViewClearPolicy::Nothing;
        }

        /**
         * @brief Create RHI viewport struct
         */
        RHIViewport GetRHIViewport() const
        {
            return RHIViewport{
                static_cast<float>(viewportX),
                static_cast<float>(viewportY),
                static_cast<float>(viewportWidth),
                static_cast<float>(viewportHeight),
                0.0f, 1.0f
            };
        }

        /**
         * @brief Create RHI scissor rect
         */
        RHIRect GetRHIScissor() const
        {
            return RHIRect{
                viewportX, viewportY,
                viewportWidth, viewportHeight
            };
        }

        /** Optional read-only atlas of local diffuse irradiance and visibility moments. */
        RGTextureHandle localIrradianceTexture{};
        bool deferredDirectInstancing = false;
    };

} // namespace RVX
