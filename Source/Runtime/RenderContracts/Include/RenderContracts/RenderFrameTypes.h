#pragma once

/**
 * @file RenderFrameTypes.h
 * @brief Shared scene, view, frame-policy, and extraction value contracts.
 */

#include "Core/MathTypes.h"
#include "Core/Diagnostics/SkinningPaletteHash.h"
#include "Core/Types.h"
#include "RenderContracts/FeatureRenderSnapshot.h"
#include "RenderContracts/RenderAmbientOcclusion.h"
#include "RenderContracts/RenderExposure.h"
#include "RenderContracts/RenderIdentity.h"
#include "RenderContracts/RenderMaterial.h"
#include "RenderContracts/RenderPipelineProfile.h"

#include <array>
#include <limits>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

namespace RVX
{
    enum class RenderLightType : uint8
    {
        Directional = 0,
        Point = 1,
        Spot = 2
    };

    /**
     * @brief Authoring unit carried by RenderLightSnapshot::intensity.
     *
     * Unspecified is a construction sentinel only. It is rejected at the
     * extraction, mutation, and RenderScene boundaries so unitless lights
     * cannot enter a runtime lighting plan.
     */
    enum class RenderLightIntensityUnit : uint8
    {
        Unspecified = 0,
        Lux = 1,
        Candela = 2,
        Lumen = 3,
    };

    enum class RenderLightCanonicalizationCode : uint8
    {
        Success = 0,
        InvalidLightType,
        UnspecifiedIntensityUnit,
        InvalidIntensityUnit,
        InvalidIntensity,
        IncompatibleIntensityUnit,
        InvalidSpotCone,
        InvalidColorTemperature,
        IntensityOverflow,
    };

    /** @brief Canonical photometric result consumed by LightingFramePlan. */
    struct RenderLightCanonicalizationResult
    {
        RenderLightCanonicalizationCode code =
            RenderLightCanonicalizationCode::InvalidLightType;
        /** Directional lights canonicalize to Lux; local lights to Candela. */
        RenderLightIntensityUnit canonicalUnit = RenderLightIntensityUnit::Lux;
        float32 canonicalIntensity = 0.0f;
        /** Validated, but not color-transformed, authoring temperature. */
        std::optional<float32> colorTemperatureKelvin{};

        [[nodiscard]] bool Succeeded() const noexcept
        {
            return code == RenderLightCanonicalizationCode::Success;
        }
    };

    enum class RenderSkyMode : uint8
    {
        Disabled = 0,
        Cubemap = 1,
        Equirectangular = 2,
        Procedural = 3,
        SolidColor = 4
    };

    /** @brief Backend-neutral load/clear policy for one render view. */
    enum class RenderViewClearPolicy : uint8
    {
        Skybox = 0,
        SolidColor,
        DepthOnly,
        Nothing,
    };

    [[nodiscard]] constexpr bool IsValidRenderViewClearPolicy(
        RenderViewClearPolicy policy) noexcept
    {
        switch (policy)
        {
            case RenderViewClearPolicy::Skybox:
            case RenderViewClearPolicy::SolidColor:
            case RenderViewClearPolicy::DepthOnly:
            case RenderViewClearPolicy::Nothing: return true;
            default: return false;
        }
    }

    enum class RenderFrameCaptureKind : uint8
    {
        None = 0,
        Color = 1,
        Depth = 2,
        ObjectId = 3
    };

    enum class RenderExtractionCode : uint8
    {
        Complete = 0,
        MissingProvider = 1,
        InvalidResourceReference = 2,
        InvalidNumericValue = 3,
        CountMismatch = 4
    };

    /**
     * @brief Returns whether an object or light layer participates in a view.
     *
     * The predicate is deliberately value-only so Direct, GPU-driven, and
     * shadow/light selection all consume the same camera-layer semantics.
     */
    [[nodiscard]] constexpr bool IsRenderLayerVisible(
        uint32 layerMask,
        uint32 cullingMask) noexcept
    {
        return (layerMask & cullingMask) != 0;
    }

    /** @brief Deterministic update-owned time and sequence for one render frame. */
    struct RenderFrameStamp
    {
        uint64 sequence = 0;
        float64 absoluteTimeSeconds = 0.0;
        float32 deltaTimeSeconds = 0.0f;

        friend bool operator==(const RenderFrameStamp&, const RenderFrameStamp&) =
            default;
    };

    /** @brief Cross-thread identity of the exact scene/output configuration. */
    struct RenderFrameIdentity
    {
        uint64 frameSequence = 0;
        uint64 sceneRevision = 0;
        uint64 surfaceGeneration = 0;
        uint64 configurationRevision = 0;

        [[nodiscard]] constexpr bool IsValid() const noexcept
        {
            return frameSequence != 0 && sceneRevision != 0 &&
                   surfaceGeneration != 0 && configurationRevision != 0;
        }

        friend bool operator==(const RenderFrameIdentity&,
                               const RenderFrameIdentity&) = default;
    };

    /**
     * @brief Explicit ECS provenance for a retained RenderScene object.
     *
     * Render object IDs are opaque, collision-checked map keys. They are never
     * decoded as if they were packed ECS handles; source slot reuse is instead
     * validated through this value.
     */
    struct RenderSceneObjectSourceIdentity
    {
        uint64 sceneRuntimeId = 0;
        uint32 entitySlot = std::numeric_limits<uint32>::max();
        uint32 entityGeneration = 0;

        [[nodiscard]] constexpr bool IsValid() const noexcept
        {
            return sceneRuntimeId != 0 &&
                   entitySlot != std::numeric_limits<uint32>::max();
        }

        friend constexpr bool operator==(const RenderSceneObjectSourceIdentity&,
                                         const RenderSceneObjectSourceIdentity&) =
            default;
    };

    /** @brief Deterministic effect clock independent of presentation wall time. */
    struct EffectFrameTime
    {
        uint64 simulationTick = 0;
        float32 fixedDeltaSeconds = 0.0f;
        float64 simulationSeconds = 0.0;
        uint32 deterministicSeed = 0;

        friend bool operator==(const EffectFrameTime&, const EffectFrameTime&) =
            default;
    };

    /** @brief Backend-neutral output extent used by view and history contracts. */
    struct RenderOutputExtent
    {
        uint32 width = 0;
        uint32 height = 0;

        [[nodiscard]] constexpr bool IsValid() const noexcept
        {
            return width != 0 && height != 0;
        }

        friend bool operator==(const RenderOutputExtent&,
                               const RenderOutputExtent&) = default;
    };

    /** @brief Semantic role preventing histories from aliasing across view kinds. */
    enum class ViewRole : uint8
    {
        Main = 0,
        Shadow,
        Reflection,
        Editor,
    };

    [[nodiscard]] constexpr bool IsValidViewRole(ViewRole role) noexcept
    {
        switch (role)
        {
            case ViewRole::Main:
            case ViewRole::Shadow:
            case ViewRole::Reflection:
            case ViewRole::Editor: return true;
            default: return false;
        }
    }

    /** @brief Exact generation-qualified identity of one logical render view. */
    struct RenderViewIdentity
    {
        uint64 sceneRuntimeId = 0;
        uint64 cameraEntityPacked = 0;
        /** @brief Reserved for stereo/cubemap views; zero is the primary mono view. */
        uint32 subViewIndex = 0;
        ViewRole role = ViewRole::Main;

        [[nodiscard]] constexpr bool IsValid() const noexcept
        {
            return sceneRuntimeId != 0 && cameraEntityPacked != 0 &&
                   IsValidViewRole(role);
        }

        friend bool operator==(const RenderViewIdentity&,
                               const RenderViewIdentity&) = default;
    };

    struct RenderViewSnapshot
    {
        RenderViewIdentity identity;
        /** @brief Explicit camera discontinuity revision copied from Scene. */
        uint64 cameraCutRevision = 0;
        Mat4 viewMatrix{1.0f};
        Mat4 projectionMatrix{1.0f};
        Mat4 viewProjectionMatrix{1.0f};
        Mat4 inverseViewProjectionMatrix{1.0f};
        Vec3 cameraPosition{0.0f};
        Vec3 cameraDirection{0.0f, 0.0f, -1.0f};
        Vec3 cameraUp{0.0f, 1.0f, 0.0f};
        uint32 viewportX = 0;
        uint32 viewportY = 0;
        uint32 viewportWidth = 0;
        uint32 viewportHeight = 0;
        /** @brief Object and light layers this view is allowed to consume. */
        uint32 cullingMask = ~0U;
        /** @brief Main raster color/depth load semantics for this view. */
        RenderViewClearPolicy clearPolicy = RenderViewClearPolicy::Skybox;
        /** @brief Clear color used when clearPolicy requests a color clear. */
        Vec4 clearColor{0.1f, 0.1f, 0.15f, 1.0f};
        float32 nearPlane = 0.1f;
        float32 farPlane = 1000.0f;
        float64 absoluteTime = 0.0;
        float32 deltaTime = 0.0f;
        float32 exposure = 1.0f;
    };

    /**
     * @brief Immutable output family carried by one frame packet.
     *
     * GFX01 intentionally supports exactly one view. The collection is part of
     * the durable contract so future stereo or reflection families do not need
     * to reinterpret a process-global history slot.
     */
    struct RenderViewFamilySnapshot
    {
        RenderFrameStamp frame;
        RenderFrameIdentity identity;
        EffectFrameTime effectTime;
        RenderOutputExtent extent;
        uint64 familyId = 0;
        uint32 primaryViewIndex = 0;
        std::vector<RenderViewSnapshot> views;
    };

    /** @brief Exact key of temporal resources compatible with one presented view. */
    struct RenderViewHistoryIdentity
    {
        /** @brief Frame that produced the history resource represented by this key. */
        RenderFrameIdentity previousFrame;
        RenderViewIdentity view;
        RenderOutputExtent extent;
        uint64 familyId = 0;
        uint64 worldRevision = 0;
        uint64 temporalEpoch = 0;
        uint64 formatRevision = 0;
        uint64 surfaceGeneration = 0;
        uint64 cameraCutRevision = 0;

        [[nodiscard]] constexpr bool IsValid() const noexcept
        {
            return previousFrame.IsValid() && view.IsValid() &&
                   extent.IsValid() && familyId != 0 && worldRevision != 0 &&
                   temporalEpoch != 0 && formatRevision != 0 &&
                   surfaceGeneration != 0 &&
                   surfaceGeneration == previousFrame.surfaceGeneration &&
                   cameraCutRevision != 0;
        }

        friend bool operator==(const RenderViewHistoryIdentity&,
                               const RenderViewHistoryIdentity&) = default;
    };

    /** @brief Bit reasons explaining why a prior temporal resource cannot be used. */
    enum class RenderHistoryResetReason : uint32
    {
        None = 0,
        FirstFrame = 1U << 0U,
        ViewChanged = 1U << 1U,
        ViewFamilyChanged = 1U << 2U,
        SceneDiscontinuity = 1U << 3U,
        TemporalEpochChanged = 1U << 4U,
        CameraCut = 1U << 5U,
        SurfaceChanged = 1U << 6U,
        Resize = 1U << 7U,
        ExplicitDiscontinuity = 1U << 8U,
        HistoryUnavailable = 1U << 9U,
        FormatChanged = 1U << 10U,
        ConfigurationChanged = 1U << 11U,
    };

    [[nodiscard]] constexpr RenderHistoryResetReason operator|(
        RenderHistoryResetReason lhs,
        RenderHistoryResetReason rhs) noexcept
    {
        using Value = std::underlying_type_t<RenderHistoryResetReason>;
        return static_cast<RenderHistoryResetReason>(
            static_cast<Value>(lhs) | static_cast<Value>(rhs));
    }

    constexpr RenderHistoryResetReason& operator|=(
        RenderHistoryResetReason& lhs,
        RenderHistoryResetReason rhs) noexcept
    {
        lhs = lhs | rhs;
        return lhs;
    }

    [[nodiscard]] constexpr bool HasRenderHistoryResetReason(
        RenderHistoryResetReason reasons,
        RenderHistoryResetReason reason) noexcept
    {
        using Value = std::underlying_type_t<RenderHistoryResetReason>;
        return (static_cast<Value>(reasons) & static_cast<Value>(reason)) != 0;
    }

    /** @brief Fail-closed history decision for one accepted view candidate. */
    struct RenderHistoryAvailability
    {
        RenderViewHistoryIdentity identity;
        RenderHistoryResetReason resetReasons =
            RenderHistoryResetReason::HistoryUnavailable;
        bool available = false;

        [[nodiscard]] constexpr bool IsConsistent() const noexcept
        {
            return identity.IsValid() &&
                   (available ==
                    (resetReasons == RenderHistoryResetReason::None));
        }
    };

    struct RenderSubmeshMaterialBinding
    {
        uint32 submeshIndex = 0;
        RenderResourceHandle material;
        RenderMaterialMode materialMode = RenderMaterialMode::Opaque;
    };

    /**
     * @brief Source metadata for a complete, canonical skinning palette.
     *
     * `providerComponentId` is the packed Scene ComponentHandle, including its
     * generation. `sourceModelResourceId` intentionally remains the stable
     * resource identity rather than pretending ResourceId has a generation.
     */
    struct RenderSkinningPaletteMetadata
    {
        uint64 providerComponentId = 0;
        uint64 sourceModelResourceId = 0;
        uint64 poseSequence = 0;
        uint64 paletteHash = 0;
        uint32 paletteCount = 0;

        [[nodiscard]] bool IsValidFor(
            std::span<const Mat4> matrices) const noexcept
        {
            if (providerComponentId == 0 || sourceModelResourceId == 0 ||
                poseSequence == 0 || paletteCount == 0 ||
                paletteCount != matrices.size())
            {
                return false;
            }
            const SkinningPaletteHash computed =
                ComputeSkinningPaletteHash(matrices);
            return computed.IsValid() && computed.matrixCount == paletteCount &&
                   computed.value == paletteHash;
        }
    };

    struct RenderPrimitiveSnapshot
    {
        uint64 objectId = 0;
        RenderSceneObjectSourceIdentity source;
        RenderResourceHandle mesh;
        std::vector<RenderSubmeshMaterialBinding> submeshes;
        RenderResourceHandle material;
        RenderResourceHandle fallbackMesh;
        RenderResourceHandle fallbackMaterial;
        Mat4 worldTransform{1.0f};
        Mat4 previousWorldTransform{1.0f};
        Vec3 boundsMin{0.0f};
        Vec3 boundsMax{0.0f};
        uint32 flags = 0;
        uint32 layerMask = 0xFFFFFFFFU;
        uint64 sortKey = 0;
        std::vector<Mat4> skinMatrices;
        /** True when a Scene provider supplied this palette, even if malformed. */
        bool hasSkinningPaletteProvider = false;
        RenderSkinningPaletteMetadata skinningPalette{};

        [[nodiscard]] bool HasValidSkinningPalette() const noexcept
        {
            return hasSkinningPaletteProvider &&
                   skinningPalette.IsValidFor(skinMatrices);
        }
    };

    struct RenderLightSnapshot
    {
        uint64 lightId = 0;
        RenderSceneObjectSourceIdentity source;
        RenderLightType type = RenderLightType::Directional;
        Vec3 position{0.0f};
        Vec3 direction{0.0f, -1.0f, 0.0f};
        Vec3 color{1.0f};
        float32 intensity = 1.0f;
        float32 range = 0.0f;
        float32 innerConeRadians = 0.0f;
        float32 outerConeRadians = 0.0f;
        RenderResourceHandle shadowResource;
        /** @brief View-layer membership used during lighting/shadow selection. */
        uint32 layerMask = ~0U;
        bool castsShadows = false;
        /** Explicit authoring unit for intensity; Unspecified is rejected. */
        RenderLightIntensityUnit intensityUnit =
            RenderLightIntensityUnit::Unspecified;
        /** Optional blackbody authoring temperature in the closed [1000, 40000] K range. */
        std::optional<float32> colorTemperatureKelvin{};
    };

    /**
     * @brief Convert one light's intensity to the canonical photometric unit.
     *
     * Directional values become Lux. Point and Spot values become Candela.
     * Spot outerConeRadians is a half-opening angle; Lumen conversion uses
     * its cone solid angle 2*pi*(1-cos(outerConeRadians)).
     */
    [[nodiscard]] RenderLightCanonicalizationResult
    CanonicalizeRenderLightSnapshot(const RenderLightSnapshot& light) noexcept;

    struct RenderSkySnapshot
    {
        RenderSkyMode mode = RenderSkyMode::Disabled;
        RenderResourceHandle skyTexture;
        Vec3 tint{1.0f};
        Vec3 sunDirection{0.0f, 1.0f, 0.0f};
        Vec3 sunColor{1.0f};
        Vec3 zenithColor{0.2f, 0.4f, 0.8f};
        Vec3 horizonColor{0.7f, 0.8f, 0.9f};
        Vec3 groundColor{0.3f, 0.25f, 0.2f};
        float32 intensity = 1.0f;
        float32 rotationRadians = 0.0f;
        float32 blurLevel = 0.0f;
        float32 scatteringIntensity = 1.0f;
    };

    struct RenderEnvironmentSnapshot
    {
        RenderResourceHandle irradianceTexture;
        RenderResourceHandle prefilteredTexture;
        RenderResourceHandle brdfLutTexture;
        float32 intensity = 1.0f;
        RenderResourceHandle localIrradianceTexture{};
    };

    enum class RenderToneMappingOperator : uint8
    {
        Reinhard = 0,
        ReinhardExtended = 1,
        ACES = 2,
        Uncharted2 = 3,
        Neutral = 4,
        None = 5
    };

    /**
     * @brief The single anti-aliasing path selected for one rendered frame.
     *
     * A frame may not request both spatial and temporal anti-aliasing.  The
     * renderer resolves this value into the corresponding post-process
     * feature; temporal mode additionally requires a velocity input.
     */
    enum class RenderAntiAliasingMode : uint8
    {
        None = 0,
        FXAA = 1,
        TAA = 2,
    };

    [[nodiscard]] constexpr bool IsValidRenderAntiAliasingMode(
        RenderAntiAliasingMode mode) noexcept
    {
        switch (mode)
        {
            case RenderAntiAliasingMode::None:
            case RenderAntiAliasingMode::FXAA:
            case RenderAntiAliasingMode::TAA: return true;
            default: return false;
        }
    }

    struct RenderPostProcessSettings
    {
        bool enabled = true;
        /**
         * @brief Request the renderer-owned velocity output without claiming a
         * temporal resolve is available.
         */
        bool enableVelocityOutput = false;
        /** @brief The sole anti-aliasing method requested for this frame. */
        RenderAntiAliasingMode antiAliasingMode =
            RenderAntiAliasingMode::FXAA;
        bool enableBloom = true;
        bool enableColorGrading = true;
        /** @brief Material-aware Toon silhouette/crease pass in HDR. */
        bool enableToonOutline = false;
        /** @brief Relative device-depth discontinuity threshold. */
        float32 toonOutlineDepthThreshold = 0.015f;
        /** @brief Oct-normal discontinuity threshold in [0, 2]. */
        float32 toonOutlineNormalThreshold = 0.20f;
        /** @brief Immutable GTAO policy; only indirect lighting may consume it. */
        RenderAmbientOcclusionSettings ambientOcclusion{};
        /** @brief Reserved for the verified Hi-Z reflection path in GFX19. */
        bool enableSSR = false;
        bool enableRayTracedReflectionDenoise = true;
        RenderToneMappingOperator toneMappingOperator =
            RenderToneMappingOperator::ACES;
        /**
         * @brief Sole authority for renderer exposure policy.
         *
         * RenderViewSnapshot::exposure remains a compatibility value owned by
         * the scene/camera pipeline; it does not override this setting.
         */
        RenderExposureSettings exposureSettings{};
        float32 gamma = 2.2f;
        float32 bloomThreshold = 1.0f;
        float32 bloomIntensity = 1.0f;
        float32 bloomRadius = 0.5f;
        float32 colorGradingContrast = 1.0f;
        float32 colorGradingSaturation = 1.0f;
        float32 colorGradingBrightness = 0.0f;
        /** Scene-linear Bradford gains. Three zeroes bypass adaptation.
         * The independent fourth value scales a bounded local EV adjustment. */
        std::array<float32, 4> displayResponse{};
        /** Windows DX12/Vulkan study. Requires a native 2560x1440 color
         * request without a pixel probe, with ToneMapping and ColorGrading.
         * Other frames perform no readback. */
        bool captureDisplayInput = false;
    };

    /** Explicit local-atlas controls for paired diagnostic presentations. */
    enum class RenderLocalShadowStudy : uint8
    {
        Disabled = 0,
        FullCapacity = 1,
        OnDemand = 2,
        ReuseStatic = 3,
    };

    struct RenderShadowSettings
    {
        bool enabled = true;
        uint32 atlasResolution = 4096;
        uint32 cascadeCount = 4;
        float32 maxDistance = 200.0f;
        float32 cascadeSplitLambda = 0.95f;
        float32 filterRadiusTexels = 1.0f;
        float32 shadowBias = 0.005f;
        float32 normalBias = 0.02f;
        float32 cascadeBlendRatio = 0.05f;
        /** Opt-in contact-hardening filtering for the directional cascades. */
        bool softContactHardening = false;
        /** Directional emitter angular radius, in radians. */
        float32 lightAngularRadiusRadians = 0.009f;
        /** Widen specular lobes using rasterized normal variance. */
        bool specularAntialiasing = false;
        RenderLocalShadowStudy localStudy = RenderLocalShadowStudy::Disabled;
    };

    /**
     * @brief Immutable, backend-neutral participating-media policy for one frame.
     *
     * A zero density is an intentional exact-identity request: composition must
     * not allocate, sample, or composite a volumetric field for that frame.
     * Every remaining value stays explicit and validated even in that mode, so
     * enabling the effect on a later frame cannot expose latent invalid state.
     */
    struct RenderVolumetricLightingSettings
    {
        bool enabled = false;
        bool enableTemporalReprojection = true;
        bool enableDirectionalShadowing = true;
        bool enableLocalShadowing = true;
        /** Extinction/scattering density in reciprocal meters. */
        float32 density = 0.0f;
        /** Henyey-Greenstein anisotropy in the open physical interval (-1, 1). */
        float32 anisotropy = 0.0f;
        float32 maxDistanceMeters = 128.0f;
        float32 heightFogBaseMeters = 0.0f;
        /** Non-negative exponential height-falloff coefficient in reciprocal meters. */
        float32 heightFogFalloffPerMeter = 0.0f;
        /** Temporal-history contribution when reprojection is enabled. */
        float32 temporalBlend = 0.90f;
    };

    enum class RenderGPUDrivenMode : uint8
    {
        Auto = 0,
        ForceEnabled,
        ForceDisabled,
    };

    inline const char* GetRenderGPUDrivenModeName(RenderGPUDrivenMode mode)
    {
        switch (mode)
        {
            case RenderGPUDrivenMode::Auto: return "Auto";
            case RenderGPUDrivenMode::ForceEnabled: return "ForceEnabled";
            case RenderGPUDrivenMode::ForceDisabled: return "ForceDisabled";
            default: return "Invalid";
        }
    }

    struct RenderGPUCullingSettings
    {
        RenderGPUDrivenMode mode = RenderGPUDrivenMode::Auto;
        uint32 maxVisibleObjects = 65536;
        bool enableOcclusionCulling = false;
        bool enableDistanceCulling = true;
        float32 maxDrawDistance = 1000.0f;
    };

    /** An opt-in, world-space receiver for the DX12 raw diffuse light-transport study. */
    struct RenderPointBounceProbe
    {
        Vec3 center{0.0f};
        Vec3 halfExtent{0.0f};
        Vec3 normal{0.0f};
        bool sampleLightCone = false; // Requires the dedicated solid-angle shader variant.
    };

    /** Presented GPU evidence. RGB means are scene-linear radiance before exposure,
     * including the receiver diffuse response exactly once. Visibility rays run
     * from the first opaque hit toward the point light. The direct reference
     * at the receiver is separate and never contributes to meanTotalRadiance. */
    struct RenderPointBounceStats
    {
        uint64 frameSequence = 0;
        uint64 lightId = 0;
        Vec3 lightPosition{0.0f};
        Vec3 lightColor{0.0f};
        float32 range = 0.0f;
        float32 candela = 0.0f;
        uint32 samplesPerPixel = 0;
        uint32 receiverPixels = 0;
        uint32 primaryRays = 0;
        uint32 visibilityRays = 0;
        uint32 blockedRays = 0;
        uint32 unsupportedRays = 0;
        uint32 directRays = 0;
        uint32 outsideRightRays = 0; // Subset of visibilityRays starting beyond the right clip plane.
        float32 lightRightDistance = 0.0f; // Signed metres, positive outside.
        uint32 globalVisibilityRays = 0;
        uint32 globalBlockedRays = 0;
        uint32 globalUnsupportedRays = 0;
        uint32 litSurfacePixels = 0;
        uint32 receiverLitPixels = 0;
        // Cone queries supplement the ordinary GI rays. Each primary
        // sample traces one extra ray, reuses its first hit or contributes
        // zero without a trace. The same partition is reported per frame.
        bool sampleLightCone = false;
        uint32 globalReceiverPixels = 0;
        uint32 coneRays = 0;
        uint32 reusedRays = 0;
        uint32 zeroSamples = 0;
        uint32 diffuseFirstHits = 0;
        uint32 globalConeRays = 0;
        uint32 globalReusedRays = 0;
        uint32 globalZeroSamples = 0;
        uint32 globalDiffuseFirstHits = 0;
        Vec3 meanDirectRadiance{0.0f};
        Vec3 meanIndirectRadiance{0.0f}; // Increment from the admitted point light.
        Vec3 meanTotalRadiance{0.0f};    // Unfiltered total indirect diffuse.
    };

    enum class RenderSceneGICacheMode : uint8
    {
        Disabled = 0,
        Source = 1,
        Fill = 2,
        Verify = 3,
        Reuse = 4,
    };

    using RenderSceneGISurfaceMode = RenderSceneGICacheMode;
    using RenderSceneGIRadianceMode = RenderSceneGICacheMode;

    [[nodiscard]] inline constexpr const char* GetRenderSceneGICacheModeName(RenderSceneGICacheMode mode) noexcept
    {
        switch (mode)
        {
            case RenderSceneGICacheMode::Disabled: return "disabled";
            case RenderSceneGICacheMode::Source: return "source";
            case RenderSceneGICacheMode::Fill: return "fill";
            case RenderSceneGICacheMode::Verify: return "verify";
            case RenderSceneGICacheMode::Reuse: return "reuse";
            default: return "unknown";
        }
    }

    [[nodiscard]] inline constexpr const char* GetRenderSceneGISurfaceModeName(RenderSceneGISurfaceMode mode) noexcept
    {
        return GetRenderSceneGICacheModeName(mode);
    }

    [[nodiscard]] inline constexpr const char* GetRenderSceneGIRadianceModeName(RenderSceneGIRadianceMode mode) noexcept
    {
        return GetRenderSceneGICacheModeName(mode);
    }

    enum class RenderSceneGIAdaptiveMode : uint8
    {
        Disabled = 0,
        Observe = 1,
        Reuse = 2,
    };

    [[nodiscard]] inline constexpr const char* GetRenderSceneGIAdaptiveModeName(RenderSceneGIAdaptiveMode mode) noexcept
    {
        switch (mode)
        {
            case RenderSceneGIAdaptiveMode::Disabled: return "disabled";
            case RenderSceneGIAdaptiveMode::Observe: return "observe";
            case RenderSceneGIAdaptiveMode::Reuse: return "reuse";
            default: return "unknown";
        }
    }

    /** Independent experimental switches. The full-density material path is zero. */
    struct RenderSceneGISamplingSettings
    {
        static constexpr uint32 RVX_VERSION = 1u;
        static constexpr uint32 RVX_OPACITY_ONLY = 1u;
        static constexpr uint32 RVX_SHARE_RECEIVERS = 2u;
        static constexpr uint32 RVX_AUDIT_MASKS = 4u;
        static constexpr uint32 RVX_COMPARE_OPACITY = 8u;
        static constexpr uint32 RVX_SCREEN_TRACE = 16u;
        static constexpr uint32 RVX_SCREEN_VERIFY = 32u;
        static constexpr uint32 RVX_GATHER_PROBES = 64u;
        static constexpr uint32 RVX_SURFACE_CACHE = 128u;
        static constexpr uint32 RVX_RADIANCE_CACHE = 256u;
        static constexpr uint32 RVX_ADAPTIVE = 512u;

        bool opacityOnly = false;
        bool shareReceivers = false;
        bool auditMasks = false;
        bool compareOpacity = false;
        bool screenTrace = false;
        bool verifyScreen = false;
        bool gatherProbes = false;
        RenderSceneGISurfaceMode surfaceMode = RenderSceneGISurfaceMode::Disabled;
        RenderSceneGIRadianceMode radianceMode = RenderSceneGIRadianceMode::Disabled;
        RenderSceneGIAdaptiveMode adaptiveMode = RenderSceneGIAdaptiveMode::Disabled;

        [[nodiscard]] constexpr uint32 Flags() const noexcept
        {
            return (opacityOnly ? RVX_OPACITY_ONLY : 0u) |
                   (shareReceivers ? RVX_SHARE_RECEIVERS : 0u) |
                   (auditMasks ? RVX_AUDIT_MASKS : 0u) |
                   (compareOpacity ? RVX_COMPARE_OPACITY : 0u) |
                   (screenTrace ? RVX_SCREEN_TRACE : 0u) |
                   (verifyScreen ? RVX_SCREEN_VERIFY : 0u) |
                   (gatherProbes ? RVX_GATHER_PROBES : 0u) |
                   (surfaceMode != RenderSceneGISurfaceMode::Disabled ? RVX_SURFACE_CACHE : 0u) |
                   (radianceMode != RenderSceneGIRadianceMode::Disabled ? RVX_RADIANCE_CACHE : 0u) |
                   (adaptiveMode != RenderSceneGIAdaptiveMode::Disabled ? RVX_ADAPTIVE : 0u);
        }

        [[nodiscard]] static constexpr uint32 VersionForFlags(uint32 flags) noexcept
        {
            if (flags & RVX_ADAPTIVE) return 5u;
            if (flags & RVX_RADIANCE_CACHE) return 4u;
            if (flags & RVX_SURFACE_CACHE) return 3u;
            return (flags & RVX_GATHER_PROBES) ? 2u : RVX_VERSION;
        }

        [[nodiscard]] static constexpr bool ValidFlags(uint32 flags) noexcept
        {
            if (flags & RVX_ADAPTIVE)
                return (flags & ~RVX_OPACITY_ONLY) == (RVX_ADAPTIVE | RVX_GATHER_PROBES);
            if (flags & RVX_RADIANCE_CACHE)
                return (flags & ~RVX_OPACITY_ONLY) == (RVX_RADIANCE_CACHE | RVX_GATHER_PROBES);
            if (flags & RVX_SURFACE_CACHE)
                return (flags & ~RVX_OPACITY_ONLY) == (RVX_SURFACE_CACHE | RVX_GATHER_PROBES);
            if (flags & RVX_GATHER_PROBES)
                return (flags & ~(RVX_GATHER_PROBES | RVX_OPACITY_ONLY)) == 0u;
            constexpr uint32 common = RVX_OPACITY_ONLY | RVX_SHARE_RECEIVERS;
            if (flags & RVX_SCREEN_TRACE)
                return (flags & ~(common | RVX_SCREEN_TRACE | RVX_SCREEN_VERIFY)) == 0u;
            constexpr uint32 compare = RVX_OPACITY_ONLY | RVX_AUDIT_MASKS;
            return (flags & ~(common | RVX_AUDIT_MASKS | RVX_COMPARE_OPACITY)) == 0u &&
                   (!(flags & RVX_COMPARE_OPACITY) || (flags & compare) == compare);
        }

        [[nodiscard]] static constexpr bool ValidSurfaceMode(uint32 flags, RenderSceneGISurfaceMode mode) noexcept
        {
            if (!(flags & RVX_SURFACE_CACHE)) return mode == RenderSceneGISurfaceMode::Disabled;
            return ValidFlags(flags) && mode >= RenderSceneGISurfaceMode::Source &&
                   mode <= RenderSceneGISurfaceMode::Reuse;
        }

        [[nodiscard]] static constexpr bool ValidAdaptiveMode(uint32 flags, RenderSceneGIAdaptiveMode mode) noexcept
        {
            if (!(flags & RVX_ADAPTIVE)) return mode == RenderSceneGIAdaptiveMode::Disabled;
            return ValidFlags(flags) && (mode == RenderSceneGIAdaptiveMode::Observe ||
                                         mode == RenderSceneGIAdaptiveMode::Reuse);
        }

        [[nodiscard]] constexpr bool HasValidAdaptiveMode() const noexcept
        {
            return ValidAdaptiveMode(Flags(), adaptiveMode);
        }

        [[nodiscard]] static constexpr bool ValidCacheModes(
            uint32 flags, RenderSceneGISurfaceMode surface, RenderSceneGIRadianceMode radiance,
            RenderSceneGIAdaptiveMode adaptive = RenderSceneGIAdaptiveMode::Disabled) noexcept
        {
            if (!ValidFlags(flags) || !ValidSurfaceMode(flags, surface) || !ValidAdaptiveMode(flags, adaptive))
                return false;
            return (flags & RVX_RADIANCE_CACHE) ? radiance >= RenderSceneGICacheMode::Source && radiance <= RenderSceneGICacheMode::Reuse
                                               : radiance == RenderSceneGICacheMode::Disabled;
        }

        [[nodiscard]] constexpr bool HasValidCacheModes() const noexcept
        {
            return ValidCacheModes(Flags(), surfaceMode, radianceMode, adaptiveMode);
        }

        [[nodiscard]] constexpr RenderSceneGICacheMode CacheMode() const noexcept
        {
            if (!HasValidCacheModes()) return RenderSceneGICacheMode::Disabled;
            return surfaceMode != RenderSceneGICacheMode::Disabled ? surfaceMode : radianceMode;
        }

        [[nodiscard]] constexpr bool HasValidSurfaceMode() const noexcept
        {
            return radianceMode == RenderSceneGIRadianceMode::Disabled
                ? ValidSurfaceMode(Flags(), surfaceMode) : HasValidCacheModes();
        }

        [[nodiscard]] bool operator==(const RenderSceneGISamplingSettings&) const noexcept = default;
    };

    /** One screen query per traced receiver. Verification still traces every
     * first segment and classifies each proposed hit exactly once. */
    struct RenderSceneGIScreenStats
    {
        uint32 attempted = 0;
        uint32 proposed = 0;
        uint32 reused = 0;
        uint32 hardwareFirst = 0;
        uint32 matched = 0;
        uint32 differentMaterial = 0;
        uint32 differentPosition = 0;
        uint32 differentNormal = 0;
        uint32 differentTransport = 0;
        uint32 eligibleSlots = 0;
        uint32 sceneBlocked = 0;

        [[nodiscard]] constexpr bool Matches(uint32 tracedReceivers, bool verify) const noexcept
        {
            const uint64 classified = uint64{matched} + differentMaterial + differentPosition +
                                      differentNormal + differentTransport;
            return attempted == tracedReceivers && proposed <= attempted &&
                   reused == (verify ? 0u : proposed) && uint64{hardwareFirst} + reused == attempted &&
                   classified == (verify ? proposed : 0u) && sceneBlocked <= 1u &&
                   (!sceneBlocked || !eligibleSlots) && (eligibleSlots || !proposed);
        }
    };

    /** The plan, compact ray dispatch and native gather each report their own work.
     * An active tile shares four transport directions across 4 to 64 receivers. */
    struct RenderSceneGIGatherStats
    {
        uint32 width = 0;
        uint32 height = 0;
        uint32 dispatchWidth = 0;
        uint32 dispatchHeight = 0;
        uint32 activeProbes = 0;
        uint32 probeDirections = 0;
        uint32 fallbackReceivers = 0;
        uint32 plannedFallback = 0;
        uint32 gatheredReceivers = 0;
        uint32 resolvedFallback = 0;
        uint32 probeRays = 0;
        uint32 fallbackRays = 0;
        uint32 plannedProbes = 0;
        uint32 plannedReceivers = 0;
        uint32 invalidPlans = 0;

        [[nodiscard]] constexpr bool Matches(uint32 receivers, uint32 traced, uint32 shared,
                                              uint32 segmentLimit) const noexcept
        {
            return Matches(receivers, traced, shared, segmentLimit, fallbackReceivers);
        }

        [[nodiscard]] constexpr bool Matches(uint32 receivers, uint32 traced, uint32 shared,
                                              uint32 segmentLimit, uint32 physicalFallback) const noexcept
        {
            const uint64 columns = (uint64{width} + 7u) / 8u;
            const uint64 rows = (uint64{height} + 7u) / 8u;
            const uint64 probes = activeProbes;
            const uint64 fallback = fallbackReceivers;
            return width && height && !invalidPlans && segmentLimit >= 32u && segmentLimit <= 64u &&
                   dispatchWidth == 4u * columns && dispatchHeight == rows &&
                   probes == plannedProbes && probes <= uint64{width / 8u} * (height / 8u) &&
                   probeDirections == 4u * probes &&
                   fallback == plannedFallback && fallback == resolvedFallback &&
                   probeDirections <= gatheredReceivers && gatheredReceivers <= 64u * probes &&
                   plannedReceivers == receivers && receivers == gatheredReceivers + fallback &&
                   receivers <= uint64{width} * height && physicalFallback <= fallback &&
                   traced == probes + physicalFallback && shared + probes == gatheredReceivers + fallback - physicalFallback &&
                   probeDirections <= probeRays && probeRays <= 2u * segmentLimit * uint64{probeDirections} &&
                   physicalFallback <= fallbackRays && fallbackRays <= 2u * segmentLimit * uint64{physicalFallback} &&
                   uint64{probeRays} + fallbackRays <= (std::numeric_limits<uint32>::max)();
        }

        // Each branch's segment counts include its own visibility work.
        [[nodiscard]] constexpr bool MatchesPhysicalRays(uint32 rays, uint32 shadowRays,
                                                          uint32 segmentLimit) const noexcept
        {
            return MatchesPhysicalRays(rays, shadowRays, segmentLimit, fallbackReceivers);
        }

        [[nodiscard]] constexpr bool MatchesPhysicalRays(uint32 rays, uint32 shadowRays,
                                                          uint32 segmentLimit, uint32 physicalFallback) const noexcept
        {
            return physicalFallback <= fallbackReceivers && uint64{probeRays} + fallbackRays == rays &&
                   probeRays <= uint64{probeDirections} * segmentLimit + shadowRays &&
                   fallbackRays <= uint64{physicalFallback} * segmentLimit + shadowRays;
        }
    };

    /** Aligned groups of four fallback receivers. Only reuse may replace
     * two individual paths, after both current-frame donors were traced. */
    struct RenderSceneGIAdaptiveStats
    {
        RenderSceneGIAdaptiveMode mode = RenderSceneGIAdaptiveMode::Disabled;
        uint64 sourceFrame = 0;
        uint32 fullQuads = 0;
        uint32 surfaceRejected = 0;
        uint32 materialRejected = 0;
        uint32 motionRejected = 0;
        uint32 historyRejected = 0;
        uint32 plannedQuads = 0;
        uint32 plannedMasked = 0;
        uint32 testedQuads = 0;
        uint32 contactRejected = 0;
        uint32 varianceRejected = 0;
        uint32 safeQuads = 0;
        uint32 safeMasked = 0;
        uint32 sharedQuads = 0;
        uint32 physicalFallback = 0;
        uint32 failures = 0;

        [[nodiscard]] constexpr bool MatchesFrame(uint64 frameSequence) const noexcept
        {
            return frameSequence && !failures && (mode == RenderSceneGIAdaptiveMode::Observe ||
                   mode == RenderSceneGIAdaptiveMode::Reuse) &&
                   (sourceFrame ? sourceFrame == frameSequence - 1u : !plannedQuads);
        }

        [[nodiscard]] constexpr bool Matches(const RenderSceneGIGatherStats& gather) const noexcept
        {
            const uint64 fullTiles = uint64{gather.width / 8u} * (gather.height / 8u);
            const uint64 classified = uint64{surfaceRejected} + materialRejected + motionRejected + historyRejected;
            const bool reuse = mode == RenderSceneGIAdaptiveMode::Reuse;
            return (mode == RenderSceneGIAdaptiveMode::Observe || reuse) && !failures &&
                   (sourceFrame || !plannedQuads) && 4u * uint64{fullQuads} <= gather.fallbackReceivers &&
                   fullQuads <= 16u * fullTiles && classified + plannedQuads == fullQuads &&
                   plannedMasked <= plannedQuads && testedQuads == plannedQuads &&
                   uint64{contactRejected} + varianceRejected + safeQuads == testedQuads &&
                   safeMasked <= safeQuads && safeMasked <= plannedMasked &&
                   uint64{safeQuads} - safeMasked <= uint64{plannedQuads} - plannedMasked &&
                   sharedQuads == (reuse ? safeQuads : 0u) &&
                   uint64{physicalFallback} + 2u * uint64{sharedQuads} == gather.fallbackReceivers &&
                   physicalFallback >= 2u * uint64{plannedQuads};
        }
    };

    /** Only raw triangle indices and local UVs can be reused. Cache hits are
     * a subset of physical shading hits and never replace a traced segment. */
    struct RenderSceneGISurfaceStats
    {
        RenderSceneGISurfaceMode mode = RenderSceneGISurfaceMode::Disabled;
        uint64 generation = 0;
        uint64 sourceFrame = 0;
        uint32 capacity = 0;
        uint32 stride = 0;
        uint32 eligible = 0;
        uint32 queries = 0;
        uint32 hits = 0;
        uint32 written = 0;
        uint32 contended = 0;
        uint32 reused = 0;
        uint32 refreshed = 0;
        uint32 verified = 0;
        uint32 mismatches = 0;
        uint32 failures = 0;

        [[nodiscard]] constexpr bool Matches() const noexcept
        {
            return mode >= RenderSceneGICacheMode::Source && mode <= RenderSceneGICacheMode::Reuse && generation &&
                   capacity == 65536u && stride == 48u && written <= capacity &&
                   (!sourceFrame || mode == RenderSceneGICacheMode::Verify || mode == RenderSceneGICacheMode::Reuse) &&
                   queries == (sourceFrame ? eligible : 0u) && hits <= queries &&
                   uint64{written} + contended == (mode == RenderSceneGICacheMode::Source ? 0u : eligible) &&
                   uint64{reused} + refreshed == (mode == RenderSceneGICacheMode::Reuse ? hits : 0u) &&
                   verified == (mode == RenderSceneGICacheMode::Verify ? hits : refreshed) && !mismatches && !failures;
        }

        [[nodiscard]] constexpr bool MatchesFrame(uint64 frameSequence) const noexcept
        {
            return Matches() && frameSequence && (!sourceFrame ||
                   (sourceFrame < frameSequence && frameSequence - sourceFrame <= 8u));
        }
    };

    /** A cached radiance tail can terminate a path only after its first
     * physical diffuse hit. Visibility segments still belong to that path. */
    struct RenderSceneGIRadianceStats
    {
        RenderSceneGIRadianceMode mode = RenderSceneGIRadianceMode::Disabled;
        uint64 generation = 0;
        uint64 sourceFrame = 0;
        uint32 capacity = 0;
        uint32 stride = 0;
        uint32 eligible = 0;
        uint32 queries = 0;
        uint32 hits = 0;
        uint32 written = 0;
        uint32 collisions = 0;
        uint32 rejected = 0;
        uint32 overflow = 0;
        uint32 reused = 0;
        uint32 refreshed = 0;
        uint32 verified = 0;
        uint32 highResiduals = 0;
        uint32 tailSegments = 0;
        uint32 keyMisses = 0;
        uint32 underfilled = 0;
        uint32 poisoned = 0;
        uint32 failures = 0;

        [[nodiscard]] constexpr bool Matches() const noexcept
        {
            // Several independent contributions can land in one cell.
            const uint64 outcomes = uint64{reused} + written + collisions + rejected + overflow;
            return mode >= RenderSceneGICacheMode::Source && mode <= RenderSceneGICacheMode::Reuse && generation &&
                   capacity == 131072u && stride == 32u && !failures &&
                   (!sourceFrame || mode == RenderSceneGICacheMode::Verify || mode == RenderSceneGICacheMode::Reuse) &&
                   queries == (sourceFrame ? eligible : 0u) &&
                   uint64{hits} + keyMisses + underfilled + poisoned == queries &&
                   uint64{reused} + refreshed == (mode == RenderSceneGICacheMode::Reuse ? hits : 0u) &&
                   verified == (mode == RenderSceneGICacheMode::Verify ? hits : refreshed) && highResiduals <= verified &&
                   outcomes == (mode == RenderSceneGICacheMode::Source ? 0u : eligible) &&
                   MatchesTailBudget(64u);
        }

        [[nodiscard]] constexpr bool MatchesFrame(uint64 frameSequence) const noexcept
        {
            return Matches() && frameSequence && (!sourceFrame ||
                   (sourceFrame < frameSequence && frameSequence - sourceFrame <= 8u));
        }

        [[nodiscard]] constexpr bool MatchesTailBudget(uint32 segmentLimit) const noexcept
        {
            if (reused > eligible || segmentLimit < 32u || segmentLimit > 64u) return false;
            const uint64 traced = uint64{eligible} - reused;
            return traced <= tailSegments && tailSegments <= traced * (segmentLimit - 1u);
        }

        [[nodiscard]] constexpr bool MatchesPhysicalRays(uint64 directions, uint32 rays, uint32 physicalHits,
                                                         uint32 shadowRays, uint32 shadowVisible,
                                                         uint32 transmissionSegments, uint32 segmentLimit) const noexcept
        {
            // Shadow hits may also be transmission hits. A reused direction
            // cannot have a terminal miss or any physically traced tail.
            return MatchesTailBudget(segmentLimit) && eligible <= directions && directions <= rays &&
                   shadowVisible <= shadowRays && uint64{physicalHits} + shadowVisible <= rays &&
                   uint64{eligible} + shadowRays - shadowVisible <= physicalHits &&
                   uint64{eligible} + transmissionSegments <= physicalHits &&
                   uint64{rays} - physicalHits - shadowVisible + reused <= directions &&
                   directions + shadowRays + tailSegments <= rays;
        }
    };

    /** Verified metadata and counts from the dispatch. Mask counts are
     * AnyHit invocations, including visibility rays, not unique primitives. */
    struct RenderSceneGISamplingStats
    {
        uint32 version = 0;
        uint32 flags = 0;
        uint32 samples = 0;
        uint32 segmentLimit = 0;
        uint32 tracedReceivers = 0;
        uint32 sharedReceivers = 0;
        uint32 maskCandidates = 0;
        uint32 fastMaskCandidates = 0;
        uint32 ignoredMaskCandidates = 0;
        std::optional<RenderSceneGIScreenStats> screen{};
        std::optional<RenderSceneGIGatherStats> gather{};
        std::optional<RenderSceneGISurfaceStats> surfaceCache{};
        std::optional<RenderSceneGIRadianceStats> radianceCache{};
        std::optional<RenderSceneGIAdaptiveStats> adaptive{};

        [[nodiscard]] constexpr uint32 PhysicalFallback() const noexcept
        {
            return adaptive ? adaptive->physicalFallback : (gather ? gather->fallbackReceivers : 0u);
        }

        [[nodiscard]] constexpr uint64 DirectionCount() const noexcept
        {
            return gather ? uint64{gather->probeDirections} + PhysicalFallback()
                          : uint64{tracedReceivers} * samples;
        }

        [[nodiscard]] constexpr bool MatchesPhysicalRays(uint32 rays, uint32 shadowRays) const noexcept
        {
            return gather && gather->MatchesPhysicalRays(rays, shadowRays, segmentLimit, PhysicalFallback());
        }

        [[nodiscard]] constexpr bool Matches(uint32 receivers, uint32 expectedFlags) const noexcept
        {
            using Settings = RenderSceneGISamplingSettings;
            return version == Settings::VersionForFlags(flags) && flags && flags == expectedFlags &&
                   Settings::ValidFlags(flags) && samples == 1u && segmentLimit >= 32u && segmentLimit <= 64u &&
                   uint64{tracedReceivers} + sharedReceivers == receivers &&
                   surfaceCache.has_value() == ((flags & Settings::RVX_SURFACE_CACHE) != 0u) &&
                   (!surfaceCache || surfaceCache->Matches()) &&
                   radianceCache.has_value() == ((flags & Settings::RVX_RADIANCE_CACHE) != 0u) &&
                   (!radianceCache || (radianceCache->Matches() && radianceCache->eligible <= DirectionCount() &&
                                       radianceCache->MatchesTailBudget(segmentLimit))) &&
                   gather.has_value() == ((flags & Settings::RVX_GATHER_PROBES) != 0u) &&
                   adaptive.has_value() == ((flags & Settings::RVX_ADAPTIVE) != 0u) &&
                   (!adaptive || (gather && adaptive->Matches(*gather))) &&
                   (gather ? gather->Matches(receivers, tracedReceivers, sharedReceivers, segmentLimit, PhysicalFallback())
                           : sharedReceivers <= 15u * uint64{tracedReceivers} &&
                             ((flags & Settings::RVX_SHARE_RECEIVERS) || !sharedReceivers)) &&
                   fastMaskCandidates <= maskCandidates && ignoredMaskCandidates <= maskCandidates &&
                   ((flags & Settings::RVX_AUDIT_MASKS) || !maskCandidates) &&
                   ((flags & Settings::RVX_OPACITY_ONLY) || !fastMaskCandidates) &&
                   screen.has_value() == ((flags & Settings::RVX_SCREEN_TRACE) != 0u) &&
                   (!screen || screen->Matches(tracedReceivers, (flags & Settings::RVX_SCREEN_VERIFY) != 0u));
        }
    };

    /** Qualified readback from the explicit whole-scene incident-light program. */
    struct RenderSceneGIStats
    {
        uint64 lightContentKey = 0;
        uint32 directionalCount = 0;
        uint32 pointCount = 0;
        uint32 spotCount = 0;
        uint32 receivers = 0;
        uint32 lightEvaluations = 0;
        uint32 shadowRays = 0;
        uint32 shadowVisible = 0;
        uint32 shadowTruncated = 0;
        uint32 materials = 0;
        uint32 textures = 0;
        uint32 indexBuffers = 0;
        uint32 normalBuffers = 0;
        uint32 tangentBuffers = 0;
        uint32 uvBuffers = 0;
        bool tablesReused = false;
        bool litReflections = false;
        std::optional<RenderSceneGISamplingStats> sampling;
    };

    struct RenderDiffuseGIStats
    {
        uint64 frameSequence = 0;
        uint32 rays = 0;
        uint32 invalidSamples = 0;
        uint32 hits = 0;
        uint32 transmissionSegments = 0;
        bool completed = false;
        uint32 failureMask = 0;
        uint32 firstInvalidPixel = 0;
        uint64 historyFrameSequence = 0;
        bool historySampled = false;
        bool historyCommitted = false;
        uint32 reflectedRays = 0;
        std::optional<RenderPointBounceStats> pointBounce;
        // Present-bound evidence for the opt-in finite point-light transport.
        bool pointLightsEnabled = false;
        uint32 pointLightCount = 0;
        uint32 pointLightRays = 0;
        uint32 pointLightVisible = 0;
        uint32 pointLightTruncated = 0;
        uint64 environmentHistoryFrameSequence = 0;
        bool environmentHistorySampled = false;
        bool environmentHistoryCommitted = false;
        std::optional<RenderSceneGIStats> sceneGI;
    };

    enum class RenderDiffuseGIDiagnosticView : uint8
    {
        Beauty = 0,
        RawDiffuse,
        SpatialDiffuse,
        TemporalDiffuse,
        RasterDiffuse,
        SelectedSpecular,
        Residual
    };

    struct RenderRayTracingSettings
    {
        bool enabled = false;
        bool enableShadows = false;
        bool enableReflections = false;
        bool enableDiffuseGI = false;
        // Environment/emissive split-sum selected-lobe reflection; requires
        // diffuse transport. Punctual-light scenes fail admission at record time.
        bool enableLitReflections = false;
        RenderDiffuseGIDiagnosticView diffuseGIDiagnosticView = RenderDiffuseGIDiagnosticView::Beauty;
        uint32 maxInstances = 262144;
        uint32 maxRaysPerPixel = 1;
        bool budgetEnabled = false;
        uint64 maxRayCount = 0;
        uint64 maxDenoiseTapCount = 0;
        uint64 maxTrackedResourceBytes = 0;
        float32 maxMeasuredGpuMs = 0.0f;
        float32 maxShadowMeasuredGpuMs = 0.0f;
        float32 maxReflectionMeasuredGpuMs = 0.0f;
        uint32 gpuTimingAdjustmentFrameCount = 2;
        std::optional<RenderPointBounceProbe> pointBounceProbe;
        // Experimental first diffuse bounce, up to two admitted point lights.
        // No directional/spot or incident-lit reflection support in this mode.
        bool enablePointLightDiffuseGI = false;
        // Accumulate the environment and punctual first-bounce contributions separately.
        bool enableSplitPointLightGIHistory = false;
        // Opt-in, fixed-width scene lighting at actual secondary hits.
        // Legacy diffuse GI and finite-point controls keep their own ABI.
        bool enableSceneGI = false;
        RenderSceneGISamplingSettings sceneGISampling{};
    };

    struct RenderTemporalSettings
    {
        bool resetHistory = false;
        uint32 jitterIndex = 0;
    };

    enum class RenderInstancingMode : uint8
    {
        Disabled = 0,
        Auto,
    };

    [[nodiscard]] inline const char* GetRenderInstancingModeName(
        RenderInstancingMode mode) noexcept
    {
        switch (mode)
        {
            case RenderInstancingMode::Disabled: return "Disabled";
            case RenderInstancingMode::Auto: return "Auto";
            default: return "Invalid";
        }
    }

    /** @brief Sways the plants. Their meshes say in the second UV set how far each vertex bends. */
    struct RenderWindSettings
    {
        /** Along x and z, of any length but zero. */
        Vec2 direction{1.0f, 0.0f};
        /** From 0, still, to 1, where the tips move 12 centimeters to each side. */
        float32 strength = 0.0f;
    };

    struct RenderFrameSettings
    {
        /** Renderer recipe/profile remains independent of draw submission policy. */
        RenderPipelineRequest pipelineRequest{};
        float32 renderScale = 1.0f;
        uint32 debugView = 0;
        RenderInstancingMode instancingMode = RenderInstancingMode::Auto;
        RenderPostProcessSettings postProcess;
        RenderShadowSettings shadows;
        RenderVolumetricLightingSettings volumetricLighting;
        RenderWindSettings wind;
        RenderGPUCullingSettings gpuCulling;
        RenderRayTracingSettings rayTracing;
        RenderTemporalSettings temporal;
        bool enableLocalIrradiance = false;
        /** Explicit experiment on the Deferred opaque Direct lane only. */
        bool deferredDirectInstancing = false;
        /** Explicit static V2 page admission. Never inferred from a GPU tier or scene name. */
        bool enableVirtualGeometry = false;
        /** Camera-bound diagnostic only. No copies without an active color request. */
        bool captureGeometrySurfaces = false;
    };

    struct RenderFrameCaptureRequest
    {
        uint64 requestId = 0;
        RenderFrameCaptureKind kind = RenderFrameCaptureKind::None;
        uint32 width = 0;
        uint32 height = 0;
        bool includeAlpha = false;
        /** @brief Opt-in screenshot-coordinate probe of ToneMapping's HDR input. */
        bool pixelProbeEnabled = false;
        uint32 pixelProbeX = 0;
        uint32 pixelProbeY = 0;
    };

    struct RenderExtractionDiagnostics
    {
        RenderExtractionCode code = RenderExtractionCode::Complete;
        uint32 skippedPrimitiveCount = 0;
        uint32 skippedLightCount = 0;
        uint32 skippedFeatureProviderCount = 0;
        /** @brief Number of authoritative complete Scene scans for this extraction. */
        uint32 fullScanCount = 0;
        /** @brief Number of retained Scene feed records consumed by this candidate. */
        uint32 changeFeedChangeCount = 0;
        /** @brief Number of distinct actors rebuilt from dirty feed records. */
        uint32 actorRebuildCount = 0;
        /** @brief Number of render proxy components visited by the bridge. */
        uint32 proxyVisitCount = 0;
        /** @brief Number of typed non-proxy Scene components visited. */
        uint32 componentVisitCount = 0;
        /** @brief Number of feature providers visited. */
        uint32 featureProviderVisitCount = 0;
        /** @brief True when the feed cursor required an authoritative resync. */
        bool continuityLost = false;
        /**
         * @brief Update-owner CPU time spent preparing this immutable packet.
         *
         * This is measured inside EcsFrameExtractor after candidate state and
         * packet inputs are complete, immediately before immutable allocation
         * and transport hand-off. Render must not replace it with frame-apply,
         * queue-wait, or submission time.
         */
        uint64 extractionDurationNanoseconds = 0;
        bool complete = false;
    };

    /**
     * @brief Update-owned aggregate of diagnostics from accepted extraction candidates.
     *
     * Unlike RenderExtractionDiagnostics, which describes one candidate frame,
     * this value is retained across accepted publications so mailbox replacement
     * cannot discard extraction evidence before update-side observers read it.
     */
    struct AcceptedExtractionDiagnosticsSnapshot
    {
        uint64 acceptedPublicationCount = 0;
        uint64 lastAcceptedSourceFrameSequence = 0;
        uint64 lastAcceptedSceneRevision = 0;
        uint64 cumulativeFullScanCount = 0;
        uint64 cumulativeChangeFeedChangeCount = 0;
        uint64 cumulativeActorRebuildCount = 0;
        uint64 cumulativeProxyVisitCount = 0;
        uint64 cumulativeComponentVisitCount = 0;
        uint64 cumulativeFeatureProviderVisitCount = 0;
        uint64 continuityLossCount = 0;
    };

    static_assert(static_cast<uint8>(RenderLightType::Directional) == 0);
    static_assert(static_cast<uint8>(RenderLightType::Point) == 1);
    static_assert(static_cast<uint8>(RenderLightType::Spot) == 2);
    static_assert(static_cast<uint8>(RenderLightIntensityUnit::Unspecified) == 0);
    static_assert(static_cast<uint8>(RenderLightIntensityUnit::Lux) == 1);
    static_assert(static_cast<uint8>(RenderLightIntensityUnit::Candela) == 2);
    static_assert(static_cast<uint8>(RenderLightIntensityUnit::Lumen) == 3);
    static_assert(static_cast<uint8>(RenderFrameCaptureKind::None) == 0);
    static_assert(static_cast<uint8>(RenderFrameCaptureKind::Color) == 1);
    static_assert(static_cast<uint8>(RenderFrameCaptureKind::Depth) == 2);
    static_assert(static_cast<uint8>(RenderFrameCaptureKind::ObjectId) == 3);
    static_assert(static_cast<uint8>(RenderExtractionCode::Complete) == 0);
    static_assert(static_cast<uint8>(RenderExtractionCode::MissingProvider) == 1);
    static_assert(static_cast<uint8>(RenderExtractionCode::InvalidResourceReference) == 2);
    static_assert(static_cast<uint8>(RenderExtractionCode::InvalidNumericValue) == 3);
    static_assert(static_cast<uint8>(RenderExtractionCode::CountMismatch) == 4);
} // namespace RVX
