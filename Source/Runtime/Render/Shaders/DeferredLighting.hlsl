/**
 * @file DeferredLighting.hlsl
 * @brief Compute lighting for the canonical deferred opaque GBuffer.
 *
 * The set-0 ABI intentionally does not borrow PipelineCache's mutable frame
 * descriptor. DeferredLightingPass seals a record-owned lighting snapshot, then
 * binds the same local lights, CSM and texture IBL semantics as DefaultLit.
 */

#include "Include/BRDF.hlsli"
#include "Include/AmbientOcclusion.hlsli"
#include "Include/Exposure.hlsli"
#include "Include/Lighting.hlsli"
#include "Include/LayeredIndirectSpecular.hlsli"
#include "Include/SpecularAntialiasing.hlsli"
#include "Include/LeafLighting.hlsli"
#include "Include/LocalIrradiance.hlsli"
#include "Include/NormalMapEncoding.hlsli"
#include "Include/SurfaceMaterial.hlsli"
#include "Include/ToonLighting.hlsli"

// The independent reference comparison cooks a matched producer and consumer.
// The ordinary package and the forward path keep their existing alpha values.
#ifndef RVX_GI_GGX_COAT
#define RVX_GI_GGX_COAT 0
#endif

cbuffer DeferredLightingConstants : register(b0, space0)
{
    float4x4 InverseViewProjection;
    float4 OutputSize_InvSize;
    // x = clear depth, y = comparison epsilon, z = reverse-Z, w = local irradiance.
    float4 DepthBackground_ReverseZ;
};

// This is the strong, record-owned ViewConstants snapshot created by
// PipelineCache::CreateLightingBindingSnapshot. Its ABI intentionally mirrors
// DefaultLit so both raster paths use identical directional, CSM and IBL rules.
cbuffer DeferredLightingViewConstants : register(b20, space0)
{
    float4x4 ViewProjection;
    float4 CameraPosition_Time;
    float4 LightDirection_Intensity;
    float4 DirectionalLightColor_ReverseZ;
    float4 IBLDiffuseAmbient;
    float4 IBLSpecularAmbient;
    float4 IBLTextureParams;
    float4 CameraForwardAndShadowCascadeCount;
    float4x4 DirectionalShadowViewProjections[4];
    float4 DirectionalShadowParams;
    float4 DirectionalShadowReceiverParams; // x: world normal bias, y: PCSS angle, z: specular AA, w: shadow texel size
    float4 DirectionalShadowCascadeSplits;
    float4 DirectionalShadowCascadeFadeDistances;
    float4 RayTracedShadowParams;
};

cbuffer LightConstants : register(b10, space0)
{
    float4 MainLightDirection_Intensity;
    uint4 MainLightColor_ShadowMapIndexBits;
    float4x4 MainLightSpaceMatrix;
    uint NumPointLights;
    uint NumSpotLights;
    float2 LightPadding;
    float4x4 LocalShadowViewProjections[32];
    uint LocalShadowPageCount;
    float LocalShadowInvResolution;
    float LocalShadowDepthBias;
    float LocalShadowNormalBias;
};

cbuffer ClusterConstants : register(b13, space0)
{
    float4 ClusterSize;
    float4 ClusterScreenParams;
    float4x4 ClusterInvProj;
};

#define CameraPosition CameraPosition_Time.xyz
#define LightDirection LightDirection_Intensity.xyz
#define DirectionalLightIntensity LightDirection_Intensity.w
#define DirectionalLightColor DirectionalLightColor_ReverseZ.xyz
#define OutputSize OutputSize_InvSize.xy
#define DepthBackgroundValue DepthBackground_ReverseZ.x
#define DepthBackgroundEpsilon DepthBackground_ReverseZ.y
#define ReverseZ DepthBackground_ReverseZ.z

Texture2D<float4> GBuffer0 : register(t1, space0);
Texture2D<float4> GBuffer1 : register(t2, space0);
Texture2D<float4> GBuffer2 : register(t3, space0);
Texture2D<uint> GBuffer3 : register(t4, space0);
Texture2D<float> DeviceDepth : register(t5, space0);
// Vulkan storage images require the SPIR-V image format to match the bound
// RGBA16F scene-color view exactly. DXIL ignores this Vulkan-only annotation.
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> HDRSceneColor : register(u6, space0);
// The three auxiliary UAVs form an all-or-none reflection-replacement bundle.
// The baseline is pre-exposed scene-linear radiance; the response is
// deliberately dimensionless so a replacement source is materialized once.
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> BaseIndirectSpecular : register(u24, space0);
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> SpecularResponse : register(u25, space0);
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> ReflectionGuide : register(u26, space0);
#if defined(RVX_DIFFUSE_GI_SURFACE_EXPORTS)
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> BaseIndirectDiffuse : register(u27, space0);
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> DiffuseResponse : register(u28, space0);
#endif

struct GPUCluster
{
    uint offset;
    uint count;
    uint pointCount;
    uint spotCount;
};

// MaterialSystem owns this descriptor-only snapshot. Each row is indexed by
// the stable RenderResourceHandle::slot written by PSGBuffer, and verifies its
// own table index before any lighting is evaluated.
StructuredBuffer<MaterialParameterData> MaterialClassificationTable : register(t7, space0);
Texture2DArray<float> DirectionalShadowMapTexture : register(t8, space0);
SamplerState DirectionalShadowSampler : register(s9, space0);
StructuredBuffer<PointLight> PointLights : register(t11, space0);
StructuredBuffer<SpotLight> SpotLights : register(t12, space0);
StructuredBuffer<GPUCluster> ClusterData : register(t14, space0);
StructuredBuffer<uint> ClusterLightIndices : register(t15, space0);
TextureCube IrradianceTexture : register(t16, space0);
TextureCube PrefilteredEnvironmentTexture : register(t17, space0);
Texture2D BRDFLUTTexture : register(t18, space0);
SamplerState IBLLinearClampSampler : register(s19, space0);
// Canonical committed pre-exposure state. Deferred geometry deliberately
// leaves GBuffer data in physical scene-linear units; only this HDR producer
// applies the scale.
StructuredBuffer<RVXExposureState> ExposureStateBuffer : register(t21, space0);
// Exact R8 visibility field published by the AmbientOcclusion feature.
Texture2D<float> AmbientOcclusionTexture : register(t22, space0);
// Full-capacity Texture2DArray paired with the existing point-clamp sampler
// at s9. Depth comparison is explicit in LocalShadow.hlsli.
Texture2DArray<float> LocalShadowAtlasTexture : register(t23, space0);
Texture2D<float4> LocalIrradianceAtlas : register(t29, space0);
#define LocalShadowAtlasSampler DirectionalShadowSampler

static const uint RVX_INVALID_CLUSTER_INDEX = 0xffffffffu;
static const uint RVX_MAX_CLUSTERED_LIGHTS_PER_PIXEL = 100u;

float3 SafeNormalize(float3 value, float3 fallback)
{
    const float lengthSquared = dot(value, value);
    return lengthSquared > 1.0e-8 ? value * rsqrt(lengthSquared) : fallback;
}

#include "Include/DirectionalShadow.hlsli"
#include "Include/LocalShadow.hlsli"

float3 DecodeOctahedralNormal(float2 encoded)
{
    float2 oct = encoded * 2.0 - 1.0;
    float3 normal = float3(oct, 1.0 - abs(oct.x) - abs(oct.y));
    if (normal.z < 0.0)
    {
        normal.xy = (1.0 - abs(normal.yx)) *
            float2(normal.x >= 0.0 ? 1.0 : -1.0,
                   normal.y >= 0.0 ? 1.0 : -1.0);
    }
    return SafeNormalize(normal, float3(0.0, 0.0, 1.0));
}

float3 ReconstructWorldPosition(uint2 pixel, float deviceDepth)
{
    const float2 uv = (float2(pixel) + 0.5) * OutputSize_InvSize.zw;
    const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 world = mul(InverseViewProjection, float4(ndc, deviceDepth, 1.0));
    world.xyz /= abs(world.w) > 1.0e-6 ? world.w : 1.0;
    return world.xyz;
}

bool IsBackgroundDepth(float deviceDepth)
{
    return ReverseZ > 0.5
        ? deviceDepth <= DepthBackgroundValue + DepthBackgroundEpsilon
        : deviceDepth >= DepthBackgroundValue - DepthBackgroundEpsilon;
}

bool IsClusteredLightingEnabled()
{
    return ClusterSize.w >= 1.0 && ClusterSize.x >= 1.0 &&
        ClusterSize.y >= 1.0 && ClusterSize.z >= 1.0 &&
        ClusterScreenParams.x >= 1.0 &&
        ClusterScreenParams.y >= 1.0 &&
        ClusterScreenParams.w > ClusterScreenParams.z;
}

uint ResolveClusterIndex(uint2 pixel, float3 worldPos)
{
    if (!IsClusteredLightingEnabled())
    {
        return RVX_INVALID_CLUSTER_INDEX;
    }

    const uint clusterCountX = max((uint)round(ClusterSize.x), 1u);
    const uint clusterCountY = max((uint)round(ClusterSize.y), 1u);
    const uint clusterCountZ = max((uint)round(ClusterSize.z), 1u);
    const uint totalClusterCount = max((uint)round(ClusterSize.w), 1u);
    const float screenX = saturate((pixel.x + 0.5) / max(ClusterScreenParams.x, 1.0));
    const float screenY = saturate((pixel.y + 0.5) / max(ClusterScreenParams.y, 1.0));
    const uint clusterX = min((uint)(screenX * clusterCountX), clusterCountX - 1u);
    const uint clusterY = min((uint)(screenY * clusterCountY), clusterCountY - 1u);

    const float nearPlane = max(ClusterScreenParams.z, 0.0001);
    const float farPlane = max(ClusterScreenParams.w, nearPlane + 0.0001);
    const float viewDepth = GetDirectionalShadowViewDepth(worldPos);
    if (viewDepth <= nearPlane || viewDepth >= farPlane)
    {
        return RVX_INVALID_CLUSTER_INDEX;
    }
    const float depthSlice = saturate(log(max(viewDepth, nearPlane) / nearPlane) /
        max(log(farPlane / nearPlane), 0.0001));
    const uint clusterZ = min((uint)(depthSlice * clusterCountZ), clusterCountZ - 1u);
    const uint clusterIndex = clusterX + clusterY * clusterCountX +
        clusterZ * clusterCountX * clusterCountY;
    return clusterIndex < totalClusterCount ? clusterIndex : RVX_INVALID_CLUSTER_INDEX;
}

float3 EvaluateLinearLocalLights(
    float3 normal, float3 viewDir, float3 worldPos, float3 baseColor,
    float metallic, float roughness, float indexOfRefraction, float specularFactor,
    float3 specularColor, float clearcoatFactor, float clearcoatRoughness,
    bool receivesShadow)
{
    float3 result = 0.0;
    [loop]
    for (uint index = 0; index < min(NumPointLights, 256u); ++index)
    {
        result += EvaluatePointLightWithExtensions(
            PointLights[index], normal, viewDir, worldPos, baseColor, metallic, roughness,
            indexOfRefraction,
            specularFactor, specularColor, clearcoatFactor, clearcoatRoughness, normal,
            receivesShadow
                ? RVX_SamplePointLocalShadow(PointLights[index], worldPos, normal)
                : 1.0);
    }
    [loop]
    for (uint index = 0; index < min(NumSpotLights, 128u); ++index)
    {
        result += EvaluateSpotLightWithExtensions(
            SpotLights[index], normal, viewDir, worldPos, baseColor, metallic, roughness,
            indexOfRefraction,
            specularFactor, specularColor, clearcoatFactor, clearcoatRoughness, normal,
            receivesShadow
                ? RVX_SampleSpotLocalShadow(SpotLights[index], worldPos, normal)
                : 1.0);
    }
    return result;
}

float3 EvaluateClusteredLocalLights(
    uint2 pixel, float3 normal, float3 viewDir, float3 worldPos,
    float3 baseColor, float metallic, float roughness, float indexOfRefraction,
    float specularFactor,
    float3 specularColor, float clearcoatFactor, float clearcoatRoughness,
    bool receivesShadow)
{
    const uint clusterIndex = ResolveClusterIndex(pixel, worldPos);
    if (clusterIndex == RVX_INVALID_CLUSTER_INDEX)
    {
        return EvaluateLinearLocalLights(
            normal, viewDir, worldPos, baseColor, metallic, roughness,
            indexOfRefraction, specularFactor, specularColor, clearcoatFactor,
            clearcoatRoughness,
            receivesShadow);
    }

    const GPUCluster cluster = ClusterData[clusterIndex];
    const uint lightCount = min(cluster.count, RVX_MAX_CLUSTERED_LIGHTS_PER_PIXEL);
    float3 result = 0.0;
    [loop]
    for (uint index = 0; index < lightCount; ++index)
    {
        const uint packedIndex = ClusterLightIndices[cluster.offset + index];
        const uint lightIndex = packedIndex & 0xffffu;
        const uint lightType = (packedIndex >> 16u) & 0xffffu;
        if (lightType == 0u && lightIndex < NumPointLights)
        {
            result += EvaluatePointLightWithExtensions(
                PointLights[lightIndex], normal, viewDir, worldPos,
                baseColor, metallic, roughness,
                indexOfRefraction,
                specularFactor, specularColor, clearcoatFactor,
                clearcoatRoughness, normal,
                receivesShadow
                    ? RVX_SamplePointLocalShadow(
                        PointLights[lightIndex], worldPos, normal)
                    : 1.0);
        }
        else if (lightType == 1u && lightIndex < NumSpotLights)
        {
            result += EvaluateSpotLightWithExtensions(
                SpotLights[lightIndex], normal, viewDir, worldPos,
                baseColor, metallic, roughness,
                indexOfRefraction,
                specularFactor, specularColor, clearcoatFactor,
                clearcoatRoughness, normal,
                receivesShadow
                    ? RVX_SampleSpotLocalShadow(
                        SpotLights[lightIndex], worldPos, normal)
                    : 1.0);
        }
    }
    return result;
}

float3 EvaluateToonPointLight(
    PointLight light,
    float3 normal,
    float3 viewDir,
    float3 worldPos,
    float3 baseColor,
    MaterialParameterData material,
    bool receivesShadow)
{
    const float3 lightVector = light.position - worldPos;
    const float distanceToLight = length(lightVector);
    if (distanceToLight > light.range || distanceToLight <= 0.0f ||
        light.range <= 1.0e-4f)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }
    return RVX_EvaluateToonDirectLight(
        normal,
        viewDir,
        lightVector / distanceToLight,
        baseColor,
        light.color * light.intensity * AttenuatePoint(distanceToLight, light.range),
        receivesShadow
            ? RVX_SamplePointLocalShadow(light, worldPos, normal)
            : 1.0f,
        material.ToonBands,
        material.ToonSpecularThreshold,
        material.ToonRimStrength,
        material.ToonShadowTint.xyz);
}

float3 EvaluateToonSpotLight(
    SpotLight light,
    float3 normal,
    float3 viewDir,
    float3 worldPos,
    float3 baseColor,
    MaterialParameterData material,
    bool receivesShadow)
{
    const float3 lightVector = light.position - worldPos;
    const float distanceToLight = length(lightVector);
    if (distanceToLight > light.range || distanceToLight <= 0.0f ||
        light.range <= 1.0e-4f)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }
    const float3 lightDirection = lightVector / distanceToLight;
    const float cone = AttenuateSpot(
        -lightDirection,
        normalize(light.direction),
        light.innerConeAngle,
        light.outerConeAngle);
    if (cone <= 0.0f)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }
    return RVX_EvaluateToonDirectLight(
        normal,
        viewDir,
        lightDirection,
        baseColor,
        light.color * light.intensity *
            AttenuatePoint(distanceToLight, light.range) * cone,
        receivesShadow
            ? RVX_SampleSpotLocalShadow(light, worldPos, normal)
            : 1.0f,
        material.ToonBands,
        material.ToonSpecularThreshold,
        material.ToonRimStrength,
        material.ToonShadowTint.xyz);
}

float3 EvaluateToonLinearLocalLights(
    float3 normal,
    float3 viewDir,
    float3 worldPos,
    float3 baseColor,
    MaterialParameterData material,
    bool receivesShadow)
{
    float3 result = 0.0f;
    [loop]
    for (uint index = 0; index < min(NumPointLights, 256u); ++index)
    {
        result += EvaluateToonPointLight(
            PointLights[index], normal, viewDir, worldPos, baseColor, material,
            receivesShadow);
    }
    [loop]
    for (uint index = 0; index < min(NumSpotLights, 128u); ++index)
    {
        result += EvaluateToonSpotLight(
            SpotLights[index], normal, viewDir, worldPos, baseColor, material,
            receivesShadow);
    }
    return result;
}

float3 EvaluateToonClusteredLocalLights(
    uint2 pixel,
    float3 normal,
    float3 viewDir,
    float3 worldPos,
    float3 baseColor,
    MaterialParameterData material,
    bool receivesShadow)
{
    const uint clusterIndex = ResolveClusterIndex(pixel, worldPos);
    if (clusterIndex == RVX_INVALID_CLUSTER_INDEX)
    {
        return EvaluateToonLinearLocalLights(
            normal, viewDir, worldPos, baseColor, material, receivesShadow);
    }

    const GPUCluster cluster = ClusterData[clusterIndex];
    const uint lightCount = min(cluster.count, RVX_MAX_CLUSTERED_LIGHTS_PER_PIXEL);
    float3 result = 0.0f;
    [loop]
    for (uint index = 0; index < lightCount; ++index)
    {
        const uint packedIndex = ClusterLightIndices[cluster.offset + index];
        const uint lightIndex = packedIndex & 0xffffu;
        const uint lightType = (packedIndex >> 16u) & 0xffffu;
        if (lightType == 0u && lightIndex < NumPointLights)
        {
            result += EvaluateToonPointLight(
                PointLights[lightIndex], normal, viewDir, worldPos, baseColor,
                material, receivesShadow);
        }
        else if (lightType == 1u && lightIndex < NumSpotLights)
        {
            result += EvaluateToonSpotLight(
                SpotLights[lightIndex], normal, viewDir, worldPos, baseColor,
                material, receivesShadow);
        }
    }
    return result;
}

struct EnvironmentIBLResult
{
    float3 diffuseBaseline;
    float3 diffuseResponse;
    float3 total;
    RVXLayeredIndirectSpecular specular;
};

EnvironmentIBLResult EvaluateEnvironmentIBL(
    float3 worldPos, float3 normal, float3 viewDir, float3 baseColor, float metallic,
    float roughness, float indexOfRefraction, float specularFactor,
    float3 specularColor,
    float clearcoatFactor, float clearcoatRoughness,
    float materialOcclusion, float screenAmbientOcclusion)
{
    EnvironmentIBLResult result = (EnvironmentIBLResult)0;
    const float3 f0 = ComputeF0WithSpecular(
        baseColor, metallic, indexOfRefraction, specularFactor, specularColor);
    const float nDotV = max(dot(normal, viewDir), 0.001);
    const float3 specularF90 = ComputeSpecularF90(metallic, specularFactor);
    const float3 fresnel = F_SchlickRoughnessWithF90(
        nDotV, f0, specularF90, roughness);
    const float3 clearcoatTransmission = 1.0 - EvaluateClearcoatFresnel(
        normal, viewDir, clearcoatFactor);
    const float3 diffuseEnergy = baseColor *
        ((1.0 - max(fresnel.x, max(fresnel.y, fresnel.z))) *
         (1.0 - metallic)) * clearcoatTransmission;
    const bool textureIBL = IBLTextureParams.x > 0.5;
    float3 baseRadiance = IBLSpecularAmbient.rgb * IBLSpecularAmbient.a;
    float3 coatRadiance = baseRadiance;
    float2 baseBrdf = 0.0;
    float2 coatBrdf = 0.0;
    float3 diffuseAmbient;
    if (textureIBL)
    {
        const float3 reflectionDir = reflect(-viewDir, normal);
        float reflectedSkyVisibility = 1.0;
        float3 irradiance = IrradianceTexture.SampleLevel(
            IBLLinearClampSampler, normal, 0.0).rgb;
        [branch] if (DepthBackground_ReverseZ.w > 0.5)
            irradiance = RVX_LocalIrradiance(LocalIrradianceAtlas, worldPos, normal,
                                             reflectionDir, irradiance, reflectedSkyVisibility);
        irradiance *= IBLTextureParams.z;
        diffuseAmbient = EvaluateLambertianIrradiance(irradiance, diffuseEnergy) *
            materialOcclusion;
        const float maximumMip = max(IBLTextureParams.y - 1.0, 0.0);
        baseRadiance = PrefilteredEnvironmentTexture.SampleLevel(
            IBLLinearClampSampler, reflectionDir, roughness * maximumMip).rgb *
            IBLTextureParams.z;
        baseBrdf = BRDFLUTTexture.SampleLevel(
            IBLLinearClampSampler, float2(nDotV, roughness), 0.0).rg;
        if (clearcoatFactor > 0.0)
        {
            coatRadiance = PrefilteredEnvironmentTexture.SampleLevel(
                IBLLinearClampSampler, reflectionDir,
                clearcoatRoughness * maximumMip).rgb * IBLTextureParams.z;
            coatBrdf = BRDFLUTTexture.SampleLevel(
                IBLLinearClampSampler, float2(nDotV, clearcoatRoughness), 0.0).rg;
        }
        [branch] if (DepthBackground_ReverseZ.w > 0.5)
        {
            // On an occluded ray use low-frequency incident light until a
            // screen-space or local cubemap hit replaces this same lobe.
            const float3 roomRadiance = irradiance * INV_PI;
            baseRadiance = lerp(roomRadiance, baseRadiance, reflectedSkyVisibility);
            coatRadiance = lerp(roomRadiance, coatRadiance, reflectedSkyVisibility);
        }
    }
    else
    {
        diffuseAmbient = diffuseEnergy * materialOcclusion *
            IBLDiffuseAmbient.rgb * IBLDiffuseAmbient.a;
    }
    // Textured clearcoat (including a distinct normal) is routed through
    // ForwardSpecialOpaque. Factor-only Deferred uses its canonical normal.
    result.specular = RVX_EvaluateLayeredIndirectSpecular(
        normal, normal, viewDir, f0, specularF90, roughness,
        clearcoatFactor, clearcoatRoughness, materialOcclusion,
        screenAmbientOcclusion, textureIBL, baseBrdf, coatBrdf,
        baseRadiance, coatRadiance);
    diffuseAmbient = RVX_ApplyIndirectDiffuseAmbientOcclusion(
        diffuseAmbient, screenAmbientOcclusion);
    const float3 ambientFloor = RVX_ApplyIndirectDiffuseAmbientOcclusion(
        baseColor * clearcoatTransmission * max(IBLTextureParams.w, 0.0),
        screenAmbientOcclusion);
    result.total = diffuseAmbient + result.specular.total + ambientFloor;
    result.diffuseBaseline = diffuseAmbient + ambientFloor;
    result.diffuseResponse = diffuseEnergy;
    return result;
}

[numthreads(8, 8, 1)]
void CSMain(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint2 pixel = dispatchThreadId.xy;
    const uint width = uint(max(OutputSize.x, 1.0));
    const uint height = uint(max(OutputSize.y, 1.0));
    if (pixel.x >= width || pixel.y >= height)
    {
        return;
    }
    // Keep a neutral, explicitly non-receiving guide on every early return.
    ReflectionGuide[pixel] = float4(0.5, 0.5, 1.0, 0.0);
#if defined(RVX_DIFFUSE_GI_SURFACE_EXPORTS)
    BaseIndirectDiffuse[pixel] = 0.0;
    DiffuseResponse[pixel] = 0.0;
#endif

    const RVXExposureState exposureState = ExposureStateBuffer[0];
    if (!RVXExposureStateIsValid(exposureState))
    {
        // Do not approximate corrupt state with a unit scale. The CPU graph
        // contract makes the pass fail before execution for a missing handle;
        // zero is the defensive shader-side failure result.
        HDRSceneColor[pixel] = float4(0.0, 0.0, 0.0, 1.0);
        BaseIndirectSpecular[pixel] = 0.0f;
        SpecularResponse[pixel] = 0.0f;
        return;
    }
    const float preExposure = RVXExposureProducerScale(exposureState);

    const float deviceDepth = DeviceDepth.Load(int3(pixel, 0));
    if (IsBackgroundDepth(deviceDepth))
    {
        // HDRSceneColor is declared ReadWrite so background pixels preserve
        // the exact graph-initialized view clear/load policy used by Forward+.
        BaseIndirectSpecular[pixel] = 0.0f;
        SpecularResponse[pixel] = 0.0f;
        return;
    }

    const uint materialTableIndex = GBuffer3.Load(int3(pixel, 0));
    uint materialTableCount = 0u;
    uint materialTableStride = 0u;
    MaterialClassificationTable.GetDimensions(
        materialTableCount, materialTableStride);
    if (materialTableIndex >= materialTableCount)
    {
        HDRSceneColor[pixel] = float4(0.0, 0.0, 0.0, 1.0);
        BaseIndirectSpecular[pixel] = 0.0f;
        SpecularResponse[pixel] = 0.0f;
        return;
    }
    const MaterialParameterData material =
        MaterialClassificationTable[materialTableIndex];
    if (material.MaterialTableIndex != materialTableIndex ||
        (material.ShadingModel != MATERIAL_SHADING_MODEL_STANDARD_LIT &&
         material.ShadingModel != MATERIAL_SHADING_MODEL_TOON_LIT) ||
        material.Workflow != MATERIAL_WORKFLOW_METALLIC_ROUGHNESS)
    {
        HDRSceneColor[pixel] = float4(0.0, 0.0, 0.0, 1.0);
        BaseIndirectSpecular[pixel] = 0.0f;
        SpecularResponse[pixel] = 0.0f;
        return;
    }

    const float4 albedoAO = GBuffer0.Load(int3(pixel, 0));
    const float4 normalRoughnessMetallic = GBuffer1.Load(int3(pixel, 0));
    const float4 emissiveReceiver = GBuffer2.Load(int3(pixel, 0));
    const float3 emissive = max(emissiveReceiver.rgb, 0.0);
    const bool receivesShadow = emissiveReceiver.a > 0.5f;
    const bool thinLeaf = RVXDecodeLeafReceiver(emissiveReceiver.a);
    const float3 normal = DecodeOctahedralNormal(normalRoughnessMetallic.xy);
    const float roughness = clamp(normalRoughnessMetallic.z, 0.04, 1.0);
    const float metallic = saturate(normalRoughnessMetallic.w);
    const float specularFactor = saturate(material.SpecularColor_Factor.w);
    const float3 specularColor = max(material.SpecularColor_Factor.xyz, 0.0);
    const float indexOfRefraction = max(material.ThinTransmissionParams.y, 1.0f);
    const float clearcoatFactor = saturate(material.ClearcoatParams.x);
    const float coatRoughnessInput = DirectionalShadowReceiverParams.z > 0.5f
        ? FilterSpecularRoughness(material.ClearcoatParams.y,
                                  DecodeDeferredCoatVariance(emissiveReceiver.a -
                                      (thinLeaf ? RVX_LEAF_RECEIVER_TAG : 0.0)))
        : material.ClearcoatParams.y;
    const float clearcoatRoughness = clamp(coatRoughnessInput, 0.04, 1.0);
    const float3 worldPos = ReconstructWorldPosition(pixel, deviceDepth);
    const float3 viewDir = SafeNormalize(CameraPosition - worldPos, float3(0.0, 0.0, 1.0));
    const float shadow = receivesShadow
        ? SampleDirectionalShadow(worldPos, normal)
        : 1.0f;
    float3 directional;
    float3 local;
    if (material.ShadingModel == MATERIAL_SHADING_MODEL_TOON_LIT)
    {
        directional = RVX_EvaluateToonDirectLight(
            normal,
            viewDir,
            SafeNormalize(-LightDirection, float3(0.0, 1.0, 0.0)),
            albedoAO.rgb,
            DirectionalLightColor * max(DirectionalLightIntensity, 0.0),
            shadow,
            material.ToonBands,
            material.ToonSpecularThreshold,
            material.ToonRimStrength,
            material.ToonShadowTint.xyz);
        local = EvaluateToonClusteredLocalLights(
            pixel, normal, viewDir, worldPos, albedoAO.rgb, material,
            receivesShadow);
    }
    else
    {
        directional = EvaluatePBRWithExtensions(
            normal, viewDir, SafeNormalize(-LightDirection, float3(0.0, 1.0, 0.0)),
            albedoAO.rgb, metallic, roughness,
            indexOfRefraction,
            specularFactor, specularColor, clearcoatFactor, clearcoatRoughness, normal,
            DirectionalLightColor * max(DirectionalLightIntensity, 0.0), shadow);
        if (thinLeaf)
        {
            directional += RVXLeafTransmittance(albedoAO.rgb, normal, viewDir,
                SafeNormalize(-LightDirection, float3(0.0, 1.0, 0.0)),
                DirectionalLightColor * max(DirectionalLightIntensity, 0.0), shadow);
        }
        local = EvaluateClusteredLocalLights(
            pixel, normal, viewDir, worldPos, albedoAO.rgb, metallic, roughness,
            indexOfRefraction,
            specularFactor, specularColor, clearcoatFactor, clearcoatRoughness,
            receivesShadow);
    }
    const float screenAmbientOcclusion = RVX_SaturateAmbientOcclusion(
        AmbientOcclusionTexture.Load(int3(pixel, 0)));
    const EnvironmentIBLResult ambient = EvaluateEnvironmentIBL(
        worldPos, normal, viewDir, albedoAO.rgb, metallic, roughness, indexOfRefraction,
        specularFactor, specularColor, clearcoatFactor, clearcoatRoughness,
        saturate(albedoAO.a), screenAmbientOcclusion);
    const float3 clearcoatTransmission = 1.0 - EvaluateClearcoatFresnel(
        normal, viewDir, clearcoatFactor);
    HDRSceneColor[pixel] = float4(
        (directional + local + ambient.total + emissive * clearcoatTransmission) *
            preExposure,
        1.0);
    BaseIndirectSpecular[pixel] = float4(
        ambient.specular.selectedBaseline * preExposure, 1.0f);
#if RVX_GI_GGX_COAT == 1 && defined(RVX_DIFFUSE_GI_SURFACE_EXPORTS) && RVX_DIFFUSE_GI_SURFACE_EXPORTS == 1
    // A negative marker distinguishes a measured coat weight from legacy
    // alpha=1. RGB remains the complete split-sum response consumed by SSR.
    const float selectedTag = ambient.specular.selectedLobe == 2u &&
        material.ShadingModel == MATERIAL_SHADING_MODEL_STANDARD_LIT && clearcoatFactor > 0.0
        ? -clearcoatFactor : 1.0;
    SpecularResponse[pixel] = float4(ambient.specular.selectedResponse, selectedTag);
#else
    SpecularResponse[pixel] = float4(ambient.specular.selectedResponse, 1.0f);
#endif
#if defined(RVX_DIFFUSE_GI_SURFACE_EXPORTS)
    // Keep the exact AO/floor term that HDR already contains separate from
    // the material response. Traced visibility must not receive GTAO again.
    if (material.ShadingModel == MATERIAL_SHADING_MODEL_STANDARD_LIT)
    {
        BaseIndirectDiffuse[pixel] = float4(ambient.diffuseBaseline * preExposure, 1.0);
        DiffuseResponse[pixel] = float4(ambient.diffuseResponse, 1.0);
    }
#endif
    if (ambient.specular.selectedLobe != 0u)
    {
        // Factor-only Deferred shares the base normal; preserve the original
        // oct encoding instead of quantizing it again. GBuffer1 is unchanged.
        ReflectionGuide[pixel] = float4(normalRoughnessMetallic.xy,
            ambient.specular.selectedRoughness,
            float(ambient.specular.selectedLobe));
    }
}
