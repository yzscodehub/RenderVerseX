// =============================================================================
// FroxelVolumetricLighting.hlsl
//
// Concrete four-stage froxel primitive.  The descriptor ABI is intentionally
// closed and matches PipelineCache::CreateFroxelVolumetricPipelineLayout():
// injection -> front-to-back Z integration -> temporal resolve -> HDR
// composite.  All stages use pre-cooked compute programs; no source compiler
// path exists at runtime.
// =============================================================================

// This program is compiled with Volumetric as its source directory by the
// runtime shader loader. Keep shared includes source-relative so DXC,
// glslang, and cooked compilation all resolve the same files without a
// caller-specific shader-root search path.
#if !defined(RVX_FROXEL_VOLUME_LAYOUT) || RVX_FROXEL_VOLUME_LAYOUT != 2
#error Froxel lighting requires the cascade and exposure resource layout.
#endif

#include "../Include/BRDF.hlsli"
#include "../Include/Exposure.hlsli"
#include "../Include/Lighting.hlsli"

cbuffer FroxelVolumetricConstants : register(b0)
{
    float4x4 FroxelInverseViewProjection;
    float4 FroxelCameraPosition_NearPlane;
    float4 FroxelCameraForward_FarPlane;
    // xy = full resolution, zw = reciprocal full resolution.
    float4 FroxelOutputSize_InvOutputSize;
    // xy = froxel xy dimensions, z = depth slices, w = tile pixels.
    float4 FroxelGridSize_TilePixels;
    // x = density, y = anisotropy, z = max distance, w = temporal blend.
    float4 FroxelScattering;
    // x = height-fog base metres, y = height falloff per metre,
    // z = frame sequence low bits, w = use committed temporal history.
    float4 FroxelHeightFog_Temporal;
    // x = directional shadow enabled, y = local shadow enabled,
    // z = reverse-Z device depth, w = history reset mask.
    float4 FroxelShadowFlags;
    // Append-only CSM payload. The first 176 bytes retain their original ABI.
    float4x4 FroxelDirectionalViewProjections[4];
    float4 FroxelDirectionalSplitDepths; // absolute camera-forward metres
    float4 FroxelDirectionalParams; // x = count, y = depth bias, z = blend ratio, w = reserved
};

// This declaration mirrors Render::LightConstants and is deliberately a
// uniform-buffer view of the frozen lighting plan, never a mutable global.
cbuffer FroxelLightConstants : register(b4)
{
    float4 FroxelMainLightDirection_Intensity;
    uint4 FroxelMainLightColor_ShadowMapIndexBits;
    float4x4 FroxelMainLightSpaceMatrix;
    uint FroxelNumPointLights;
    uint FroxelNumSpotLights;
    float2 FroxelLightPadding;
    float4x4 FroxelLocalShadowViewProjections[32];
    uint FroxelLocalShadowPageCount;
    float FroxelLocalShadowInvResolution;
    float FroxelLocalShadowDepthBias;
    float FroxelLocalShadowNormalBias;
};

cbuffer FroxelClusterConstants : register(b7)
{
    float4 FroxelClusterSize;
    float4 FroxelClusterScreenParams;
    float4x4 FroxelClusterInverseProjection;
};

struct FroxelGPUCluster
{
    uint offset;
    uint count;
    uint pointCount;
    uint spotCount;
};

Texture2D<float> FroxelDeviceDepth : register(t1);
Texture2DArray<float> FroxelDirectionalShadowMap : register(t2);
Texture2DArray<float> FroxelLocalShadowAtlas : register(t3);
StructuredBuffer<PointLight> FroxelPointLights : register(t5);
StructuredBuffer<SpotLight> FroxelSpotLights : register(t6);
StructuredBuffer<FroxelGPUCluster> FroxelClusterData : register(t8);
StructuredBuffer<uint> FroxelClusterLightIndices : register(t9);
Texture3D<float4> FroxelInput : register(t10);
Texture3D<float4> FroxelHistory : register(t11);
[[vk::image_format("rgba16f")]]
RWTexture3D<float4> FroxelOutput : register(u12);
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> FroxelHDRSceneOutput : register(u13);
Texture2D<float4> FroxelHDRSceneInput : register(t14);
SamplerState FroxelLinearClampSampler : register(s15);
StructuredBuffer<RVXExposureState> FroxelExposureStateBuffer : register(t16);

static const uint RVX_FROXEL_MAX_LIGHTS_PER_CELL = 100u;
static const float RVX_FROXEL_MIN_DISTANCE = 0.001f;

float3 FroxelSafeNormalize(float3 value, float3 fallback)
{
    const float lengthSquared = dot(value, value);
    return lengthSquared > 1.0e-8f ? value * rsqrt(lengthSquared) : fallback;
}

float FroxelPhaseHenyeyGreenstein(float cosineTheta, float anisotropy)
{
    const float g = clamp(anisotropy, -0.95f, 0.95f);
    const float denominator = max(
        1.0f + g * g - 2.0f * g * cosineTheta,
        1.0e-4f);
    return (1.0f - g * g) /
        max(12.56637061436f * denominator * sqrt(denominator), 1.0e-4f);
}

#include "../Include/FroxelDepth.hlsli"

float FroxelSliceViewDepth(float slice)
{
    const float nearPlane = max(FroxelCameraPosition_NearPlane.w,
                                RVX_FROXEL_MIN_DISTANCE);
    const float farPlane = max(FroxelCameraForward_FarPlane.w,
                               nearPlane + RVX_FROXEL_MIN_DISTANCE);
    const float normalizedSlice =
        slice / max(FroxelGridSize_TilePixels.z, 1.0f);
    return nearPlane * pow(farPlane / nearPlane, saturate(normalizedSlice));
}

float3 FroxelViewRay(float2 uv)
{
    const float2 ndc = float2(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f);
    const float4 farWorldH = mul(
        FroxelInverseViewProjection,
        float4(ndc, FroxelShadowFlags.z > 0.5f ? 0.0f : 1.0f, 1.0f));
    // Subtract the eye in homogeneous space. A distant point has a
    // small w, not a small metric distance. Clamping w before subtracting
    // the eye would make the ray change under a common world translation.
    const float3 rayH = farWorldH.xyz - FroxelCameraPosition_NearPlane.xyz * farWorldH.w;
    const float3 rayDirection = FroxelSafeNormalize(
        rayH,
        FroxelCameraForward_FarPlane.xyz);
    return rayDirection / max(dot(rayDirection, FroxelCameraForward_FarPlane.xyz),
                              RVX_FROXEL_MIN_DISTANCE);
}

float3 FroxelWorldPosition(uint3 coordinate)
{
    const float2 uv = (float2(coordinate.xy) + 0.5f) / max(FroxelGridSize_TilePixels.xy, 1.0f.xx);
    return FroxelCameraPosition_NearPlane.xyz +
        FroxelViewRay(uv) * FroxelSliceViewDepth(float(coordinate.z) + 0.5f);
}

// Shadow visibility uses the native D32 texel. Linear filtering of depth is
// optional on Vulkan, and a filtered depth is not a filtered comparison.
// There is no receiver surface normal at a volume sample.
bool FroxelShadowAddress(float4 clip, uint2 extent, out uint2 pixel, out float depth)
{
    pixel = 0u;
    depth = 0.0f;
    if (!all(isfinite(clip)) || clip.w <= 1.0e-6f || any(extent == 0u))
        return false;

    const float3 ndc = clip.xyz / clip.w;
    const float2 uv = float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f);
    if (!all(isfinite(ndc)) || any(uv < 0.0f) || any(uv > 1.0f) ||
        ndc.z < 0.0f || ndc.z > 1.0f)
        return false;

    // The closed upper edge belongs to the last texel, never extent itself.
    pixel = min(uint2(uv * float2(extent)), extent - 1u);
    depth = ndc.z;
    return true;
}

float FroxelShadowCompare(float depth, float bias, float stored)
{
    if (!isfinite(stored) || stored < 0.0f || stored > 1.0f || !isfinite(bias))
        return 1.0f;
    return depth - max(bias, 0.0f) <= stored ? 1.0f : 0.0f;
}

float FroxelDirectionalCascade(float3 worldPosition, uint cascade, uint2 extent)
{
    const float4 clip = mul(FroxelDirectionalViewProjections[cascade], float4(worldPosition, 1.0f));
    uint2 pixel;
    float depth;
    if (!FroxelShadowAddress(clip, extent, pixel, depth))
        return 1.0f;
    const float stored = FroxelDirectionalShadowMap.Load(int4(pixel, cascade, 0));
    return FroxelShadowCompare(depth, FroxelDirectionalParams.y, stored);
}

float FroxelDirectionalShadow(float3 worldPosition)
{
    const float count = FroxelDirectionalParams.x;
    if (!(FroxelShadowFlags.x > 0.5f) || !all(isfinite(FroxelDirectionalParams.xyz)) ||
        count < 1.0f || count > 4.0f || count != round(count))
        return 1.0f;

    uint width, height, layers;
    FroxelDirectionalShadowMap.GetDimensions(width, height, layers);
    const uint cascadeCount = uint(count);
    if (cascadeCount > layers)
        return 1.0f;

    // Match the surface CSM's camera-forward distance in metres. The
    // froxel grid end is a fog setting, not the end of the last cascade.
    const float3 forward = FroxelSafeNormalize(
        FroxelCameraForward_FarPlane.xyz, float3(0.0f, 0.0f, -1.0f));
    const float viewDepth = dot(worldPosition - FroxelCameraPosition_NearPlane.xyz, forward);
    float previous = FroxelCameraPosition_NearPlane.w;
    if (!isfinite(viewDepth) || !isfinite(previous) || previous <= 0.0f)
        return 1.0f;

    uint cascade = 0u;
    float fadeDistance = 0.0f;
    [unroll]
    for (uint i = 0u; i < 4u; ++i)
    {
        if (i < cascadeCount)
        {
            const float split = FroxelDirectionalSplitDepths[i];
            if (!isfinite(split) || split <= previous)
                return 1.0f;
            if (viewDepth > split)
                cascade = i + 1u;
            else if (cascade == i)
                fadeDistance = (split - previous) * saturate(FroxelDirectionalParams.z);
            previous = split;
        }
    }
    if (cascade >= cascadeCount)
        return 1.0f;

    const uint2 extent = uint2(width, height);
    float shadow = FroxelDirectionalCascade(worldPosition, cascade, extent);
    if (cascade + 1u < cascadeCount && fadeDistance > 1.0e-5f)
    {
        const float start = FroxelDirectionalSplitDepths[cascade] - fadeDistance;
        if (viewDepth >= start)
        {
            float t = saturate((viewDepth - start) / fadeDistance);
            t = t * t * (3.0f - 2.0f * t);
            shadow = lerp(shadow, FroxelDirectionalCascade(worldPosition, cascade + 1u, extent), t);
        }
    }
    return shadow;
}

// Same cube-face sequence and tie breaks as RVX_SelectPointShadowFace.
uint FroxelPointFace(float3 lightToReceiver)
{
    const float3 axis = abs(lightToReceiver);
    if (axis.x >= axis.y && axis.x >= axis.z)
        return lightToReceiver.x >= 0.0f ? 0u : 1u;
    if (axis.y >= axis.z)
        return lightToReceiver.y >= 0.0f ? 2u : 3u;
    return lightToReceiver.z >= 0.0f ? 4u : 5u;
}

float FroxelLocalShadow(int firstPage, uint face, uint faces, float3 worldPosition)
{
    if (!(FroxelShadowFlags.y > 0.5f) || firstPage < 0 ||
        FroxelLocalShadowPageCount > 32u || uint(firstPage) >= FroxelLocalShadowPageCount ||
        !isfinite(FroxelLocalShadowInvResolution) || FroxelLocalShadowInvResolution <= 0.0f)
        return 1.0f;
    // A point light needs all six consecutive pages. Physical array padding
    // does not grant additional pages to a partially populated atlas.
    if (face >= faces || faces > FroxelLocalShadowPageCount - uint(firstPage))
        return 1.0f;
    uint width, height, layers;
    FroxelLocalShadowAtlas.GetDimensions(width, height, layers);
    if (FroxelLocalShadowPageCount > layers)
        return 1.0f;

    const uint page = uint(firstPage) + face;
    const float4 clip = mul(FroxelLocalShadowViewProjections[page], float4(worldPosition, 1.0f));
    uint2 pixel;
    float depth;
    if (!FroxelShadowAddress(clip, uint2(width, height), pixel, depth))
        return 1.0f;
    const float stored = FroxelLocalShadowAtlas.Load(int4(pixel, page, 0));
    return FroxelShadowCompare(depth, FroxelLocalShadowDepthBias, stored);
}

float3 FroxelPointContribution(PointLight light, float3 worldPosition, float3 viewDirection)
{
    const float3 lightVector = light.position - worldPosition;
    const float distanceToLight = length(lightVector);
    if (distanceToLight <= RVX_FROXEL_MIN_DISTANCE ||
        distanceToLight >= light.range || light.range <= RVX_FROXEL_MIN_DISTANCE)
    {
        return 0.0f.xxx;
    }
    const float phase = FroxelPhaseHenyeyGreenstein(
        dot(viewDirection, lightVector / distanceToLight), FroxelScattering.y);
    const float attenuation = AttenuatePoint(distanceToLight, light.range) *
        FroxelLocalShadow(light.shadowMapIndex, FroxelPointFace(-lightVector), 6u, worldPosition);
    return light.color * max(light.intensity, 0.0f) * attenuation * phase;
}

float3 FroxelSpotContribution(SpotLight light, float3 worldPosition, float3 viewDirection)
{
    const float3 lightVector = light.position - worldPosition;
    const float distanceToLight = length(lightVector);
    if (distanceToLight <= RVX_FROXEL_MIN_DISTANCE ||
        distanceToLight >= light.range || light.range <= RVX_FROXEL_MIN_DISTANCE)
    {
        return 0.0f.xxx;
    }
    const float3 directionToReceiver = -lightVector / distanceToLight;
    const float cone = AttenuateSpot(
        directionToReceiver, FroxelSafeNormalize(light.direction, float3(0.0f, -1.0f, 0.0f)),
        light.innerConeAngle, light.outerConeAngle);
    const float phase = FroxelPhaseHenyeyGreenstein(
        dot(viewDirection, -directionToReceiver), FroxelScattering.y);
    const float attenuation = AttenuatePoint(distanceToLight, light.range) * cone *
        FroxelLocalShadow(light.shadowMapIndex, 0u, 1u, worldPosition);
    return light.color * max(light.intensity, 0.0f) * attenuation * phase;
}

// The froxel grid covers the same viewport as the light grid, but its
// logarithmic slices end at the fog limit, not necessarily the camera far plane.
bool FroxelClusterIndex(uint2 coordinate, float3 worldPosition, out uint index)
{
    index = 0u;
    if (!all(isfinite(FroxelClusterSize)) || !all(isfinite(FroxelClusterScreenParams)) ||
        any(FroxelClusterSize < 1.0f) || any(FroxelClusterSize > 1048576.0f) ||
        any(FroxelClusterSize != round(FroxelClusterSize)) ||
        any(FroxelClusterScreenParams.xy < 1.0f) ||
        any(FroxelClusterScreenParams.xy != FroxelOutputSize_InvOutputSize.xy) ||
        FroxelClusterScreenParams.z <= 0.0f ||
        FroxelClusterScreenParams.w <= FroxelClusterScreenParams.z)
        return false;

    // ClusteredLighting caps the product at 2^20. Divide before multiplying
    // so corrupt dimensions cannot wrap an index back into the buffer.
    const uint4 size = uint4(FroxelClusterSize);
    if (size.x > size.w / size.y)
        return false;
    const uint plane = size.x * size.y;
    if (size.z > size.w / plane || plane * size.z != size.w)
        return false;

    const float nearPlane = max(FroxelClusterScreenParams.z, 0.0001f);
    const float farPlane = max(FroxelClusterScreenParams.w, nearPlane + 0.0001f);
    const float3 forward = FroxelSafeNormalize(
        FroxelCameraForward_FarPlane.xyz, float3(0.0f, 0.0f, -1.0f));
    const float viewDepth = dot(worldPosition - FroxelCameraPosition_NearPlane.xyz, forward);
    if (!isfinite(viewDepth) || viewDepth <= nearPlane || viewDepth >= farPlane)
        return false;

    const float normalized = log(viewDepth / nearPlane) / max(log(farPlane / nearPlane), 0.0001f);
    if (!isfinite(normalized))
        return false;
    // Use the same continuous viewport center as FroxelWorldPosition.
    const float2 uv = (float2(coordinate) + 0.5f) / max(FroxelGridSize_TilePixels.xy, 1.0f.xx);
    const uint2 cell = min(uint2(saturate(uv) * float2(size.xy)), size.xy - 1u);
    const uint slice = min(uint(saturate(normalized) * float(size.z)), size.z - 1u);
    index = cell.x + cell.y * size.x + slice * plane;

    uint capacity, stride;
    FroxelClusterData.GetDimensions(capacity, stride);
    return stride == 16u && size.w <= capacity && index < size.w;
}

bool FroxelTryClusterLights(uint2 coordinate, float3 worldPosition, float3 viewDirection,
                            uint points, uint spots, out float3 radiance)
{
    radiance = 0.0f.xxx;
    uint clusterIndex;
    if (!FroxelClusterIndex(coordinate, worldPosition, clusterIndex))
        return false;

    const FroxelGPUCluster cluster = FroxelClusterData[clusterIndex];
    uint capacity, stride;
    FroxelClusterLightIndices.GetDimensions(capacity, stride);
    if (stride != 4u || cluster.count > RVX_FROXEL_MAX_LIGHTS_PER_CELL ||
        cluster.pointCount > points || cluster.spotCount > spots ||
        cluster.count != cluster.pointCount + cluster.spotCount ||
        cluster.offset > capacity || cluster.count > capacity - cluster.offset)
        return false;

    // The CPU emits ascending point IDs followed by ascending spot IDs.
    // Empty cells are valid. Never add a partial cell to the linear fallback.
    uint previous = 0u;
    [loop]
    for (uint i = 0u; i < cluster.count; ++i)
    {
        const uint packed = FroxelClusterLightIndices[cluster.offset + i];
        const uint lightIndex = packed & 0xffffu;
        const uint lightType = packed >> 16u;
        if (i != 0u && packed <= previous)
            return false;
        previous = packed;
        if (i < cluster.pointCount)
        {
            if (lightType != 0u || lightIndex >= points)
                return false;
            radiance += FroxelPointContribution(FroxelPointLights[lightIndex], worldPosition, viewDirection);
        }
        else
        {
            if (lightType != 1u || lightIndex >= spots)
                return false;
            radiance += FroxelSpotContribution(FroxelSpotLights[lightIndex], worldPosition, viewDirection);
        }
    }
    return true;
}

float3 FroxelEvaluateLocalLighting(uint3 coordinate, float3 worldPosition, float3 viewDirection)
{
    // Match the deferred linear route, additionally bounding each access
    // by its actual SRV. Disabled cluster bindings contain a zero grid.
    uint pointCapacity, pointStride, spotCapacity, spotStride;
    FroxelPointLights.GetDimensions(pointCapacity, pointStride);
    FroxelSpotLights.GetDimensions(spotCapacity, spotStride);
    const uint points = pointStride == 48u ? min(min(FroxelNumPointLights, pointCapacity), 256u) : 0u;
    const uint spots = spotStride == 64u ? min(min(FroxelNumSpotLights, spotCapacity), 128u) : 0u;
    if (points == 0u && spots == 0u)
        return 0.0f.xxx;

    float3 radiance;
    if (FroxelTryClusterLights(coordinate.xy, worldPosition, viewDirection, points, spots, radiance))
        return radiance;

    radiance = 0.0f.xxx;
    [loop]
    for (uint p = 0u; p < points; ++p)
        radiance += FroxelPointContribution(FroxelPointLights[p], worldPosition, viewDirection);
    [loop]
    for (uint s = 0u; s < spots; ++s)
        radiance += FroxelSpotContribution(FroxelSpotLights[s], worldPosition, viewDirection);
    return radiance;
}

[numthreads(4, 4, 4)]
void CSInjectFroxels(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint3 extent = uint3(
        uint(FroxelGridSize_TilePixels.x),
        uint(FroxelGridSize_TilePixels.y),
        uint(FroxelGridSize_TilePixels.z));
    if (any(dispatchThreadId >= extent))
    {
        return;
    }

    const float3 worldPosition = FroxelWorldPosition(dispatchThreadId);
    const float3 viewDirection = FroxelSafeNormalize(
        worldPosition - FroxelCameraPosition_NearPlane.xyz,
        FroxelCameraForward_FarPlane.xyz);
    const float heightDensity = exp(-max(
        worldPosition.y - FroxelHeightFog_Temporal.x, 0.0f) *
        max(FroxelHeightFog_Temporal.y, 0.0f));
    const float density = max(FroxelScattering.x, 0.0f) * heightDensity;
    const float3 directionalDirection = FroxelSafeNormalize(
        -FroxelMainLightDirection_Intensity.xyz, float3(0.0f, 1.0f, 0.0f));
    const float directionalPhase = FroxelPhaseHenyeyGreenstein(
        dot(viewDirection, directionalDirection), FroxelScattering.y);
    const float3 directionalRadiance =
        float3(asfloat(FroxelMainLightColor_ShadowMapIndexBits.xyz)) *
        max(FroxelMainLightDirection_Intensity.w, 0.0f) *
        FroxelDirectionalShadow(worldPosition) * directionalPhase;
    const float3 localRadiance = FroxelEvaluateLocalLighting(
        dispatchThreadId, worldPosition, viewDirection);
    const float2 uv = (float2(dispatchThreadId.xy) + 0.5f) / float2(extent.xy);
    const float sliceLength = length(FroxelViewRay(uv)) *
        (FroxelSliceViewDepth(dispatchThreadId.z + 1u) - FroxelSliceViewDepth(dispatchThreadId.z));
    const float transmittance = exp(-density * sliceLength);
    FroxelOutput[dispatchThreadId] = float4(
        (directionalRadiance + localRadiance) * (1.0f - transmittance),
        transmittance);
}

[numthreads(4, 4, 1)]
void CSIntegrateFroxels(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint width = uint(FroxelGridSize_TilePixels.x);
    const uint height = uint(FroxelGridSize_TilePixels.y);
    const uint depth = uint(FroxelGridSize_TilePixels.z);
    if (dispatchThreadId.x >= width || dispatchThreadId.y >= height || depth == 0u)
    {
        return;
    }

    float3 accumulatedScattering = 0.0f.xxx;
    float accumulatedTransmittance = 1.0f;
    [loop]
    for (uint slice = 0u; slice < depth; ++slice)
    {
        const uint3 coordinate = uint3(dispatchThreadId.xy, slice);
        const float4 injected = FroxelInput.Load(int4(coordinate, 0));
        accumulatedScattering += accumulatedTransmittance * max(injected.rgb, 0.0f.xxx);
        accumulatedTransmittance *= saturate(injected.a);
        FroxelOutput[coordinate] = float4(
            accumulatedScattering, accumulatedTransmittance);
    }
}

[numthreads(4, 4, 4)]
void CSTemporalResolveFroxels(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint3 extent = uint3(
        uint(FroxelGridSize_TilePixels.x),
        uint(FroxelGridSize_TilePixels.y),
        uint(FroxelGridSize_TilePixels.z));
    if (any(dispatchThreadId >= extent))
    {
        return;
    }

    const float4 current = FroxelInput.Load(int4(dispatchThreadId, 0));
    const bool useHistory = FroxelHeightFog_Temporal.w > 0.5f &&
        FroxelShadowFlags.w == 0.0f;
    // A reset candidate deliberately has no initialized prior allocation. Do
    // not merely zero its blend weight after an unconditional load: doing so
    // would still read undefined Texture3D data on the first rendered frame.
    const float4 history = useHistory
        ? FroxelHistory.Load(int4(dispatchThreadId, 0)) : current;
    const float historyWeight = useHistory ? saturate(FroxelScattering.w) : 0.0f;
    const float3 scatteringClamp = max(current.rgb * 2.0f + 1.0e-4f, 1.0e-4f.xxx);
    const float3 clampedHistory = clamp(history.rgb, 0.0f.xxx, scatteringClamp);
    FroxelOutput[dispatchThreadId] = float4(
        lerp(current.rgb, clampedHistory, historyWeight),
        lerp(saturate(current.a), saturate(history.a), historyWeight));
}

[numthreads(8, 8, 1)]
void CSCompositeFroxels(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint width = uint(FroxelOutputSize_InvOutputSize.x);
    const uint height = uint(FroxelOutputSize_InvOutputSize.y);
    if (dispatchThreadId.x >= width || dispatchThreadId.y >= height)
    {
        return;
    }

    const float2 uv = (float2(dispatchThreadId.xy) + 0.5f) *
        FroxelOutputSize_InvOutputSize.zw;
    const float deviceDepth = FroxelDeviceDepth.Load(int3(dispatchThreadId.xy, 0));
    const float2 nearFar = float2(FroxelCameraPosition_NearPlane.w, FroxelCameraForward_FarPlane.w);
    const float4 worldPosition = mul(FroxelInverseViewProjection,
        float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, deviceDepth, 1.0f));
    const float depth = abs(worldPosition.w) > 1.0e-8f
        ? dot(worldPosition.xyz / worldPosition.w - FroxelCameraPosition_NearPlane.xyz,
              FroxelCameraForward_FarPlane.xyz)
        : nearFar.y;
    const float slice = RVXFroxelLogSlice(depth, nearFar, uint(FroxelGridSize_TilePixels.z));
    const float4 volume = FroxelInput.SampleLevel(
        FroxelLinearClampSampler, float3(uv, slice), 0.0f);
    // History stores scene-linear in-scattering. The opaque scene was
    // already pre-exposed with this producer state. Do not scale it twice
    // or apply exposure to either transmittance or surface coverage.
    const RVXExposureState producer = FroxelExposureStateBuffer[0];
    if (!RVXExposureStateIsValid(producer))
    {
        FroxelHDRSceneOutput[dispatchThreadId.xy] = float4(0.0f, 0.0f, 0.0f, 1.0f);
        return;
    }
    const float4 scene = FroxelHDRSceneInput.Load(int3(dispatchThreadId.xy, 0));
    const float3 inScattering = max(volume.rgb, 0.0f.xxx) * RVXExposureProducerScale(producer);
    FroxelHDRSceneOutput[dispatchThreadId.xy] = float4(
        max(scene.rgb, 0.0f.xxx) * saturate(volume.a) + inScattering, scene.a);
}
