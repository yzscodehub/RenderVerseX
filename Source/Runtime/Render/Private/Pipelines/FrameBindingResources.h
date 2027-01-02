#pragma once

#include "Render/Pipelines/RasterBindingTypes.h"
#include "Resources/RecordingUploadCache.h"

#include <string>
#include <vector>

namespace RVX
{
    class ClusteredLighting;
    class RenderGraphPassContext;
    class RenderRetirementQueue;
    struct GPUCompletionToken;
    struct ViewData;

    /** Owns set-0 resources for a renderer and retires replaced descriptors by completion token. */
    class FrameBindingResources final
    {
    public:
        void SetReverseZ(bool enabled) noexcept { m_reverseZ = enabled; }
        RecordingUploadCache& RecordingUploads() noexcept { return m_recordingUploads; }
        /**
         * @brief Strong owners for every source referenced by one frame descriptor set.
         *
         * RHIDescriptorBinding intentionally contains raw backend handles. This
         * snapshot keeps those handles live from descriptor creation through the
         * exact completion token used to retire a replaced frame set.
         */
        struct FrameDescriptorBindingOwners final : RefCounted
        {
            RHIBufferRef viewConstantBuffer;
            RHITextureViewRef directionalShadowView;
            RHISamplerRef directionalShadowSampler;
            RHIBufferRef lightConstantsBuffer;
            RHIBufferRef pointLightsBuffer;
            RHIBufferRef spotLightsBuffer;
            RHITextureViewRef rayTracedShadowMaskView;
            RHITextureViewRef localShadowAtlasView;
            RHIBufferRef clusterConstantsBuffer;
            RHIBufferRef clusterBuffer;
            RHIBufferRef clusterLightIndexBuffer;
            RHITextureViewRef environmentIBLIrradianceView;
            RHITextureViewRef environmentIBLPrefilteredView;
            RHITextureViewRef environmentIBLBRDFLUTView;
            RHISamplerRef environmentIBLSampler;
            RHIBufferRef exposureStateBuffer;
            RHITextureViewRef ambientOcclusionView;
            RHITextureViewRef opaqueSceneColorPyramidView;
            RHITextureViewRef transmissionDepthPyramidView;
            RHITextureViewRef froxelVolumetricLightingView;
            uint64 ambientOcclusionFieldHash = 0;

            [[nodiscard]] bool IsComplete() const noexcept
            {
                return viewConstantBuffer && directionalShadowView &&
                       directionalShadowSampler && lightConstantsBuffer &&
                       pointLightsBuffer && spotLightsBuffer &&
                       rayTracedShadowMaskView && localShadowAtlasView &&
                       clusterBuffer && clusterLightIndexBuffer &&
                       environmentIBLIrradianceView &&
                       environmentIBLPrefilteredView &&
                       environmentIBLBRDFLUTView && environmentIBLSampler &&
                       exposureStateBuffer && ambientOcclusionView &&
                       opaqueSceneColorPyramidView &&
                       transmissionDepthPyramidView &&
                       froxelVolumetricLightingView &&
                       ambientOcclusionFieldHash != 0;
            }
        };

        bool Initialize(IRHIDevice& device, const RHIDescriptorSetLayoutRef& frameSetLayout,
                        bool reverseZ);
        void Reset();
        void BeginFrame();
        void RetireReplacedOwners(const GPUCompletionToken& completion,
                                  RenderRetirementQueue& retirement);

        static uint64 AlignConstantBufferSize(uint64 size) noexcept;
        static ViewConstants BuildViewConstantsSnapshot(const ViewData& view,
                                                        RHIBackendType backend, bool reverseZ);

        void ResetFrameResourceBindings();
        DirectionalShadowFrameBindingResult UpdateDirectionalShadowFrameResources(
            const DirectionalShadowFrameResources& resources);
        RayTracedShadowFrameBindingResult UpdateRayTracedShadowFrameResources(
            const RayTracedShadowFrameResources& resources);
        EnvironmentIBLFrameBindingResult UpdateEnvironmentIBLFrameResources(
            const EnvironmentIBLFrameResources& resources);
        FrameLightBindingResult UpdateFrameLightResources(const FrameLightResources& resources);
        bool UpdateFrameExposureStateBuffer(RHIBuffer* exposureStateBuffer);
        void UpdateViewConstants(const ViewData& view);
        bool CreateLightingBindingSnapshot(
            const ViewData& view,
            const LightingBindingSnapshotRequest& request,
            LightingBindingSnapshot& outSnapshot, std::string& error,
            const RenderGraphPassContext* recording = nullptr);
        bool FreezeFrameLightResources(
            const FrameLightResources& source,
            FrozenFrameLightResources& outFrozenResources, std::string& error,
            const ClusteredLighting* uploadedClusters = nullptr);
        std::vector<RHIDescriptorBinding> BuildFrameDescriptorBindings(
            const FrameDescriptorBindingOwners& owners) const;

        [[nodiscard]] const RHIDescriptorSetRef& GetFrameDescriptorSet() const noexcept
        {
            return m_frameDescriptorSet;
        }

        [[nodiscard]] const Ref<FrameDescriptorBindingOwners>& GetFrameDescriptorBindingOwners() const noexcept
        {
            return m_frameDescriptorBindingOwners;
        }

        [[nodiscard]] const RHITextureViewRef& GetFallbackDirectionalShadowView() const noexcept
        {
            return m_fallbackDirectionalShadowView;
        }

        [[nodiscard]] const RHITextureViewRef& GetFallbackRayTracedShadowMaskView() const noexcept
        {
            return m_fallbackRayTracedShadowMaskView;
        }

        [[nodiscard]] const RHISamplerRef& GetDirectionalShadowSampler() const noexcept
        {
            return m_directionalShadowSampler;
        }

        [[nodiscard]] const RHITextureRef& GetFallbackEnvironmentIBLCubemapTexture() const noexcept
        {
            return m_fallbackEnvironmentIBLCubemapTexture;
        }

        [[nodiscard]] const RHITextureViewRef& GetFallbackEnvironmentIBLCubemapView() const noexcept
        {
            return m_fallbackEnvironmentIBLCubemapView;
        }

        [[nodiscard]] const RHITextureViewRef& GetFallbackEnvironmentIBLBRDFLUTView() const noexcept
        {
            return m_fallbackEnvironmentIBLBRDFLUTView;
        }

        [[nodiscard]] const RHISamplerRef& GetEnvironmentIBLSampler() const noexcept
        {
            return m_environmentIBLSampler;
        }

        [[nodiscard]] const RHIBufferRef& GetFallbackLightConstantsBuffer() const noexcept
        {
            return m_fallbackLightConstantsBuffer;
        }

        [[nodiscard]] const RHIBufferRef& GetFallbackPointLightsBuffer() const noexcept
        {
            return m_fallbackPointLightsBuffer;
        }

        [[nodiscard]] const RHIBufferRef& GetFallbackSpotLightsBuffer() const noexcept
        {
            return m_fallbackSpotLightsBuffer;
        }

        [[nodiscard]] const RHIBufferRef& GetFallbackClusterConstantsBuffer() const noexcept
        {
            return m_fallbackClusterConstantsBuffer;
        }

        [[nodiscard]] const RHIBufferRef& GetFallbackClusterBuffer() const noexcept
        {
            return m_fallbackClusterBuffer;
        }

        [[nodiscard]] const RHIBufferRef& GetFallbackClusterLightIndexBuffer() const noexcept
        {
            return m_fallbackClusterLightIndexBuffer;
        }

        [[nodiscard]] const RHIBufferRef& GetFallbackExposureStateBuffer() const noexcept
        {
            return m_fallbackExposureStateBuffer;
        }

        [[nodiscard]] const RHITextureViewRef& GetFallbackAmbientOcclusionView() const noexcept
        {
            return m_fallbackAmbientOcclusionView;
        }

        [[nodiscard]] const RHITextureViewRef& GetFallbackFroxelVolumetricLightingView() const noexcept
        {
            return m_fallbackFroxelVolumetricLightingView;
        }

        [[nodiscard]] const RHITextureViewRef& GetCurrentEnvironmentIBLIrradianceView() const noexcept
        {
            return m_currentEnvironmentIBLIrradianceView;
        }

        [[nodiscard]] const RHITextureViewRef& GetCurrentEnvironmentIBLPrefilteredView() const noexcept
        {
            return m_currentEnvironmentIBLPrefilteredView;
        }

        [[nodiscard]] const RHITextureViewRef& GetCurrentEnvironmentIBLBRDFLUTView() const noexcept
        {
            return m_currentEnvironmentIBLBRDFLUTView;
        }

        [[nodiscard]] const RHIBufferRef& GetCurrentExposureStateBuffer() const noexcept
        {
            return m_currentExposureStateBuffer;
        }

        [[nodiscard]] const DirectionalShadowFrameBindingResult& GetLastDirectionalShadowFrameBindingResult() const noexcept
        {
            return m_lastDirectionalShadowFrameBindingResult;
        }

        [[nodiscard]] const RayTracedShadowFrameBindingResult& GetLastRayTracedShadowFrameBindingResult() const noexcept
        {
            return m_lastRayTracedShadowFrameBindingResult;
        }

        [[nodiscard]] const EnvironmentIBLFrameBindingResult& GetLastEnvironmentIBLFrameBindingResult() const noexcept
        {
            return m_lastEnvironmentIBLFrameBindingResult;
        }

        [[nodiscard]] const FrameLightBindingResult& GetLastFrameLightBindingResult() const noexcept
        {
            return m_lastFrameLightBindingResult;
        }

    private:
        bool CreateViewConstantBuffer();
        bool EnsureFrameShadowFallbackResources();
        bool EnsureFrameRayTracedShadowFallbackResources();
        bool EnsureFrameEnvironmentIBLFallbackResources();
        bool EnsureFrameLightFallbackResources();
        bool EnsureFrameClusteredLightFallbackResources();
        bool EnsureFrameExposureFallbackBuffer();
        bool EnsureFrameAmbientOcclusionFallbackResources();
        bool EnsureFrameFroxelVolumetricLightingFallbackResources();
        [[nodiscard]] RHIBufferRef AllocateViewConstantBuffer() const;
        bool UpdateDefaultFrameDescriptorSet();
        RHIDescriptorSetRef CreateFrameDescriptorSet();
        Ref<FrameDescriptorBindingOwners>
        CreateFrameDescriptorBindingOwners() const;

        RecordingUploadCache m_recordingUploads;
        IRHIDevice* m_device = nullptr;
        RHIDescriptorSetLayoutRef m_frameSetLayout;
        bool m_reverseZ = false;

        RHIBufferRef m_viewConstantBuffer;
        RHIDescriptorSetRef m_frameDescriptorSet;
        Ref<FrameDescriptorBindingOwners> m_frameDescriptorBindingOwners;
        std::vector<Ref<RefCounted>> m_pendingOwnerRetirements;
        RHITextureRef m_fallbackDirectionalShadowTexture;
        RHITextureViewRef m_fallbackDirectionalShadowView;
        RHITextureRef m_fallbackRayTracedShadowMaskTexture;
        RHITextureViewRef m_fallbackRayTracedShadowMaskView;
        RHISamplerRef m_directionalShadowSampler;
        RHITextureRef m_fallbackEnvironmentIBLCubemapTexture;
        RHITextureViewRef m_fallbackEnvironmentIBLCubemapView;
        RHITextureRef m_fallbackEnvironmentIBLBRDFLUTTexture;
        RHITextureViewRef m_fallbackEnvironmentIBLBRDFLUTView;
        RHISamplerRef m_environmentIBLSampler;
        RHIBufferRef m_fallbackLightConstantsBuffer;
        RHIBufferRef m_fallbackPointLightsBuffer;
        RHIBufferRef m_fallbackSpotLightsBuffer;
        RHIBufferRef m_fallbackClusterConstantsBuffer;
        RHIBufferRef m_fallbackClusterBuffer;
        RHIBufferRef m_fallbackClusterLightIndexBuffer;
        RHIBufferRef m_fallbackExposureStateBuffer;
        RHITextureRef m_fallbackAmbientOcclusionTexture;
        RHITextureViewRef m_fallbackAmbientOcclusionView;
        RHITextureRef m_fallbackFroxelVolumetricLightingTexture;
        RHITextureViewRef m_fallbackFroxelVolumetricLightingView;
        RHITextureViewRef m_currentDirectionalShadowView;
        RHITextureViewRef m_currentRayTracedShadowMaskView;
        RHISamplerRef m_currentDirectionalShadowSampler;
        RHITextureViewRef m_currentEnvironmentIBLIrradianceView;
        RHITextureViewRef m_currentEnvironmentIBLPrefilteredView;
        RHITextureViewRef m_currentEnvironmentIBLBRDFLUTView;
        RHIBufferRef m_currentLightConstantsBuffer;
        RHIBufferRef m_currentPointLightsBuffer;
        RHIBufferRef m_currentSpotLightsBuffer;
        RHIBufferRef m_currentClusterConstantsBuffer;
        RHIBufferRef m_currentClusterBuffer;
        RHIBufferRef m_currentClusterLightIndexBuffer;
        RHIBufferRef m_currentExposureStateBuffer;
        bool m_frameResourceBindingsDirty = false;
        DirectionalShadowFrameBindingResult m_lastDirectionalShadowFrameBindingResult;
        RayTracedShadowFrameBindingResult m_lastRayTracedShadowFrameBindingResult;
        EnvironmentIBLFrameBindingResult m_lastEnvironmentIBLFrameBindingResult;
        FrameLightBindingResult m_lastFrameLightBindingResult;

    };
} // namespace RVX
