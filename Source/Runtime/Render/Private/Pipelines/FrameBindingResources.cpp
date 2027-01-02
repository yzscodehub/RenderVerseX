#include "Graph/RenderSetupRecorder.h"
#include "Pipelines/FrameBindingResources.h"

#include "Core/Assert.h"
#include "Core/Log.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Lighting/ClusteredLighting.h"
#include "Render/Lighting/LightManager.h"
#include "Render/Pipelines/MaterialPipelineLayout.h"
#include "Render/Renderer/RenderClipConvention.h"
#include "Render/Renderer/ViewData.h"
#include "Resources/RenderOwnerSnapshotRetirement.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace RVX
{
namespace
{
    constexpr uint64 RVX_NEUTRAL_AMBIENT_OCCLUSION_FIELD_HASH =
        0x4E45555452414F31ull; // "NEUTRAO1"
    constexpr uint64 RVX_CONSTANT_BUFFER_ALIGNMENT = 256;
    bool PrepareVulkanSampledTexture(IRHIDevice* device, RHITexture* texture)
    {
        if (!device || !texture ||
            device->GetBackendType() != RHIBackendType::Vulkan)
        {
            return device != nullptr && texture != nullptr;
        }

        RHICommandContextRef context =
            device->CreateCommandContext(RHICommandQueueType::Graphics);
        if (!context)
        {
            return !device->GetCapabilities().supportsExplicitResourceBarriers;
        }
        context->Begin();
        context->TextureBarrier(texture,
                                RHIResourceState::Undefined,
                                RHIResourceState::ShaderResource);
        context->End();
        device->SubmitCommandContext(context.Get());
        device->WaitIdle();
        return device->QueryRuntimeStatus() == RHIDeviceRuntimeStatus::Ready;
    }

    Vec3 NormalizeOr(const Vec3& value, const Vec3& fallback)
    {
        const float lengthSq = glm::dot(value, value);
        if (std::isfinite(lengthSq) && lengthSq > 1.0e-8f)
        {
            return glm::normalize(value);
        }

        const float fallbackLengthSq = glm::dot(fallback, fallback);
        return fallbackLengthSq > 1.0e-8f ? glm::normalize(fallback) : Vec3(0.0f, -1.0f, 0.0f);
    }

    float ClampFiniteNonNegative(float value, float fallback)
    {
        if (!std::isfinite(value))
        {
            return fallback;
        }
        return std::max(0.0f, value);
    }

    Vec3 SanitizeLightColor(const Vec3& value)
    {
        if (!std::isfinite(value.x) || !std::isfinite(value.y) || !std::isfinite(value.z))
        {
            return Vec3(1.0f, 1.0f, 1.0f);
        }

        return Vec3(
            std::max(0.0f, value.x),
            std::max(0.0f, value.y),
            std::max(0.0f, value.z));
    }
}

uint64 FrameBindingResources::AlignConstantBufferSize(uint64 size) noexcept
{
    return (size + RVX_CONSTANT_BUFFER_ALIGNMENT - 1) & ~(RVX_CONSTANT_BUFFER_ALIGNMENT - 1);
}

ViewConstants FrameBindingResources::BuildViewConstantsSnapshot(const ViewData& view,
                                          RHIBackendType backend,
                                          bool reverseZ)
{
    ViewConstants constants{};
    // Raster/velocity shaders consume the current jittered transform.
    // A non-temporal caller has no valid jitter contract, so it retains
    // the canonical matrix rather than sampling ViewData's default value.
    // Culling, clusters, and shadow matrices stay explicitly unjittered.
    const Mat4& rasterViewProjection =
        IsValidRenderTemporalJitter(view.currentTemporalJitter)
            ? view.jitteredViewProjectionMatrix
            : view.viewProjectionMatrix;
    constants.viewProjection = ApplyBackendClipConvention(
        rasterViewProjection, backend);
    constants.opaqueSceneColorUVTransform.z = RasterClipYSign(backend);
    constants.cameraPosition = view.cameraPosition;
    constants.time = view.time;
    constants.currentVegetationWind = view.currentVegetationWind;
    constants.currentVegetationWind.w += static_cast<float>(view.natureAttributeFlags);
    constants.previousVegetationWind = view.previousVegetationWind;
    constants.previousVegetationViewProjection = ApplyBackendClipConvention(
        view.previousJitteredViewProjectionMatrix, backend);
    constants.froxelDepthRange = Vec4(std::max(view.nearPlane, 0.001f),
                                     view.froxelFarDepthMeters, 0.0f, 0.0f);
    constants.lightDirection = NormalizeOr(view.directionalLightDirection, Vec3(0.5f, -0.8f, 0.3f));
    const Vec3 cameraForward = NormalizeOr(view.cameraForward, Vec3(0.0f, 0.0f, -1.0f));
    constants.directionalLightIntensity = ClampFiniteNonNegative(view.directionalLightIntensity, 4.0f);
    constants.directionalLightColor = SanitizeLightColor(view.directionalLightColor);
    constants.reverseZ = reverseZ ? 1.0f : 0.0f;
    const bool iblAmbientEnabled = view.iblAmbientEnabled != 0;
    constants.iblDiffuseAmbient = Vec4(view.iblDiffuseColor,
                                       iblAmbientEnabled ? view.iblDiffuseIntensity : 0.0f);
    constants.iblSpecularAmbient = Vec4(view.iblSpecularColor,
                                        iblAmbientEnabled ? view.iblSpecularIntensity : 0.0f);
    constants.iblTextureParams = Vec4(
        view.textureIBLEnabled != 0 ? 1.0f : 0.0f,
        static_cast<float>(std::max(1u, view.textureIBLPrefilteredMipLevels)),
        ClampFiniteNonNegative(view.textureIBLIntensity, 1.0f),
        ClampFiniteNonNegative(view.ambientFloorIntensity, 0.08f));

    uint32 shadowCascadeCount = view.directionalShadowEnabled != 0
        ? view.directionalShadowCascadeCount : 0;
    if (view.directionalShadowEnabled != 0 && shadowCascadeCount == 0)
    {
        shadowCascadeCount = 1;
    }
    shadowCascadeCount = std::min(shadowCascadeCount, RVX_MAX_DIRECTIONAL_SHADOW_CASCADES);
    constants.cameraForwardAndShadowCascadeCount =
        Vec4(cameraForward, static_cast<float>(shadowCascadeCount));
    for (uint32 i = 0; i < RVX_MAX_DIRECTIONAL_SHADOW_CASCADES; ++i)
    {
        const Mat4& sourceMatrix = view.directionalShadowCascadeCount > 0
            ? view.directionalShadowViewProjections[i]
            : (i == 0 ? view.directionalShadowViewProjection : Mat4Identity());
        // Shadow rendering applies the backend clip convention through the
        // cascade viewProjection used by the shadow pass. DefaultLit then
        // maps this engine-space matrix to top-left texture UVs explicitly;
        // applying the Vulkan Y flip here as well would mirror the sampled
        // shadow-map row a second time.
        constants.directionalShadowViewProjections[i] = sourceMatrix;
    }
    constants.directionalShadowCascadeSplits = Vec4(
        ClampFiniteNonNegative(view.directionalShadowCascadeSplits.x, 0.0f),
        ClampFiniteNonNegative(view.directionalShadowCascadeSplits.y, 0.0f),
        ClampFiniteNonNegative(view.directionalShadowCascadeSplits.z, 0.0f),
        ClampFiniteNonNegative(view.directionalShadowCascadeSplits.w, 0.0f));
    constants.directionalShadowCascadeFadeDistances = Vec4(
        ClampFiniteNonNegative(view.directionalShadowCascadeFadeDistances.x, 0.0f),
        ClampFiniteNonNegative(view.directionalShadowCascadeFadeDistances.y, 0.0f),
        ClampFiniteNonNegative(view.directionalShadowCascadeFadeDistances.z, 0.0f),
        ClampFiniteNonNegative(view.directionalShadowCascadeFadeDistances.w, 0.0f));
    const bool directionalShadowEnabled = view.directionalShadowEnabled != 0 &&
                                          shadowCascadeCount > 0 && !reverseZ;
    const float shadowInvMapSize = ClampFiniteNonNegative(view.directionalShadowInvMapSize, 0.0f);
    const float shadowFilterRadiusTexels =
        ClampFiniteNonNegative(view.directionalShadowFilterRadiusTexels, 1.0f);
    const float unclampedShadowFilterStep = shadowInvMapSize * shadowFilterRadiusTexels;
    const float shadowFilterStep = std::isfinite(unclampedShadowFilterStep)
        ? std::max(0.0f, unclampedShadowFilterStep) : shadowInvMapSize;
    constants.directionalShadowParams = Vec4(
        directionalShadowEnabled ? 1.0f : 0.0f,
        ClampFiniteNonNegative(view.directionalShadowDepthBias, 0.005f),
        std::min(ClampFiniteNonNegative(view.directionalShadowStrength, 1.0f), 1.0f),
        shadowFilterStep);
    constants.directionalShadowReceiverParams = Vec4(
        ClampFiniteNonNegative(view.directionalShadowNormalBias, 0.02f),
        directionalShadowEnabled && shadowInvMapSize > 0.0f
            ? std::min(ClampFiniteNonNegative(view.directionalShadowLightAngularRadius, 0.0f), 0.1f)
            : 0.0f,
        view.specularAntialiasing ? 1.0f : 0.0f,
        0.0f);
    if (constants.directionalShadowReceiverParams.y > 0.0f)
    {
        constants.directionalShadowReceiverParams.w = shadowInvMapSize;
    }
    const float rayTracedShadowMode =
        view.rayTracedShadowMode == RayTracedShadowMode::ReplaceRaster ? 1.0f : 0.0f;
    constants.rayTracedShadowParams = Vec4(
        view.rayTracedShadowEnabled != 0 ? 1.0f : 0.0f,
        std::min(ClampFiniteNonNegative(view.rayTracedShadowFilterRadiusPixels, 1.0f), 3.0f),
        rayTracedShadowMode, 0.0f);
    return constants;
}

bool FrameBindingResources::Initialize(
    IRHIDevice& device, const RHIDescriptorSetLayoutRef& frameSetLayout,
    bool reverseZ)
{
    m_device = &device;
    m_frameSetLayout = frameSetLayout;
    m_reverseZ = reverseZ;
    return CreateViewConstantBuffer();
}

void FrameBindingResources::Reset()
{
    m_recordingUploads.Reset();
    m_frameDescriptorSet.Reset();
    m_frameDescriptorBindingOwners.Reset();
    m_pendingOwnerRetirements.clear();
    m_viewConstantBuffer.Reset();
    m_fallbackDirectionalShadowView.Reset();
    m_fallbackDirectionalShadowTexture.Reset();
    m_fallbackRayTracedShadowMaskView.Reset();
    m_fallbackRayTracedShadowMaskTexture.Reset();
    m_directionalShadowSampler.Reset();
    m_fallbackEnvironmentIBLCubemapView.Reset();
    m_fallbackEnvironmentIBLCubemapTexture.Reset();
    m_fallbackEnvironmentIBLBRDFLUTView.Reset();
    m_fallbackEnvironmentIBLBRDFLUTTexture.Reset();
    m_environmentIBLSampler.Reset();
    m_fallbackLightConstantsBuffer.Reset();
    m_fallbackPointLightsBuffer.Reset();
    m_fallbackSpotLightsBuffer.Reset();
    m_fallbackClusterConstantsBuffer.Reset();
    m_fallbackClusterBuffer.Reset();
    m_fallbackClusterLightIndexBuffer.Reset();
    m_fallbackExposureStateBuffer.Reset();
    m_fallbackAmbientOcclusionView.Reset();
    m_fallbackAmbientOcclusionTexture.Reset();
    m_fallbackFroxelVolumetricLightingView.Reset();
    m_fallbackFroxelVolumetricLightingTexture.Reset();
    m_currentDirectionalShadowView = nullptr;
    m_currentRayTracedShadowMaskView = nullptr;
    m_currentDirectionalShadowSampler = nullptr;
    m_currentEnvironmentIBLIrradianceView = nullptr;
    m_currentEnvironmentIBLPrefilteredView = nullptr;
    m_currentEnvironmentIBLBRDFLUTView = nullptr;
    m_currentLightConstantsBuffer = nullptr;
    m_currentPointLightsBuffer = nullptr;
    m_currentSpotLightsBuffer = nullptr;
    m_currentClusterConstantsBuffer = nullptr;
    m_currentClusterBuffer = nullptr;
    m_currentClusterLightIndexBuffer = nullptr;
    m_currentExposureStateBuffer = nullptr;
    m_frameResourceBindingsDirty = false;
    m_lastFrameLightBindingResult = {};
    m_lastRayTracedShadowFrameBindingResult = {};
    m_lastEnvironmentIBLFrameBindingResult = {};
    m_frameSetLayout.Reset();
    m_device = nullptr;
    m_reverseZ = false;
}

void FrameBindingResources::BeginFrame()
{
    m_recordingUploads.Poll();
    if (m_frameResourceBindingsDirty && m_frameDescriptorSet)
    {
        m_frameResourceBindingsDirty = !UpdateDefaultFrameDescriptorSet();
    }
}

void FrameBindingResources::RetireReplacedOwners(
    const GPUCompletionToken& completion, RenderRetirementQueue& retirement)
{
    FlushRenderOwnerRetirements(
        m_pendingOwnerRetirements, completion, retirement);
}

RHIBufferRef FrameBindingResources::AllocateViewConstantBuffer() const
{
    RHIBufferDesc cbDesc;
    cbDesc.size = AlignConstantBufferSize(sizeof(ViewConstants));
    cbDesc.usage = RHIBufferUsage::Constant;
    cbDesc.memoryType = RHIMemoryType::Upload;
    cbDesc.debugName = "ViewConstantBuffer";
    return m_device->CreateBuffer(cbDesc);
}

bool FrameBindingResources::CreateViewConstantBuffer()
{
    m_viewConstantBuffer = AllocateViewConstantBuffer();
    if (!m_viewConstantBuffer)
    {
        RVX_CORE_ERROR("PipelineCache: Failed to create view constant buffer");
        return false;
    }

    m_frameDescriptorSet = CreateFrameDescriptorSet();
    if (!m_frameDescriptorSet)
    {
        RVX_CORE_ERROR("PipelineCache: Failed to create frame descriptor set");
        return false;
    }

    return true;
}

bool FrameBindingResources::EnsureFrameShadowFallbackResources()
{
    if (!m_device)
        return false;

    if (!m_fallbackDirectionalShadowTexture)
    {
        RHITextureDesc textureDesc = RHITextureDesc::Texture2D(1, 1, RHIFormat::R32_FLOAT);
        textureDesc.arraySize = RVX_MAX_DIRECTIONAL_SHADOW_CASCADES;
        textureDesc.debugName = "FallbackDirectionalShadowMap";
        m_fallbackDirectionalShadowTexture = m_device->CreateTexture(textureDesc);
        if (!m_fallbackDirectionalShadowTexture ||
            !PrepareVulkanSampledTexture(
                m_device, m_fallbackDirectionalShadowTexture.Get()))
        {
            return false;
        }
    }

    if (!m_fallbackDirectionalShadowView)
    {
        RHITextureViewDesc viewDesc;
        viewDesc.format = m_fallbackDirectionalShadowTexture->GetFormat();
        viewDesc.dimension = m_fallbackDirectionalShadowTexture->GetDimension();
        viewDesc.subresourceRange = RHISubresourceRange::All();
        viewDesc.type = RHITextureViewType::ShaderResource;
        viewDesc.debugName = "FallbackDirectionalShadowSRV";
        m_fallbackDirectionalShadowView =
            m_device->CreateTextureView(m_fallbackDirectionalShadowTexture.Get(), viewDesc);
        if (!m_fallbackDirectionalShadowView)
        {
            return false;
        }
    }

    if (!m_directionalShadowSampler)
    {
        RHISamplerDesc samplerDesc = RHISamplerDesc::PointClamp();
        samplerDesc.debugName = "DirectionalShadowPointClampSampler";
        m_directionalShadowSampler = m_device->CreateSampler(samplerDesc);
        if (!m_directionalShadowSampler)
        {
            return false;
        }
    }

    return true;
}

bool FrameBindingResources::EnsureFrameRayTracedShadowFallbackResources()
{
    if (!m_device)
        return false;

    if (!m_fallbackRayTracedShadowMaskTexture)
    {
        RHITextureDesc textureDesc = RHITextureDesc::Texture2D(1, 1, RHIFormat::R8_UNORM);
        textureDesc.debugName = "FallbackRayTracedShadowMask";
        m_fallbackRayTracedShadowMaskTexture = m_device->CreateTexture(textureDesc);
        if (!m_fallbackRayTracedShadowMaskTexture ||
            !PrepareVulkanSampledTexture(
                m_device, m_fallbackRayTracedShadowMaskTexture.Get()))
        {
            return false;
        }
    }

    if (!m_fallbackRayTracedShadowMaskView)
    {
        RHITextureViewDesc viewDesc;
        viewDesc.format = m_fallbackRayTracedShadowMaskTexture->GetFormat();
        viewDesc.dimension = m_fallbackRayTracedShadowMaskTexture->GetDimension();
        viewDesc.subresourceRange = RHISubresourceRange::All();
        viewDesc.type = RHITextureViewType::ShaderResource;
        viewDesc.debugName = "FallbackRayTracedShadowMaskSRV";
        m_fallbackRayTracedShadowMaskView =
            m_device->CreateTextureView(m_fallbackRayTracedShadowMaskTexture.Get(), viewDesc);
        if (!m_fallbackRayTracedShadowMaskView)
        {
            return false;
        }
    }

    return true;
}

bool FrameBindingResources::EnsureFrameEnvironmentIBLFallbackResources()
{
    if (!m_device)
    {
        return false;
    }

    if (!m_fallbackEnvironmentIBLCubemapTexture)
    {
        RHITextureDesc textureDesc = RHITextureDesc::Texture2D(
            1, 1, RHIFormat::RGBA8_UNORM);
        textureDesc.dimension = RHITextureDimension::TextureCube;
        textureDesc.arraySize = 1;
        textureDesc.debugName = "FallbackEnvironmentIBLCubemap";
        m_fallbackEnvironmentIBLCubemapTexture =
            m_device->CreateTexture(textureDesc);
        if (!m_fallbackEnvironmentIBLCubemapTexture ||
            !PrepareVulkanSampledTexture(
                m_device, m_fallbackEnvironmentIBLCubemapTexture.Get()))
        {
            return false;
        }
    }

    if (!m_fallbackEnvironmentIBLCubemapView)
    {
        RHITextureViewDesc viewDesc;
        viewDesc.format = m_fallbackEnvironmentIBLCubemapTexture->GetFormat();
        viewDesc.dimension = RHITextureDimension::TextureCube;
        viewDesc.subresourceRange = RHISubresourceRange::All();
        viewDesc.type = RHITextureViewType::ShaderResource;
        viewDesc.debugName = "FallbackEnvironmentIBLCubemapSRV";
        m_fallbackEnvironmentIBLCubemapView = m_device->CreateTextureView(
            m_fallbackEnvironmentIBLCubemapTexture.Get(), viewDesc);
        if (!m_fallbackEnvironmentIBLCubemapView)
        {
            return false;
        }
    }

    if (!m_fallbackEnvironmentIBLBRDFLUTTexture)
    {
        RHITextureDesc textureDesc = RHITextureDesc::Texture2D(
            1, 1, RHIFormat::RGBA8_UNORM);
        textureDesc.debugName = "FallbackEnvironmentIBLBRDFLUT";
        m_fallbackEnvironmentIBLBRDFLUTTexture =
            m_device->CreateTexture(textureDesc);
        if (!m_fallbackEnvironmentIBLBRDFLUTTexture ||
            !PrepareVulkanSampledTexture(
                m_device, m_fallbackEnvironmentIBLBRDFLUTTexture.Get()))
        {
            return false;
        }
    }

    if (!m_fallbackEnvironmentIBLBRDFLUTView)
    {
        RHITextureViewDesc viewDesc;
        viewDesc.format = m_fallbackEnvironmentIBLBRDFLUTTexture->GetFormat();
        viewDesc.dimension = RHITextureDimension::Texture2D;
        viewDesc.subresourceRange = RHISubresourceRange::All();
        viewDesc.type = RHITextureViewType::ShaderResource;
        viewDesc.debugName = "FallbackEnvironmentIBLBRDFLUTSRV";
        m_fallbackEnvironmentIBLBRDFLUTView = m_device->CreateTextureView(
            m_fallbackEnvironmentIBLBRDFLUTTexture.Get(), viewDesc);
        if (!m_fallbackEnvironmentIBLBRDFLUTView)
        {
            return false;
        }
    }

    if (!m_environmentIBLSampler)
    {
        RHISamplerDesc samplerDesc = RHISamplerDesc::LinearClamp();
        samplerDesc.debugName = "EnvironmentIBLLinearClampSampler";
        m_environmentIBLSampler = m_device->CreateSampler(samplerDesc);
        if (!m_environmentIBLSampler)
        {
            return false;
        }
    }

    if (!m_currentEnvironmentIBLIrradianceView)
    {
        m_currentEnvironmentIBLIrradianceView =
            m_fallbackEnvironmentIBLCubemapView;
    }
    if (!m_currentEnvironmentIBLPrefilteredView)
    {
        m_currentEnvironmentIBLPrefilteredView =
            m_fallbackEnvironmentIBLCubemapView;
    }
    if (!m_currentEnvironmentIBLBRDFLUTView)
    {
        m_currentEnvironmentIBLBRDFLUTView =
            m_fallbackEnvironmentIBLBRDFLUTView;
    }
    return true;
}

bool FrameBindingResources::EnsureFrameLightFallbackResources()
{
    if (m_fallbackLightConstantsBuffer && m_fallbackPointLightsBuffer && m_fallbackSpotLightsBuffer)
    {
        return true;
    }

    if (!m_device)
    {
        return false;
    }

    RHIBufferDesc lightConstantsDesc;
    lightConstantsDesc.size = AlignConstantBufferSize(sizeof(LightConstants));
    lightConstantsDesc.usage = RHIBufferUsage::Constant;
    lightConstantsDesc.memoryType = RHIMemoryType::Upload;
    lightConstantsDesc.debugName = "FallbackLightConstantsBuffer";

    RHIBufferDesc pointLightsDesc;
    pointLightsDesc.size = sizeof(GPUPointLight);
    pointLightsDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
    pointLightsDesc.memoryType = RHIMemoryType::Upload;
    pointLightsDesc.stride = sizeof(GPUPointLight);
    pointLightsDesc.debugName = "FallbackPointLightsBuffer";

    RHIBufferDesc spotLightsDesc;
    spotLightsDesc.size = sizeof(GPUSpotLight);
    spotLightsDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
    spotLightsDesc.memoryType = RHIMemoryType::Upload;
    spotLightsDesc.stride = sizeof(GPUSpotLight);
    spotLightsDesc.debugName = "FallbackSpotLightsBuffer";

    RHIBufferRef lightConstants = m_device->CreateBuffer(lightConstantsDesc);
    RHIBufferRef pointLights = m_device->CreateBuffer(pointLightsDesc);
    RHIBufferRef spotLights = m_device->CreateBuffer(spotLightsDesc);
    if (!lightConstants || !pointLights || !spotLights)
    {
        m_fallbackLightConstantsBuffer.Reset();
        m_fallbackPointLightsBuffer.Reset();
        m_fallbackSpotLightsBuffer.Reset();
        return false;
    }

    const auto clearBuffer = [](RHIBuffer* buffer, uint64 size)
    {
        void* mapped = buffer ? buffer->Map() : nullptr;
        if (mapped)
        {
            std::memset(mapped, 0, static_cast<size_t>(size));
            buffer->Unmap();
        }
    };

    clearBuffer(lightConstants.Get(), lightConstantsDesc.size);
    clearBuffer(pointLights.Get(), pointLightsDesc.size);
    clearBuffer(spotLights.Get(), spotLightsDesc.size);

    m_fallbackLightConstantsBuffer = std::move(lightConstants);
    m_fallbackPointLightsBuffer = std::move(pointLights);
    m_fallbackSpotLightsBuffer = std::move(spotLights);

    if (!m_currentLightConstantsBuffer)
        m_currentLightConstantsBuffer = m_fallbackLightConstantsBuffer;
    if (!m_currentPointLightsBuffer)
        m_currentPointLightsBuffer = m_fallbackPointLightsBuffer;
    if (!m_currentSpotLightsBuffer)
        m_currentSpotLightsBuffer = m_fallbackSpotLightsBuffer;

    return true;
}

bool FrameBindingResources::EnsureFrameClusteredLightFallbackResources()
{
    if (m_fallbackClusterConstantsBuffer && m_fallbackClusterBuffer && m_fallbackClusterLightIndexBuffer)
    {
        return true;
    }

    if (!m_device)
    {
        return false;
    }

    RHIBufferDesc constantsDesc;
    constantsDesc.size = AlignConstantBufferSize(sizeof(GPUClusterConstants));
    constantsDesc.usage = RHIBufferUsage::Constant;
    constantsDesc.memoryType = RHIMemoryType::Upload;
    constantsDesc.debugName = "FallbackClusterConstantsBuffer";

    RHIBufferDesc clusterDesc;
    clusterDesc.size = sizeof(GPUCluster);
    clusterDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
    clusterDesc.memoryType = RHIMemoryType::Upload;
    clusterDesc.stride = sizeof(GPUCluster);
    clusterDesc.debugName = "FallbackClusterDataBuffer";

    RHIBufferDesc indexDesc;
    indexDesc.size = sizeof(LightIndex);
    indexDesc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
    indexDesc.memoryType = RHIMemoryType::Upload;
    indexDesc.stride = sizeof(LightIndex);
    indexDesc.debugName = "FallbackClusterLightIndexBuffer";

    RHIBufferRef constants = m_device->CreateBuffer(constantsDesc);
    RHIBufferRef clusters = m_device->CreateBuffer(clusterDesc);
    RHIBufferRef indices = m_device->CreateBuffer(indexDesc);
    if (!constants || !clusters || !indices)
    {
        m_fallbackClusterConstantsBuffer.Reset();
        m_fallbackClusterBuffer.Reset();
        m_fallbackClusterLightIndexBuffer.Reset();
        return false;
    }

    const auto clearBuffer = [](RHIBuffer* buffer, uint64 size)
    {
        void* mapped = buffer ? buffer->Map() : nullptr;
        if (mapped)
        {
            std::memset(mapped, 0, static_cast<size_t>(size));
            buffer->Unmap();
        }
    };

    clearBuffer(constants.Get(), constantsDesc.size);
    clearBuffer(clusters.Get(), clusterDesc.size);
    clearBuffer(indices.Get(), indexDesc.size);

    m_fallbackClusterConstantsBuffer = std::move(constants);
    m_fallbackClusterBuffer = std::move(clusters);
    m_fallbackClusterLightIndexBuffer = std::move(indices);

    if (!m_currentClusterConstantsBuffer)
        m_currentClusterConstantsBuffer = m_fallbackClusterConstantsBuffer;
    if (!m_currentClusterBuffer)
        m_currentClusterBuffer = m_fallbackClusterBuffer;
    if (!m_currentClusterLightIndexBuffer)
        m_currentClusterLightIndexBuffer = m_fallbackClusterLightIndexBuffer;

    return true;
}

bool FrameBindingResources::EnsureFrameExposureFallbackBuffer()
{
    if (m_fallbackExposureStateBuffer)
    {
        if (!m_currentExposureStateBuffer)
        {
            m_currentExposureStateBuffer = m_fallbackExposureStateBuffer;
        }
        return true;
    }
    if (!m_device)
    {
        return false;
    }

    // Matches Render/Shaders/Include/Exposure.hlsli. This state is only the
    // safe binding used before ExposureController publishes its bootstrap;
    // its valid bit still gives HDR producers a finite unit pre-exposure.
    struct alignas(16) FallbackExposureState
    {
        float exposureValues[4] = {1.0f, 1.0f, 1.0f, 0.0f};
        uint32 targetAndNonce[4] = {0u, 0u, 0u, 0u};
        uint32 stateMeta[4] = {0u, 0u, 0u, 1u};
    };
    static_assert(sizeof(FallbackExposureState) == 48u);

    RHIBufferDesc desc;
    desc.size = sizeof(FallbackExposureState);
    desc.usage = RHIBufferUsage::Structured | RHIBufferUsage::ShaderResource;
    desc.memoryType = RHIMemoryType::Upload;
    desc.stride = sizeof(FallbackExposureState);
    desc.debugName = "FallbackExposureStateBuffer";
    RHIBufferRef buffer = m_device->CreateBuffer(desc);
    if (!buffer)
    {
        return false;
    }
    void* mapped = buffer->Map();
    if (!mapped)
    {
        return false;
    }
    const FallbackExposureState state{};
    std::memcpy(mapped, &state, sizeof(state));
    buffer->Unmap();
    m_fallbackExposureStateBuffer = std::move(buffer);
    if (!m_currentExposureStateBuffer)
    {
        m_currentExposureStateBuffer = m_fallbackExposureStateBuffer;
    }
    return true;
}

bool FrameBindingResources::EnsureFrameAmbientOcclusionFallbackResources()
{
    if (m_fallbackAmbientOcclusionTexture && m_fallbackAmbientOcclusionView)
    {
        return true;
    }
    if (!m_device)
    {
        return false;
    }

    // All DefaultLit consumers require a sampled R8 visibility field, even
    // when GTAO was not selected.  Use a real white texel rather than an
    // uninitialized allocation so it is the identity for indirect AO.
    RHITextureDesc textureDesc = RHITextureDesc::Texture2D(
        1, 1, RHIFormat::R8_UNORM,
        RHITextureUsage::ShaderResource | RHITextureUsage::RenderTarget |
            RHITextureUsage::CopyDst);
    textureDesc.SetOptimizedClearColor(RHIClearColor{1.0f, 1.0f, 1.0f, 1.0f});
    textureDesc.debugName = "FallbackAmbientOcclusionVisibility";
    RHITextureRef texture = m_device->CreateTexture(textureDesc);
    if (!texture)
    {
        return false;
    }

    RHICommandContextRef uploadContext =
        m_device->CreateCommandContext(RHICommandQueueType::Graphics);
    if (uploadContext)
    {
        // D3D12 (and Metal) require texture-buffer rows to use a 256-byte
        // pitch. Keep the portable RHI upload valid on every backend instead
        // of relying on the one-byte logical extent being tightly packed.
        constexpr uint32 NeutralVisibilityRowPitch = 256;
        std::array<uint8, NeutralVisibilityRowPitch> neutralVisibility{};
        neutralVisibility.front() = 255u;
        RHIStagingBufferDesc stagingDesc;
        stagingDesc.size = neutralVisibility.size();
        stagingDesc.debugName = "FallbackAmbientOcclusionVisibilityUpload";
        RHIStagingBufferRef staging = m_device->CreateStagingBuffer(stagingDesc);
        if (!staging)
        {
            return false;
        }
        void* mapped = staging->Map(0, neutralVisibility.size());
        if (!mapped)
        {
            return false;
        }
        std::memcpy(mapped, neutralVisibility.data(), neutralVisibility.size());
        staging->Unmap();

        uploadContext->Begin();
        // A newly created texture has no preserved contents. Vulkan images
        // begin in UNDEFINED, while DX12 projects Undefined to COMMON, so the
        // discard transition is the portable contract for this first upload.
        uploadContext->TextureBarrier(texture.Get(), RHIResourceState::Undefined,
                                      RHIResourceState::CopyDest);
        RHIBufferTextureCopyDesc copyDesc;
        copyDesc.bufferRowPitch = NeutralVisibilityRowPitch;
        copyDesc.bufferImageHeight = 1;
        copyDesc.textureRegion = {0, 0, 1, 1};
        uploadContext->CopyBufferToTexture(staging->GetBuffer(), texture.Get(),
                                           copyDesc);
        uploadContext->TextureBarrier(texture.Get(), RHIResourceState::CopyDest,
                                      RHIResourceState::ShaderResource);
        uploadContext->End();
        m_device->SubmitCommandContext(uploadContext.Get());
        m_device->WaitIdle();
        if (m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
        {
            return false;
        }
    }
    else if (m_device->GetCapabilities().supportsExplicitResourceBarriers)
    {
        // A rendering-capable explicit backend must be able to initialize the
        // fallback; accepting an uninitialized texture would hide a real error.
        return false;
    }

    RHITextureViewDesc viewDesc;
    viewDesc.format = RHIFormat::R8_UNORM;
    viewDesc.dimension = RHITextureDimension::Texture2D;
    viewDesc.subresourceRange = RHISubresourceRange::All();
    viewDesc.type = RHITextureViewType::ShaderResource;
    viewDesc.debugName = "FallbackAmbientOcclusionVisibilitySRV";
    RHITextureViewRef view = m_device->CreateTextureView(texture.Get(), viewDesc);
    if (!view || view->GetFormat() != RHIFormat::R8_UNORM)
    {
        return false;
    }

    m_fallbackAmbientOcclusionTexture = std::move(texture);
    m_fallbackAmbientOcclusionView = std::move(view);
    return true;
}

bool FrameBindingResources::EnsureFrameFroxelVolumetricLightingFallbackResources()
{
    if (m_fallbackFroxelVolumetricLightingTexture &&
        m_fallbackFroxelVolumetricLightingView)
    {
        return true;
    }
    if (!m_device)
    {
        return false;
    }

    // DefaultLit always exposes the Texture3D binding, including frames that
    // do not execute froxel lighting.  The one-voxel content is the exact
    // multiplicative/additive identity: zero in-scattering and unit
    // transmittance.  Do not rely on a clear value because 3D clear support is
    // not part of the cross-backend fallback contract.
    RHITextureDesc textureDesc = RHITextureDesc::Texture2D(
        1, 1, RHIFormat::RGBA16_FLOAT,
        RHITextureUsage::ShaderResource | RHITextureUsage::CopyDst);
    textureDesc.dimension = RHITextureDimension::Texture3D;
    textureDesc.depth = 1;
    textureDesc.arraySize = 1;
    textureDesc.mipLevels = 1;
    textureDesc.debugName = "FallbackFroxelVolumetricLighting";
    RHITextureRef texture = m_device->CreateTexture(textureDesc);
    if (!texture || texture->GetDimension() != RHITextureDimension::Texture3D ||
        texture->GetFormat() != RHIFormat::RGBA16_FLOAT ||
        texture->GetWidth() != 1 || texture->GetHeight() != 1 ||
        texture->GetDepth() != 1 || texture->GetMipLevels() != 1 ||
        texture->GetArraySize() != 1 ||
        texture->GetSampleCount() != RHISampleCount::Count1)
    {
        return false;
    }

    RHICommandContextRef uploadContext =
        m_device->CreateCommandContext(RHICommandQueueType::Graphics);
    if (!uploadContext)
    {
        return !m_device->GetCapabilities().supportsExplicitResourceBarriers;
    }

    // Every portable upload path accepts the D3D-style 256 byte source row.
    // IEEE-754 half (0,0,0,1) is written explicitly at the first texel.
    constexpr uint32 RowPitch = 256;
    std::array<uint16, RowPitch / sizeof(uint16)> neutralTexel{};
    neutralTexel[3] = 0x3c00u;
    RHIStagingBufferDesc stagingDesc;
    stagingDesc.size = RowPitch;
    stagingDesc.debugName = "FallbackFroxelVolumetricLightingUpload";
    RHIStagingBufferRef staging = m_device->CreateStagingBuffer(stagingDesc);
    if (!staging)
    {
        return false;
    }
    void* mapped = staging->Map(0, RowPitch);
    if (!mapped)
    {
        return false;
    }
    std::memcpy(mapped, neutralTexel.data(), RowPitch);
    staging->Unmap();

    uploadContext->Begin();
    uploadContext->TextureBarrier(texture.Get(), RHIResourceState::Undefined,
                                  RHIResourceState::CopyDest);
    RHIBufferTextureCopyDesc copyDesc;
    copyDesc.bufferRowPitch = RowPitch;
    copyDesc.bufferImageHeight = 1;
    copyDesc.textureRegion = {0, 0, 1, 1};
    copyDesc.textureDepthSlice = 0;
    uploadContext->CopyBufferToTexture(staging->GetBuffer(), texture.Get(),
                                       copyDesc);
    uploadContext->TextureBarrier(texture.Get(), RHIResourceState::CopyDest,
                                  RHIResourceState::ShaderResource);
    uploadContext->End();
    m_device->SubmitCommandContext(uploadContext.Get());
    m_device->WaitIdle();
    if (m_device->QueryRuntimeStatus() != RHIDeviceRuntimeStatus::Ready)
    {
        return false;
    }

    RHITextureViewDesc viewDesc;
    viewDesc.format = RHIFormat::RGBA16_FLOAT;
    viewDesc.dimension = RHITextureDimension::Texture3D;
    viewDesc.subresourceRange = RHISubresourceRange::All();
    viewDesc.type = RHITextureViewType::ShaderResource;
    viewDesc.debugName = "FallbackFroxelVolumetricLightingSRV";
    RHITextureViewRef view = m_device->CreateTextureView(texture.Get(), viewDesc);
    if (!view || view->GetTexture() != texture.Get() ||
        view->GetFormat() != RHIFormat::RGBA16_FLOAT ||
        view->GetSubresourceRange().aspect != RHITextureAspect::Color)
    {
        return false;
    }

    m_fallbackFroxelVolumetricLightingTexture = std::move(texture);
    m_fallbackFroxelVolumetricLightingView = std::move(view);
    return true;
}

bool FrameBindingResources::UpdateDefaultFrameDescriptorSet()
{
    if (!m_viewConstantBuffer || !m_frameSetLayout ||
        !EnsureFrameShadowFallbackResources() || !EnsureFrameRayTracedShadowFallbackResources() ||
        !EnsureFrameEnvironmentIBLFallbackResources() ||
        !EnsureFrameLightFallbackResources() || !EnsureFrameClusteredLightFallbackResources() ||
        !EnsureFrameExposureFallbackBuffer() ||
        !EnsureFrameAmbientOcclusionFallbackResources() ||
        !EnsureFrameFroxelVolumetricLightingFallbackResources())
    {
        return false;
    }

    Ref<FrameDescriptorBindingOwners> replacementOwners =
        CreateFrameDescriptorBindingOwners();
    if (!replacementOwners)
    {
        return false;
    }

    RHIDescriptorSetDesc desc;
    desc.layout = m_frameSetLayout.Get();
    desc.bindings = BuildFrameDescriptorBindings(*replacementOwners);
    desc.debugName = "DefaultFrameDescriptorSet";
    RHIDescriptorSetRef replacement = m_device->CreateDescriptorSet(desc);
    if (!replacement)
    {
        return false;
    }

    QueueRenderOwnerRetirement(
        m_frameDescriptorSet, m_pendingOwnerRetirements);
    QueueRenderOwnerRetirement(
        m_frameDescriptorBindingOwners, m_pendingOwnerRetirements);
    m_frameDescriptorSet = std::move(replacement);
    m_frameDescriptorBindingOwners = std::move(replacementOwners);
    m_frameResourceBindingsDirty = false;
    return true;
}

RHIDescriptorSetRef FrameBindingResources::CreateFrameDescriptorSet()
{
    if (!m_frameSetLayout || !m_viewConstantBuffer ||
        !EnsureFrameShadowFallbackResources() || !EnsureFrameRayTracedShadowFallbackResources() ||
        !EnsureFrameEnvironmentIBLFallbackResources() ||
        !EnsureFrameLightFallbackResources() || !EnsureFrameClusteredLightFallbackResources() ||
        !EnsureFrameExposureFallbackBuffer() ||
        !EnsureFrameAmbientOcclusionFallbackResources() ||
        !EnsureFrameFroxelVolumetricLightingFallbackResources())
        return {};

    m_currentDirectionalShadowView = m_fallbackDirectionalShadowView;
    m_currentRayTracedShadowMaskView = m_fallbackRayTracedShadowMaskView;
    m_currentDirectionalShadowSampler = m_directionalShadowSampler;
    m_currentEnvironmentIBLIrradianceView = m_fallbackEnvironmentIBLCubemapView;
    m_currentEnvironmentIBLPrefilteredView = m_fallbackEnvironmentIBLCubemapView;
    m_currentEnvironmentIBLBRDFLUTView = m_fallbackEnvironmentIBLBRDFLUTView;
    m_currentLightConstantsBuffer = m_fallbackLightConstantsBuffer;
    m_currentPointLightsBuffer = m_fallbackPointLightsBuffer;
    m_currentSpotLightsBuffer = m_fallbackSpotLightsBuffer;
    m_currentClusterConstantsBuffer = m_fallbackClusterConstantsBuffer;
    m_currentClusterBuffer = m_fallbackClusterBuffer;
    m_currentClusterLightIndexBuffer = m_fallbackClusterLightIndexBuffer;
    m_currentExposureStateBuffer = m_fallbackExposureStateBuffer;

    Ref<FrameDescriptorBindingOwners> owners =
        CreateFrameDescriptorBindingOwners();
    if (!owners)
    {
        return {};
    }

    RHIDescriptorSetDesc descSetDesc;
    descSetDesc.layout = m_frameSetLayout.Get();
    descSetDesc.bindings = BuildFrameDescriptorBindings(*owners);
    descSetDesc.debugName = "DefaultFrameDescriptorSet";
    RHIDescriptorSetRef descriptorSet = m_device->CreateDescriptorSet(descSetDesc);
    if (descriptorSet)
    {
        m_frameDescriptorBindingOwners = std::move(owners);
    }
    return descriptorSet;
}

Ref<FrameBindingResources::FrameDescriptorBindingOwners>
FrameBindingResources::CreateFrameDescriptorBindingOwners() const
{
    Ref<FrameDescriptorBindingOwners> owners =
        MakeRef<FrameDescriptorBindingOwners>();
    owners->viewConstantBuffer = m_viewConstantBuffer;
    owners->directionalShadowView = m_currentDirectionalShadowView
        ? m_currentDirectionalShadowView : m_fallbackDirectionalShadowView;
    owners->directionalShadowSampler = m_currentDirectionalShadowSampler
        ? m_currentDirectionalShadowSampler : m_directionalShadowSampler;
    owners->lightConstantsBuffer = m_currentLightConstantsBuffer
        ? m_currentLightConstantsBuffer : m_fallbackLightConstantsBuffer;
    owners->pointLightsBuffer = m_currentPointLightsBuffer
        ? m_currentPointLightsBuffer : m_fallbackPointLightsBuffer;
    owners->spotLightsBuffer = m_currentSpotLightsBuffer
        ? m_currentSpotLightsBuffer : m_fallbackSpotLightsBuffer;
    owners->rayTracedShadowMaskView = m_currentRayTracedShadowMaskView
        ? m_currentRayTracedShadowMaskView : m_fallbackRayTracedShadowMaskView;
    owners->localShadowAtlasView = m_fallbackDirectionalShadowView;
    owners->clusterConstantsBuffer = m_currentClusterConstantsBuffer
        ? m_currentClusterConstantsBuffer : m_fallbackClusterConstantsBuffer;
    owners->clusterBuffer = m_currentClusterBuffer
        ? m_currentClusterBuffer : m_fallbackClusterBuffer;
    owners->clusterLightIndexBuffer = m_currentClusterLightIndexBuffer
        ? m_currentClusterLightIndexBuffer : m_fallbackClusterLightIndexBuffer;
    owners->environmentIBLIrradianceView = m_currentEnvironmentIBLIrradianceView
        ? m_currentEnvironmentIBLIrradianceView : m_fallbackEnvironmentIBLCubemapView;
    owners->environmentIBLPrefilteredView = m_currentEnvironmentIBLPrefilteredView
        ? m_currentEnvironmentIBLPrefilteredView : m_fallbackEnvironmentIBLCubemapView;
    owners->environmentIBLBRDFLUTView = m_currentEnvironmentIBLBRDFLUTView
        ? m_currentEnvironmentIBLBRDFLUTView : m_fallbackEnvironmentIBLBRDFLUTView;
    owners->environmentIBLSampler = m_environmentIBLSampler;
    owners->exposureStateBuffer = m_currentExposureStateBuffer
        ? m_currentExposureStateBuffer : m_fallbackExposureStateBuffer;
    owners->ambientOcclusionView = m_fallbackAmbientOcclusionView;
    owners->opaqueSceneColorPyramidView =
        m_fallbackEnvironmentIBLBRDFLUTView;
    owners->transmissionDepthPyramidView = m_fallbackAmbientOcclusionView;
    owners->froxelVolumetricLightingView =
        m_fallbackFroxelVolumetricLightingView;
    owners->ambientOcclusionFieldHash =
        RVX_NEUTRAL_AMBIENT_OCCLUSION_FIELD_HASH;
    return owners->IsComplete() ? owners : Ref<FrameDescriptorBindingOwners>{};
}

std::vector<RHIDescriptorBinding> FrameBindingResources::BuildFrameDescriptorBindings(
    const FrameDescriptorBindingOwners& owners) const
{
    RVX_ASSERT(owners.IsComplete());

    std::vector<RHIDescriptorBinding> bindings;
    bindings.reserve(20);
    bindings.push_back({0, owners.viewConstantBuffer.Get(), 0,
                        AlignConstantBufferSize(sizeof(ViewConstants)), nullptr, nullptr});
    bindings.push_back({1, nullptr, 0, 0, owners.directionalShadowView.Get(), nullptr});
    bindings.push_back({2, nullptr, 0, 0, nullptr, owners.directionalShadowSampler.Get()});
    bindings.push_back({3, owners.lightConstantsBuffer.Get(), 0,
                        AlignConstantBufferSize(sizeof(LightConstants)), nullptr, nullptr});
    bindings.push_back({4, owners.pointLightsBuffer.Get(), 0, RVX_WHOLE_SIZE, nullptr, nullptr});
    bindings.push_back({5, owners.spotLightsBuffer.Get(), 0, RVX_WHOLE_SIZE, nullptr, nullptr});
    bindings.push_back({6, nullptr, 0, 0, owners.rayTracedShadowMaskView.Get(), nullptr});
    bindings.push_back({7, owners.clusterConstantsBuffer.Get(), 0,
                        AlignConstantBufferSize(sizeof(GPUClusterConstants)), nullptr, nullptr});
    bindings.push_back({8, owners.clusterBuffer.Get(), 0, RVX_WHOLE_SIZE, nullptr, nullptr});
    bindings.push_back({9, owners.clusterLightIndexBuffer.Get(), 0, RVX_WHOLE_SIZE, nullptr, nullptr});
    bindings.push_back({10, nullptr, 0, 0, owners.environmentIBLIrradianceView.Get(), nullptr});
    bindings.push_back({11, nullptr, 0, 0, owners.environmentIBLPrefilteredView.Get(), nullptr});
    bindings.push_back({12, nullptr, 0, 0, owners.environmentIBLBRDFLUTView.Get(), nullptr});
    bindings.push_back({13, nullptr, 0, 0, nullptr, owners.environmentIBLSampler.Get()});
    bindings.push_back({MaterialPipelineLayout::DefaultLitExposureStateBinding, owners.exposureStateBuffer.Get(),
                        0, RVX_WHOLE_SIZE, nullptr, nullptr});
    bindings.push_back({MaterialPipelineLayout::DefaultLitAmbientOcclusionBinding, nullptr, 0, 0,
                        owners.ambientOcclusionView.Get(), nullptr});
    bindings.push_back({MaterialPipelineLayout::DefaultLitOpaqueSceneColorPyramidBinding, nullptr, 0, 0,
                        owners.opaqueSceneColorPyramidView.Get(), nullptr});
    bindings.push_back({MaterialPipelineLayout::DefaultLitLocalShadowAtlasBinding, nullptr, 0, 0,
                        owners.localShadowAtlasView.Get(), nullptr});
    bindings.push_back({MaterialPipelineLayout::DefaultLitFroxelVolumetricLightingBinding, nullptr, 0, 0,
                        owners.froxelVolumetricLightingView.Get(), nullptr});
    bindings.push_back({MaterialPipelineLayout::DefaultLitTransmissionDepthPyramidBinding, nullptr, 0, 0,
                        owners.transmissionDepthPyramidView.Get(), nullptr});
    return bindings;
}

void FrameBindingResources::ResetFrameResourceBindings()
{
    m_currentDirectionalShadowView = m_fallbackDirectionalShadowView;
    m_currentRayTracedShadowMaskView = m_fallbackRayTracedShadowMaskView;
    m_currentDirectionalShadowSampler = m_directionalShadowSampler;
    m_currentEnvironmentIBLIrradianceView =
        m_fallbackEnvironmentIBLCubemapView;
    m_currentEnvironmentIBLPrefilteredView =
        m_fallbackEnvironmentIBLCubemapView;
    m_currentEnvironmentIBLBRDFLUTView =
        m_fallbackEnvironmentIBLBRDFLUTView;
    m_currentLightConstantsBuffer = m_fallbackLightConstantsBuffer;
    m_currentPointLightsBuffer = m_fallbackPointLightsBuffer;
    m_currentSpotLightsBuffer = m_fallbackSpotLightsBuffer;
    m_currentClusterConstantsBuffer = m_fallbackClusterConstantsBuffer;
    m_currentClusterBuffer = m_fallbackClusterBuffer;
    m_currentClusterLightIndexBuffer = m_fallbackClusterLightIndexBuffer;
    m_currentExposureStateBuffer = m_fallbackExposureStateBuffer;
    m_lastDirectionalShadowFrameBindingResult = {};
    m_lastRayTracedShadowFrameBindingResult = {};
    m_lastEnvironmentIBLFrameBindingResult = {};
    m_lastFrameLightBindingResult = {};
    m_frameResourceBindingsDirty = true;
}

DirectionalShadowFrameBindingResult FrameBindingResources::UpdateDirectionalShadowFrameResources(
    const DirectionalShadowFrameResources& resources)
{
    DirectionalShadowFrameBindingResult result;

    if (!m_frameDescriptorSet || !m_viewConstantBuffer ||
        !EnsureFrameShadowFallbackResources() || !EnsureFrameLightFallbackResources() ||
        !EnsureFrameClusteredLightFallbackResources())
    {
        result.fallbackReason = DirectionalShadowFallbackReason::FallbackUnavailable;
        m_lastDirectionalShadowFrameBindingResult = result;
        return result;
    }

    RHITextureViewRef textureView = m_fallbackDirectionalShadowView;
    RHISamplerRef sampler = m_directionalShadowSampler;

    if (!sampler)
    {
        result.fallbackReason = DirectionalShadowFallbackReason::MissingSampler;
    }
    else if (!resources.enabled)
    {
        result.fallbackReason = DirectionalShadowFallbackReason::DisabledNoDirectionalLight;
    }
    else if (m_reverseZ)
    {
        result.fallbackReason = DirectionalShadowFallbackReason::ReverseZUnsupported;
    }
    else if (!resources.shadowMapView)
    {
        result.fallbackReason = DirectionalShadowFallbackReason::MissingShadowSRV;
    }
    else
    {
        textureView.Reset(resources.shadowMapView);
        result.shadowSamplingEnabled = true;
        result.fallbackReason = DirectionalShadowFallbackReason::None;
    }

    m_currentDirectionalShadowView = textureView;
    m_currentDirectionalShadowSampler = sampler;

    if (!UpdateDefaultFrameDescriptorSet())
    {
        result.shadowSamplingEnabled = false;
        result.fallbackReason = DirectionalShadowFallbackReason::FallbackUnavailable;
    }

    m_lastDirectionalShadowFrameBindingResult = result;
    return result;
}

RayTracedShadowFrameBindingResult FrameBindingResources::UpdateRayTracedShadowFrameResources(
    const RayTracedShadowFrameResources& resources)
{
    RayTracedShadowFrameBindingResult result;

    if (!m_frameDescriptorSet || !m_viewConstantBuffer ||
        !EnsureFrameRayTracedShadowFallbackResources() || !EnsureFrameShadowFallbackResources() ||
        !EnsureFrameLightFallbackResources())
    {
        result.fallbackReason = RayTracedShadowFallbackReason::FallbackUnavailable;
        m_lastRayTracedShadowFrameBindingResult = result;
        return result;
    }

    RHITextureViewRef textureView = m_fallbackRayTracedShadowMaskView;
    if (!resources.enabled)
    {
        result.fallbackReason = RayTracedShadowFallbackReason::Disabled;
    }
    else if (!resources.shadowMaskView)
    {
        result.fallbackReason = RayTracedShadowFallbackReason::MissingShadowMaskSRV;
    }
    else
    {
        textureView.Reset(resources.shadowMaskView);
        result.shadowMaskSamplingEnabled = true;
        result.fallbackReason = RayTracedShadowFallbackReason::None;
    }

    m_currentRayTracedShadowMaskView = textureView;

    if (!UpdateDefaultFrameDescriptorSet())
    {
        result.shadowMaskSamplingEnabled = false;
        result.fallbackReason = RayTracedShadowFallbackReason::FallbackUnavailable;
    }

    m_lastRayTracedShadowFrameBindingResult = result;
    return result;
}

EnvironmentIBLFrameBindingResult FrameBindingResources::UpdateEnvironmentIBLFrameResources(
    const EnvironmentIBLFrameResources& resources)
{
    EnvironmentIBLFrameBindingResult result;

    if (!m_frameDescriptorSet || !m_viewConstantBuffer ||
        !EnsureFrameEnvironmentIBLFallbackResources())
    {
        result.fallbackReason = EnvironmentIBLFallbackReason::FallbackUnavailable;
        m_lastEnvironmentIBLFrameBindingResult = result;
        return result;
    }

    RHITextureViewRef irradianceView = m_fallbackEnvironmentIBLCubemapView;
    RHITextureViewRef prefilteredView = m_fallbackEnvironmentIBLCubemapView;
    RHITextureViewRef brdfLUTView = m_fallbackEnvironmentIBLBRDFLUTView;

    if (!m_environmentIBLSampler)
    {
        result.fallbackReason = EnvironmentIBLFallbackReason::MissingSampler;
    }
    else if (!resources.enabled)
    {
        result.fallbackReason = EnvironmentIBLFallbackReason::Disabled;
    }
    else if (!resources.irradianceView)
    {
        result.fallbackReason = EnvironmentIBLFallbackReason::MissingIrradianceSRV;
    }
    else if (!resources.prefilteredEnvironmentView)
    {
        result.fallbackReason =
            EnvironmentIBLFallbackReason::MissingPrefilteredEnvironmentSRV;
    }
    else if (!resources.brdfLUTView)
    {
        result.fallbackReason = EnvironmentIBLFallbackReason::MissingBRDFLUTSRV;
    }
    else
    {
        irradianceView.Reset(resources.irradianceView);
        prefilteredView.Reset(resources.prefilteredEnvironmentView);
        brdfLUTView.Reset(resources.brdfLUTView);
        result.textureIBLSamplingEnabled = true;
        result.fallbackReason = EnvironmentIBLFallbackReason::None;
    }

    m_currentEnvironmentIBLIrradianceView = irradianceView;
    m_currentEnvironmentIBLPrefilteredView = prefilteredView;
    m_currentEnvironmentIBLBRDFLUTView = brdfLUTView;

    if (!UpdateDefaultFrameDescriptorSet())
    {
        result.textureIBLSamplingEnabled = false;
        result.fallbackReason = EnvironmentIBLFallbackReason::FallbackUnavailable;
    }

    m_lastEnvironmentIBLFrameBindingResult = result;
    return result;
}

FrameLightBindingResult FrameBindingResources::UpdateFrameLightResources(const FrameLightResources& resources)
{
    FrameLightBindingResult result;

    if (!m_frameDescriptorSet || !m_viewConstantBuffer ||
        !EnsureFrameShadowFallbackResources() || !EnsureFrameLightFallbackResources() ||
        !EnsureFrameClusteredLightFallbackResources())
    {
        result.fallbackReason = FrameLightFallbackReason::FallbackUnavailable;
        m_lastFrameLightBindingResult = result;
        return result;
    }

    result.fallbackReason = FrameLightFallbackReason::None;
    m_currentLightConstantsBuffer.Reset(resources.lightConstantsBuffer);
    m_currentPointLightsBuffer.Reset(resources.pointLightsBuffer);
    m_currentSpotLightsBuffer.Reset(resources.spotLightsBuffer);
    m_currentClusterConstantsBuffer.Reset(resources.clusterConstantsBuffer);
    m_currentClusterBuffer.Reset(resources.clusterBuffer);
    m_currentClusterLightIndexBuffer.Reset(resources.clusterLightIndexBuffer);

    if (!m_currentLightConstantsBuffer)
    {
        m_currentLightConstantsBuffer = m_fallbackLightConstantsBuffer;
        result.fallbackReason = FrameLightFallbackReason::MissingLightConstants;
    }

    if (!m_currentPointLightsBuffer)
    {
        m_currentPointLightsBuffer = m_fallbackPointLightsBuffer;
        if (result.fallbackReason == FrameLightFallbackReason::None)
        {
            result.fallbackReason = FrameLightFallbackReason::MissingPointLights;
        }
    }

    if (!m_currentSpotLightsBuffer)
    {
        m_currentSpotLightsBuffer = m_fallbackSpotLightsBuffer;
        if (result.fallbackReason == FrameLightFallbackReason::None)
        {
            result.fallbackReason = FrameLightFallbackReason::MissingSpotLights;
        }
    }

    result.clusteredFallbackReason = FrameClusteredLightFallbackReason::None;
    if (!m_currentClusterConstantsBuffer)
    {
        m_currentClusterConstantsBuffer = m_fallbackClusterConstantsBuffer;
        result.clusteredFallbackReason = FrameClusteredLightFallbackReason::MissingClusterConstants;
    }

    if (!m_currentClusterBuffer)
    {
        m_currentClusterBuffer = m_fallbackClusterBuffer;
        if (result.clusteredFallbackReason == FrameClusteredLightFallbackReason::None)
        {
            result.clusteredFallbackReason = FrameClusteredLightFallbackReason::MissingClusterData;
        }
    }

    if (!m_currentClusterLightIndexBuffer)
    {
        m_currentClusterLightIndexBuffer = m_fallbackClusterLightIndexBuffer;
        if (result.clusteredFallbackReason == FrameClusteredLightFallbackReason::None)
        {
            result.clusteredFallbackReason = FrameClusteredLightFallbackReason::MissingClusterLightIndices;
        }
    }

    const bool frameResourcesBound = UpdateDefaultFrameDescriptorSet();
    result.lightResourcesBound = frameResourcesBound;
    result.clusteredLightResourcesBound = frameResourcesBound;
    if (!frameResourcesBound)
    {
        result.fallbackReason = FrameLightFallbackReason::FallbackUnavailable;
        result.clusteredFallbackReason = FrameClusteredLightFallbackReason::FallbackUnavailable;
    }

    m_lastFrameLightBindingResult = result;
    return result;
}

bool FrameBindingResources::UpdateFrameExposureStateBuffer(RHIBuffer* exposureStateBuffer)
{
    if (!m_frameDescriptorSet || !m_viewConstantBuffer ||
        !EnsureFrameExposureFallbackBuffer())
    {
        return false;
    }

    m_currentExposureStateBuffer.Reset(exposureStateBuffer);
    if (!m_currentExposureStateBuffer)
    {
        m_currentExposureStateBuffer = m_fallbackExposureStateBuffer;
    }
    return UpdateDefaultFrameDescriptorSet();
}

void FrameBindingResources::UpdateViewConstants(const ViewData& view)
{
    if (!m_viewConstantBuffer)
        return;

    const RHIBackendType backend = m_device ? m_device->GetBackendType() : RHIBackendType::None;
    const ViewConstants constants = BuildViewConstantsSnapshot(
        view, backend, m_reverseZ);

    // The GPU may still read the buffer of an earlier frame. Writing into it
    // would draw that frame with this camera, so every update gets its own. The
    // replaced descriptor set keeps the old buffer alive until it is retired.
    RHIBufferRef replacement = AllocateViewConstantBuffer();
    void* mapped = replacement ? replacement->Map() : nullptr;
    if (!mapped)
    {
        RVX_CORE_ERROR("PipelineCache: Failed to update view constants");
        return;
    }
    std::memcpy(mapped, &constants, sizeof(ViewConstants));
    replacement->Unmap();

    std::swap(m_viewConstantBuffer, replacement);
    if (!UpdateDefaultFrameDescriptorSet())
    {
        RVX_CORE_ERROR("PipelineCache: Failed to bind updated view constants");
        std::swap(m_viewConstantBuffer, replacement);
    }
}

bool FrameBindingResources::CreateLightingBindingSnapshot(
    const ViewData& view,
    const LightingBindingSnapshotRequest& request,
    LightingBindingSnapshot& outSnapshot, std::string& error,
    const RenderGraphPassContext* recording)
{
    if (request.lightingPlanIdentity == 0)
    {
        error = "Lighting binding snapshot requires a non-zero lighting plan identity";
        return false;
    }
    if (!m_device || !m_frameSetLayout)
    {
        error = "Lighting binding snapshot requires an initialized frame descriptor layout";
        return false;
    }

    // This fixed frame-set slot is optional for ordinary surfaces, but a
    // caller that opts into ThinTransmission must provide the graph-owned
    // pyramid and its sampler as one inseparable contract.  Falling back for
    // only one half would make a partially published transmission request
    // appear valid and could sample an unrelated texture/sampler pair.
    const bool opaqueSceneColorPyramidViewRequested =
        request.opaqueSceneColorPyramidView != nullptr;
    const bool opaqueSceneColorPyramidSamplerRequested =
        request.opaqueSceneColorPyramidSampler != nullptr;
    if (opaqueSceneColorPyramidViewRequested !=
        opaqueSceneColorPyramidSamplerRequested)
    {
        error = "Lighting binding snapshot requires opaque-scene pyramid view and sampler together";
        return false;
    }
    if (request.transmissionDepthPyramidView &&
        !opaqueSceneColorPyramidViewRequested)
    {
        error = "Lighting binding snapshot requires the opaque-scene pyramid with a TransmissionDepthPyramid";
        return false;
    }

    const FrozenFrameLightResources& frozenLightResources = request.frozenLightResources;
    if (!frozenLightResources.IsComplete())
    {
        error = "Lighting binding snapshot requires complete frozen local and clustered-light buffers";
        return false;
    }
    const FrameLightResources lightResources = frozenLightResources.Borrow();
    if (lightResources.lightConstantsBuffer->GetSize() <
            AlignConstantBufferSize(sizeof(LightConstants)) ||
        lightResources.clusterConstantsBuffer->GetSize() <
            AlignConstantBufferSize(sizeof(GPUClusterConstants)) ||
        lightResources.pointLightsBuffer->GetSize() == 0 ||
        lightResources.spotLightsBuffer->GetSize() == 0 ||
        lightResources.clusterBuffer->GetSize() == 0 ||
        lightResources.clusterLightIndexBuffer->GetSize() == 0)
    {
        error = "Lighting binding snapshot received undersized local or clustered-light buffers";
        return false;
    }

    const bool directionalShadowRequested = view.directionalShadowEnabled != 0;
    if (directionalShadowRequested != request.directionalShadow.enabled)
    {
        error = "Lighting binding snapshot directional-shadow readiness disagrees with ViewData";
        return false;
    }
    if (directionalShadowRequested && !request.directionalShadow.shadowMapView)
    {
        error = "Lighting binding snapshot requires a directional-shadow view when shadowing is enabled";
        return false;
    }

    const bool rayTracedShadowRequested = view.rayTracedShadowEnabled != 0;
    if (rayTracedShadowRequested != request.rayTracedShadow.enabled)
    {
        error = "Lighting binding snapshot ray-traced-shadow readiness disagrees with ViewData";
        return false;
    }
    if (rayTracedShadowRequested && !request.rayTracedShadow.shadowMaskView)
    {
        error = "Lighting binding snapshot requires a ray-traced-shadow view when it is enabled";
        return false;
    }

    if (!request.localShadow.IsValid())
    {
        error = "Lighting binding snapshot received an incomplete local-shadow sampling contract";
        return false;
    }
    if (request.localShadow.enabled)
    {
        RHITextureView* const atlasView = request.localShadow.depthAtlasView;
        RHITexture* const atlas = atlasView->GetTexture();
        const RHISubresourceRange& range = atlasView->GetSubresourceRange();
        if (atlas == nullptr || atlasView->GetFormat() != RHIFormat::D32_FLOAT ||
            atlas->GetFormat() != RHIFormat::D32_FLOAT ||
            atlas->GetDimension() != RHITextureDimension::Texture2D ||
            atlas->GetWidth() != request.localShadow.pageResolution ||
            atlas->GetHeight() != request.localShadow.pageResolution ||
            atlas->GetDepth() != 1 || atlas->GetMipLevels() != 1 ||
            atlas->GetArraySize() != request.localShadow.pageCapacity ||
            atlas->GetSampleCount() != RHISampleCount::Count1 ||
            !HasFlag(atlas->GetUsage(), RHITextureUsage::DepthStencil) ||
            !HasFlag(atlas->GetUsage(), RHITextureUsage::ShaderResource) ||
            range.baseMipLevel != 0 ||
            (range.mipLevelCount != 1 &&
             range.mipLevelCount != RVX_ALL_MIPS) ||
            range.baseArrayLayer != 0 ||
            (range.arrayLayerCount != request.localShadow.pageCapacity &&
             range.arrayLayerCount != RVX_ALL_LAYERS) ||
            range.aspect != RHITextureAspect::Depth ||
            frozenLightResources.localShadowPageCount !=
                request.localShadow.pageCount)
        {
            error = "Lighting binding snapshot requires the exact full-array D32 local-shadow view and frozen page count";
            return false;
        }
    }
    else if (frozenLightResources.localShadowPageCount != 0)
    {
        error = "Lighting binding snapshot cannot bind a fallback atlas for non-zero frozen local-shadow pages";
        return false;
    }

    const bool textureIBLRequested = view.textureIBLEnabled != 0;
    if (textureIBLRequested != request.environmentIBL.enabled)
    {
        error = "Lighting binding snapshot texture-IBL readiness disagrees with ViewData";
        return false;
    }
    if (textureIBLRequested &&
        (!request.environmentIBL.irradianceView ||
         !request.environmentIBL.prefilteredEnvironmentView ||
         !request.environmentIBL.brdfLUTView))
    {
        error = "Lighting binding snapshot requires complete texture-IBL views when texture IBL is enabled";
        return false;
    }

    if (!EnsureFrameShadowFallbackResources() ||
        !EnsureFrameRayTracedShadowFallbackResources() ||
        !EnsureFrameEnvironmentIBLFallbackResources() ||
        !EnsureFrameExposureFallbackBuffer() ||
        !EnsureFrameAmbientOcclusionFallbackResources() ||
        !EnsureFrameFroxelVolumetricLightingFallbackResources())
    {
        error = "Lighting binding snapshot could not create stable fallback resources";
        return false;
    }
    if (!m_directionalShadowSampler || !m_environmentIBLSampler ||
        !m_fallbackDirectionalShadowView || !m_fallbackRayTracedShadowMaskView ||
        !m_fallbackEnvironmentIBLCubemapView ||
        !m_fallbackEnvironmentIBLBRDFLUTView ||
        !m_fallbackAmbientOcclusionView ||
        !m_fallbackFroxelVolumetricLightingView)
    {
        error = "Lighting binding snapshot has incomplete fallback bindings";
        return false;
    }

    if (!std::isfinite(request.opaqueSceneColorRasterToUV.x) ||
        !std::isfinite(request.opaqueSceneColorRasterToUV.y))
    {
        error = "Opaque scene-color coordinate transform must be finite";
        return false;
    }
    ViewConstants constants = BuildViewConstantsSnapshot(
        view, m_device->GetBackendType(), m_reverseZ);
    constants.opaqueSceneColorUVTransform.x = request.opaqueSceneColorRasterToUV.x;
    constants.opaqueSceneColorUVTransform.y = request.opaqueSceneColorRasterToUV.y;
    LightingBindingSnapshot snapshot;
    snapshot.lightingPlanIdentity = request.lightingPlanIdentity;
    constexpr const char* viewName = "LightingBindingSnapshotViewConstants";
    if (recording)
    {
        const RGConstantRange range =
            recording->UploadConstants(*m_device, &constants, sizeof(constants), viewName);
        if (!range)
        {
            error = "Lighting binding snapshot could not publish its graph view constants";
            return false;
        }
        snapshot.viewConstantBuffer = RHIBufferRef(range.buffer);
        snapshot.viewConstantOffset = range.offset;
        snapshot.viewConstantSize = range.size;
    }
    else
    {
        RHIBufferDesc viewBufferDesc;
        viewBufferDesc.size = AlignConstantBufferSize(sizeof(ViewConstants));
        viewBufferDesc.usage = RHIBufferUsage::Constant;
        viewBufferDesc.memoryType = RHIMemoryType::Upload;
        viewBufferDesc.debugName = viewName;
        snapshot.viewConstantBuffer = m_device->CreateBuffer(viewBufferDesc);
        if (!snapshot.viewConstantBuffer)
        {
            error = "Lighting binding snapshot could not create record-owned view constants";
            return false;
        }
        void* mapped = snapshot.viewConstantBuffer->Map();
        if (!mapped)
        {
            error = "Lighting binding snapshot could not map record-owned view constants";
            return false;
        }
        std::memcpy(mapped, &constants, sizeof(constants));
        if (!snapshot.viewConstantBuffer->CommitMappedWrite())
        {
            error = "Lighting binding snapshot could not publish record-owned view constants";
            return false;
        }
        snapshot.viewConstantSize = viewBufferDesc.size;
    }
    snapshot.directionalShadowView = directionalShadowRequested
        ? RHITextureViewRef(request.directionalShadow.shadowMapView)
        : m_fallbackDirectionalShadowView;
    snapshot.directionalShadowSampler = m_directionalShadowSampler;
    snapshot.lightConstantsBuffer = frozenLightResources.lightConstantsBuffer;
    snapshot.pointLightsBuffer = frozenLightResources.pointLightsBuffer;
    snapshot.spotLightsBuffer = frozenLightResources.spotLightsBuffer;
    snapshot.rayTracedShadowMaskView = rayTracedShadowRequested
        ? RHITextureViewRef(request.rayTracedShadow.shadowMaskView)
        : m_fallbackRayTracedShadowMaskView;
    snapshot.rayTracedShadowEnabled = rayTracedShadowRequested;
    snapshot.localShadowAtlasView = request.localShadow.enabled
        ? RHITextureViewRef(request.localShadow.depthAtlasView)
        : m_fallbackDirectionalShadowView;
    snapshot.localShadowEnabled = request.localShadow.enabled;
    snapshot.clusterConstantsBuffer = frozenLightResources.clusterConstantsBuffer;
    snapshot.clusterBuffer = frozenLightResources.clusterBuffer;
    snapshot.clusterLightIndexBuffer = frozenLightResources.clusterLightIndexBuffer;
    snapshot.environmentIBLIrradianceView = textureIBLRequested
        ? RHITextureViewRef(request.environmentIBL.irradianceView)
        : m_fallbackEnvironmentIBLCubemapView;
    snapshot.environmentIBLPrefilteredView = textureIBLRequested
        ? RHITextureViewRef(request.environmentIBL.prefilteredEnvironmentView)
        : m_fallbackEnvironmentIBLCubemapView;
    snapshot.environmentIBLBRDFLUTView = textureIBLRequested
        ? RHITextureViewRef(request.environmentIBL.brdfLUTView)
        : m_fallbackEnvironmentIBLBRDFLUTView;
    snapshot.environmentIBLSampler = m_environmentIBLSampler;
    snapshot.exposureStateBuffer = request.exposureStateBuffer
        ? request.exposureStateBuffer : m_fallbackExposureStateBuffer;
    if (request.ambientOcclusionView)
    {
        if (request.ambientOcclusionView->GetFormat() != RHIFormat::R8_UNORM ||
            request.ambientOcclusionFieldHash == 0)
        {
            error = "Lighting binding snapshot requires an exact R8 GTAO visibility view and non-zero field hash";
            return false;
        }
        snapshot.ambientOcclusionView = request.ambientOcclusionView;
        snapshot.ambientOcclusionFieldHash = request.ambientOcclusionFieldHash;
    }
    else
    {
        snapshot.ambientOcclusionView = m_fallbackAmbientOcclusionView;
        snapshot.ambientOcclusionFieldHash =
            RVX_NEUTRAL_AMBIENT_OCCLUSION_FIELD_HASH;
    }
    // Keep one fixed frame-set ABI for all DefaultLit paths. Thin transmission
    // replaces this neutral fallback with the graph-owned all-mip opaque-scene
    // pyramid and rejects a missing or incompatible request before draw.
    snapshot.opaqueSceneColorPyramidView = request.opaqueSceneColorPyramidView
        ? request.opaqueSceneColorPyramidView
        : m_fallbackEnvironmentIBLBRDFLUTView;
    snapshot.opaqueSceneColorPyramidSampler =
        request.opaqueSceneColorPyramidSampler
        ? request.opaqueSceneColorPyramidSampler
        : m_environmentIBLSampler;
    if (opaqueSceneColorPyramidViewRequested)
    {
        // RHISampler has no portable descriptor introspection. Restrict this
        // source to the cache-owned sampler, whose concrete CreateSampler
        // descriptor is LinearClamp with zero LOD bias and no anisotropy.
        if (request.opaqueSceneColorPyramidSampler.Get() !=
            m_environmentIBLSampler.Get())
        {
            error = "Lighting binding snapshot requires the cache-owned linear-clamp opaque-scene pyramid sampler";
            return false;
        }
        RHITexture* const texture =
            request.opaqueSceneColorPyramidView->GetTexture();
        const RHISubresourceRange& range =
            request.opaqueSceneColorPyramidView->GetSubresourceRange();
        if (!texture ||
            request.opaqueSceneColorPyramidView->GetFormat() !=
                RHIFormat::RGBA16_FLOAT ||
            texture->GetFormat() != RHIFormat::RGBA16_FLOAT ||
            texture->GetDimension() != RHITextureDimension::Texture2D ||
            texture->GetSampleCount() != RHISampleCount::Count1 ||
            !HasFlag(texture->GetUsage(), RHITextureUsage::ShaderResource) ||
            !request.opaqueSceneColorPyramidSourceExtent.IsValid() ||
            !request.opaqueSceneColorPyramidBaseExtent.IsValid() ||
            request.opaqueSceneColorPyramidMipCount == 0 ||
            request.opaqueSceneColorPyramidMipCount != texture->GetMipLevels() ||
            texture->GetWidth() != request.opaqueSceneColorPyramidBaseExtent.width ||
            texture->GetHeight() != request.opaqueSceneColorPyramidBaseExtent.height ||
            range.baseMipLevel != 0 ||
            (range.mipLevelCount != RVX_ALL_MIPS &&
             range.mipLevelCount != texture->GetMipLevels()) ||
            range.baseArrayLayer != 0 ||
            (range.arrayLayerCount != 1 &&
             range.arrayLayerCount != RVX_ALL_LAYERS) ||
            range.aspect != RHITextureAspect::Color)
        {
            error = "Lighting binding snapshot requires an exact all-mip RGBA16F opaque-scene pyramid";
            return false;
        }
        snapshot.opaqueSceneColorPyramidSourceExtent =
            request.opaqueSceneColorPyramidSourceExtent;
        snapshot.opaqueSceneColorPyramidBaseExtent =
            request.opaqueSceneColorPyramidBaseExtent;
        snapshot.opaqueSceneColorPyramidMipCount =
            request.opaqueSceneColorPyramidMipCount;
    }
    else
    {
        snapshot.opaqueSceneColorPyramidSourceExtent = {1, 1};
        snapshot.opaqueSceneColorPyramidBaseExtent = {1, 1};
        snapshot.opaqueSceneColorPyramidMipCount = 1;
    }
    snapshot.transmissionDepthPyramidView = request.transmissionDepthPyramidView
        ? request.transmissionDepthPyramidView
        : m_fallbackAmbientOcclusionView;
    if (request.transmissionDepthPyramidView)
    {
        RHITexture* const texture =
            request.transmissionDepthPyramidView->GetTexture();
        const RHISubresourceRange& range =
            request.transmissionDepthPyramidView->GetSubresourceRange();
        if (texture == nullptr ||
            request.transmissionDepthPyramidView->GetFormat() !=
                RHIFormat::R32_FLOAT ||
            texture->GetFormat() != RHIFormat::R32_FLOAT ||
            texture->GetDimension() != RHITextureDimension::Texture2D ||
            texture->GetWidth() !=
                request.opaqueSceneColorPyramidBaseExtent.width ||
            texture->GetHeight() !=
                request.opaqueSceneColorPyramidBaseExtent.height ||
            texture->GetDepth() != 1 ||
            texture->GetMipLevels() !=
                request.opaqueSceneColorPyramidMipCount ||
            texture->GetArraySize() != 1 ||
            texture->GetSampleCount() != RHISampleCount::Count1 ||
            !HasFlag(texture->GetUsage(), RHITextureUsage::ShaderResource) ||
            range.baseMipLevel != 0 ||
            (range.mipLevelCount != RVX_ALL_MIPS &&
             range.mipLevelCount != texture->GetMipLevels()) ||
            range.baseArrayLayer != 0 ||
            (range.arrayLayerCount != 1 &&
             range.arrayLayerCount != RVX_ALL_LAYERS) ||
            range.aspect != RHITextureAspect::Color)
        {
            error = "Lighting binding snapshot requires an exact all-mip canonical R32 TransmissionDepthPyramid matching the opaque-scene pyramid";
            return false;
        }
    }
    if (request.froxelVolumetricLightingView)
    {
        RHITexture* const texture =
            request.froxelVolumetricLightingView->GetTexture();
        const RHISubresourceRange& range =
            request.froxelVolumetricLightingView->GetSubresourceRange();
        if (request.froxelVolumetricLightingPlanIdentity == 0 ||
            texture == nullptr ||
            request.froxelVolumetricLightingView->GetFormat() !=
                RHIFormat::RGBA16_FLOAT ||
            texture->GetFormat() != RHIFormat::RGBA16_FLOAT ||
            texture->GetDimension() != RHITextureDimension::Texture3D ||
            texture->GetWidth() == 0 || texture->GetHeight() == 0 ||
            texture->GetDepth() == 0 || texture->GetMipLevels() != 1 ||
            texture->GetArraySize() != 1 ||
            texture->GetSampleCount() != RHISampleCount::Count1 ||
            !HasFlag(texture->GetUsage(), RHITextureUsage::ShaderResource) ||
            range.baseMipLevel != 0 ||
            (range.mipLevelCount != 1 && range.mipLevelCount != RVX_ALL_MIPS) ||
            range.baseArrayLayer != 0 ||
            (range.arrayLayerCount != 1 &&
             range.arrayLayerCount != RVX_ALL_LAYERS) ||
            range.aspect != RHITextureAspect::Color)
        {
            error = "Lighting binding snapshot requires an exact RGBA16F Texture3D froxel view and non-zero plan identity";
            return false;
        }
        snapshot.froxelVolumetricLightingView =
            request.froxelVolumetricLightingView;
        snapshot.froxelVolumetricLightingPlanIdentity =
            request.froxelVolumetricLightingPlanIdentity;
    }
    else
    {
        if (request.froxelVolumetricLightingPlanIdentity != 0)
        {
            error = "Lighting binding snapshot cannot claim a froxel plan without its Texture3D view";
            return false;
        }
        snapshot.froxelVolumetricLightingView =
            m_fallbackFroxelVolumetricLightingView;
    }
    snapshot.frameSetLayout = m_frameSetLayout;

    // The descriptor set is deliberately created only after every resource
    // owner is complete.  IsValid() additionally requires that published set,
    // so it cannot be used for this pre-publication check.
    if (snapshot.lightingPlanIdentity == 0 || !snapshot.viewConstantBuffer ||
        !snapshot.directionalShadowView || !snapshot.directionalShadowSampler ||
        !snapshot.lightConstantsBuffer || !snapshot.pointLightsBuffer ||
        !snapshot.spotLightsBuffer || !snapshot.rayTracedShadowMaskView ||
        !snapshot.localShadowAtlasView ||
        !snapshot.clusterConstantsBuffer || !snapshot.clusterBuffer ||
        !snapshot.clusterLightIndexBuffer ||
        !snapshot.environmentIBLIrradianceView ||
        !snapshot.environmentIBLPrefilteredView ||
        !snapshot.environmentIBLBRDFLUTView || !snapshot.environmentIBLSampler ||
        !snapshot.exposureStateBuffer || !snapshot.ambientOcclusionView ||
        snapshot.ambientOcclusionFieldHash == 0 ||
        !snapshot.opaqueSceneColorPyramidView ||
        !snapshot.opaqueSceneColorPyramidSampler ||
        !snapshot.opaqueSceneColorPyramidSourceExtent.IsValid() ||
        !snapshot.opaqueSceneColorPyramidBaseExtent.IsValid() ||
        snapshot.opaqueSceneColorPyramidMipCount == 0 ||
        !snapshot.transmissionDepthPyramidView ||
        !snapshot.froxelVolumetricLightingView ||
        !snapshot.frameSetLayout)
    {
        error = "Lighting binding snapshot has incomplete record-owned resources";
        return false;
    }

    RHIDescriptorSetDesc descriptorSetDesc;
    descriptorSetDesc.layout = snapshot.frameSetLayout.Get();
    descriptorSetDesc.debugName = "LightingBindingSnapshotFrameDescriptorSet";
    descriptorSetDesc.BindBuffer(
        0, snapshot.viewConstantBuffer.Get(), snapshot.viewConstantOffset, snapshot.viewConstantSize);
    descriptorSetDesc.BindTexture(1, snapshot.directionalShadowView.Get());
    descriptorSetDesc.BindSampler(2, snapshot.directionalShadowSampler.Get());
    descriptorSetDesc.BindBuffer(
        3, snapshot.lightConstantsBuffer.Get(), 0,
        AlignConstantBufferSize(sizeof(LightConstants)));
    descriptorSetDesc.BindBuffer(4, snapshot.pointLightsBuffer.Get());
    descriptorSetDesc.BindBuffer(5, snapshot.spotLightsBuffer.Get());
    descriptorSetDesc.BindTexture(6, snapshot.rayTracedShadowMaskView.Get());
    descriptorSetDesc.BindBuffer(
        7, snapshot.clusterConstantsBuffer.Get(), 0,
        AlignConstantBufferSize(sizeof(GPUClusterConstants)));
    descriptorSetDesc.BindBuffer(8, snapshot.clusterBuffer.Get());
    descriptorSetDesc.BindBuffer(9, snapshot.clusterLightIndexBuffer.Get());
    descriptorSetDesc.BindTexture(10, snapshot.environmentIBLIrradianceView.Get());
    descriptorSetDesc.BindTexture(11, snapshot.environmentIBLPrefilteredView.Get());
    descriptorSetDesc.BindTexture(12, snapshot.environmentIBLBRDFLUTView.Get());
    descriptorSetDesc.BindSampler(13, snapshot.environmentIBLSampler.Get());
    descriptorSetDesc.BindBuffer(MaterialPipelineLayout::DefaultLitExposureStateBinding,
                                 snapshot.exposureStateBuffer.Get());
    descriptorSetDesc.BindTexture(MaterialPipelineLayout::DefaultLitAmbientOcclusionBinding,
                                  snapshot.ambientOcclusionView.Get());
    descriptorSetDesc.BindTexture(MaterialPipelineLayout::DefaultLitOpaqueSceneColorPyramidBinding,
                                  snapshot.opaqueSceneColorPyramidView.Get());
    descriptorSetDesc.BindTexture(MaterialPipelineLayout::DefaultLitLocalShadowAtlasBinding,
                                  snapshot.localShadowAtlasView.Get());
    descriptorSetDesc.BindTexture(MaterialPipelineLayout::DefaultLitFroxelVolumetricLightingBinding,
                                  snapshot.froxelVolumetricLightingView.Get());
    descriptorSetDesc.BindTexture(MaterialPipelineLayout::DefaultLitTransmissionDepthPyramidBinding,
                                  snapshot.transmissionDepthPyramidView.Get());

    snapshot.frameDescriptorSet = m_device->CreateDescriptorSet(descriptorSetDesc);
    if (!snapshot.frameDescriptorSet ||
        !snapshot.frameDescriptorSet->IsReadyForBinding(snapshot.frameSetLayout.Get()))
    {
        error = "Lighting binding snapshot could not create a ready record-owned descriptor set";
        return false;
    }

    outSnapshot = std::move(snapshot);
    error.clear();
    return true;
}

bool FrameBindingResources::FreezeFrameLightResources(
    const FrameLightResources& source,
    FrozenFrameLightResources& outFrozenResources, std::string& error,
    const ClusteredLighting* uploadedClusters)
{
    if (m_device == nullptr)
    {
        error = "Freezing frame light resources requires an initialized pipeline cache";
        return false;
    }

    const std::array<RHIBuffer*, 6> lightSources = {
        source.lightConstantsBuffer,
        source.pointLightsBuffer,
        source.spotLightsBuffer,
        source.clusterConstantsBuffer,
        source.clusterBuffer,
        source.clusterLightIndexBuffer};
    constexpr std::array<const char*, 6> frozenLightNames = {
        "FrozenFrameLightConstants",
        "FrozenFramePointLights",
        "FrozenFrameSpotLights",
        "FrozenFrameClusterConstants",
        "FrozenFrameClusterData",
        "FrozenFrameClusterLightIndices"};

    ClusteredLighting::UploadedData cpu;
    if (uploadedClusters &&
        (uploadedClusters->GetClusterConstantsBuffer() != source.clusterConstantsBuffer ||
         uploadedClusters->GetClusterBuffer() != source.clusterBuffer ||
         uploadedClusters->GetLightIndexBuffer() != source.clusterLightIndexBuffer ||
         !uploadedClusters->TryGetUploadedData(cpu) || cpu.clusters.empty()))
    {
        error = "Frozen cluster inputs do not belong to the current successful upload";
        return false;
    }

    std::array<RHIBufferRef, 6> frozenBuffers;
    uint32 frozenLocalShadowPageCount = 0;
    for (uint32 index = 0; index < frozenBuffers.size(); ++index)
    {
        const ScopedRenderSetupMeasurement measure(frozenLightNames[index]);
        RHIBuffer* const sourceBuffer = lightSources[index];
        if (sourceBuffer == nullptr ||
            sourceBuffer->GetMemoryType() != RHIMemoryType::Upload ||
            sourceBuffer->GetSize() == 0)
        {
            error = "Freezing frame light resources requires six non-empty upload buffers";
            return false;
        }

        RHIBufferDesc copyDesc;
        copyDesc.size = sourceBuffer->GetSize();
        copyDesc.usage = sourceBuffer->GetUsage();
        copyDesc.memoryType = RHIMemoryType::Upload;
        copyDesc.stride = sourceBuffer->GetStride();
        copyDesc.debugName = frozenLightNames[index];
        // Only assigned indices are addressable by GPUCluster. Keep a
        // single zero word for an empty list so the descriptor stays valid.
        // The graph owns a distinct immutable buffer until exact completion.
        const LightIndex emptyIndex{};
        const void* cpuData = nullptr;
        uint64 cpuBytes = 0;
        if (uploadedClusters && index >= 3)
        {
            if (index == 3)
            {
                cpuData = &cpu.constants;
                cpuBytes = sizeof(cpu.constants);
            }
            else if (index == 4)
            {
                cpuData = cpu.clusters.data();
                cpuBytes = cpu.clusters.size_bytes();
            }
            else
            {
                cpuData = cpu.indices.empty() ? &emptyIndex : cpu.indices.data();
                cpuBytes = cpu.indices.empty() ? sizeof(emptyIndex) : cpu.indices.size_bytes();
                // Camera movement changes the list by a few indices even
                // when the visible lights are unchanged. Round larger uploads
                // to a page so adjacent recordings can reuse completed storage.
                // Cluster offsets/counts refer only to the logical prefix and
                // the upload below clears the entire unused suffix.
                constexpr uint64 pageBytes = 4096;
                copyDesc.size = cpuBytes;
                if (cpuBytes > pageBytes && cpuBytes <= sourceBuffer->GetSize())
                {
                    const uint64 padding = (pageBytes - cpuBytes % pageBytes) % pageBytes;
                    if (padding <= sourceBuffer->GetSize() - cpuBytes)
                        copyDesc.size += padding;
                }
            }
            if (cpuBytes > sourceBuffer->GetSize() ||
                (index == 4 && (copyDesc.stride != sizeof(GPUCluster) || cpuBytes != copyDesc.size)) ||
                (index == 5 && copyDesc.stride != sizeof(LightIndex)))
            {
                error = "Frozen cluster data exceeds its uploaded range or has a mismatched stride";
                return false;
            }
        }
        RHIBufferRef copy = m_recordingUploads.Acquire(*m_device, copyDesc);
        if (!copy)
        {
            error = "Freezing frame light resources could not allocate a frozen buffer";
            return false;
        }

        if (cpuData)
        {
            void* const destination = copy->Map();
            if (!destination)
            {
                error = "Freezing the uploaded clusters could not map a destination buffer";
                return false;
            }
            std::memcpy(destination, cpuData, static_cast<size_t>(cpuBytes));
            if (copyDesc.size > cpuBytes)
            {
                std::memset(static_cast<uint8*>(destination) + cpuBytes, 0,
                            static_cast<size_t>(copyDesc.size - cpuBytes));
            }
            if (!m_recordingUploads.Commit(*copy))
            {
                error = "Freezing the uploaded clusters could not publish a destination buffer";
                return false;
            }
            frozenBuffers[index] = std::move(copy);
            continue;
        }
        void* const sourceData = sourceBuffer->Map();
        if (sourceData == nullptr)
        {
            error = "Freezing frame light resources could not map a source buffer";
            return false;
        }
        void* const copyData = copy->Map();
        if (copyData == nullptr)
        {
            sourceBuffer->Unmap();
            error = "Freezing frame light resources could not map a destination buffer";
            return false;
        }
        if (index == 0)
        {
            if (sourceBuffer->GetSize() < sizeof(LightConstants))
            {
                copy->Unmap();
                sourceBuffer->Unmap();
                error = "Freezing frame light resources requires the complete LightConstants ABI";
                return false;
            }
            LightConstants constants;
            std::memcpy(&constants, sourceData, sizeof(constants));
            if (constants.localShadowPageCount >
                    RVX_MAX_LOCAL_SHADOW_PAGES ||
                (constants.localShadowPageCount == 0 &&
                 constants.localShadowInvResolution != 0.0f) ||
                (constants.localShadowPageCount != 0 &&
                 (!std::isfinite(constants.localShadowInvResolution) ||
                  constants.localShadowInvResolution <= 0.0f)))
            {
                copy->Unmap();
                sourceBuffer->Unmap();
                error = "Freezing frame light resources rejected inconsistent local-shadow constants";
                return false;
            }
            frozenLocalShadowPageCount = constants.localShadowPageCount;
        }
        std::memcpy(copyData, sourceData, static_cast<size_t>(sourceBuffer->GetSize()));
        sourceBuffer->Unmap();
        if (!m_recordingUploads.Commit(*copy))
        {
            error = "Freezing frame light resources could not publish a destination buffer";
            return false;
        }
        frozenBuffers[index] = std::move(copy);
    }

    FrozenFrameLightResources frozen;
    frozen.lightConstantsBuffer = std::move(frozenBuffers[0]);
    frozen.pointLightsBuffer = std::move(frozenBuffers[1]);
    frozen.spotLightsBuffer = std::move(frozenBuffers[2]);
    frozen.clusterConstantsBuffer = std::move(frozenBuffers[3]);
    frozen.clusterBuffer = std::move(frozenBuffers[4]);
    frozen.clusterLightIndexBuffer = std::move(frozenBuffers[5]);
    frozen.localShadowPageCount = frozenLocalShadowPageCount;
    if (!frozen.IsComplete())
    {
        error = "Freezing frame light resources produced an incomplete result";
        return false;
    }
    outFrozenResources = std::move(frozen);
    error.clear();
    return true;
}
} // namespace RVX
