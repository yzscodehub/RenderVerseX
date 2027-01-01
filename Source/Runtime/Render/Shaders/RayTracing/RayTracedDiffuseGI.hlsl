#include "DiffuseGITransport.hlsli"
#include "RayTracingSceneMetadata.hlsli"
#include "../Include/BRDF.hlsli"
#include "../Include/Exposure.hlsli"
#include "../Include/NormalMapEncoding.hlsli"

#ifndef RVX_SCENE_GI
#define RVX_SCENE_GI 0
#endif
#ifndef RVX_SCENE_GI_SCREEN
#define RVX_SCENE_GI_SCREEN 0
#endif
#ifndef RVX_SCENE_GI_ADAPTIVE
#define RVX_SCENE_GI_ADAPTIVE 0
#endif
#ifndef RVX_SCENE_GI_RADIANCE_CACHE
#define RVX_SCENE_GI_RADIANCE_CACHE 0
#endif
#ifndef RVX_SCENE_GI_SURFACE_CACHE
#define RVX_SCENE_GI_SURFACE_CACHE 0
#endif
#ifndef RVX_SCENE_GI_GATHER
#define RVX_SCENE_GI_GATHER 0
#endif
#if RVX_SCENE_GI_GATHER
#include "SceneGIProbeGrid.hlsli"
#endif
#if RVX_SCENE_GI
#include "../Include/Lighting.hlsli"
#include "../Include/SurfaceTransport.hlsli"
#include "../Include/SolidBoxTransport.hlsli"
#include "SceneGIProbePlan.hlsli"
#include "SceneGIStorage.hlsli"
#endif

#ifndef RVX_GI_POINT_BOUNCE_REFERENCE
#define RVX_GI_POINT_BOUNCE_REFERENCE 0
#endif
#ifndef RVX_GI_SEPARATE_POINT
#define RVX_GI_SEPARATE_POINT 0
#endif
#if RVX_GI_SEPARATE_POINT && RVX_GI_POINT_BOUNCE_REFERENCE
#error Layered transport requires the scene point-light set
#endif

#ifndef RVX_GI_GGX_COAT
#define RVX_GI_GGX_COAT 0
#endif
#if RVX_GI_GGX_COAT == 1 && !RVX_GI_SEPARATE_POINT && !RVX_GI_POINT_BOUNCE_REFERENCE
#define RVX_GI_SAMPLE_COAT 1
#include "ClearcoatTransport.hlsli"
#else
#define RVX_GI_SAMPLE_COAT 0
#endif

RaytracingAccelerationStructure GIScene : register(t0);
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> GIOutput : register(u1);
#if RVX_GI_SEPARATE_POINT
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> GIPointOutput : register(u782);
#endif
Texture2D<float> GIDepth : register(t2);
Texture2D<float4> GINormal : register(t3);
TextureCube<float4> GIEnvironment : register(t4);
SamplerState GIEnvironmentSampler : register(s5);
cbuffer GIConstants : register(b6)
{
    float4x4 GIInverseViewProjection;
    float4 GICameraAndDistance;
    uint4 GIExtentSamplesSeed;
    float4 GIEnvironmentAndBias; // intensity, normal bias, ray min T, depth clear
#if RVX_SCENE_GI
    uint4 GIPointLightHeader; // version, sequence low/high, directional flags
    uint4 GIScenePointMask[2];
    uint4 GISceneSpotMask;
    uint4 GISceneLimits; // segment limit, sampling flags, version, optional screen tag
#if RVX_SCENE_GI_SCREEN
    float4x4 GIScreenViewProjection;
#elif RVX_SCENE_GI_SURFACE_CACHE
    uint4 GISurfaceControl;
    uint4 GISurfaceStamp;
#elif RVX_SCENE_GI_RADIANCE_CACHE
    uint4 GIRadianceControl;
    uint4 GIRadianceStamp;
#elif RVX_SCENE_GI_ADAPTIVE
    uint4 GIAdaptiveControl;
#endif
#elif RVX_GI_POINT_BOUNCE_REFERENCE
    uint4 GIPointHeader; // magic, frame sequence low/high, fixed-point scale
    float4 GIPointPositionRange;
    float4 GIPointColorCandela;
    float4 GIPointReceiverCenter;
    float4 GIPointReceiverHalfExtent;
    float4 GIPointReceiverNormalCos;
    float4 GIPointRightPlane;
#else
    uint4 GIPointLightHeader; // magic, frame sequence low/high, light count
    float4 GIPointLightPositionsAndRanges[2];
    float4 GIPointLightColorsAndCandela[2];
#endif
};
StructuredBuffer<RVXExposureState> GIExposure : register(t7);
StructuredBuffer<RayTracingInstanceMaterialMetadata> GIMaterials : register(t8);
StructuredBuffer<RayTracingInstanceAlphaMetadata> GIGeometry : register(t9);
#if RVX_SCENE_GI
RWByteAddressBuffer GIDiagnostics : register(u10);
Texture2D<float4> GIReceiverResponse : register(t11);
#if RVX_SCENE_GI_GATHER
Texture2D<uint4> GIProbePlan : register(t12);
Texture2D<uint> GIProbeIdentity : register(t13);
#else
Texture2D<float4> GIReflectionGuide : register(t12);
Texture2D<float4> GISpecularResponse : register(t13);
#endif
#if RVX_SCENE_GI_SCREEN
Texture2D<float4> GIScreenBase : register(t18);
Texture2D<float4> GIScreenEmission : register(t19);
Texture2D<uint> GIScreenIdentity : register(t20);
StructuredBuffer<uint4> GIScreenSlots : register(t21);
#endif
Texture2D<float4> GITextures[640] : register(t0, space1);
ByteAddressBuffer GIIndices[640] : register(t0, space2);
ByteAddressBuffer GIUVs[640] : register(t640, space2);
ByteAddressBuffer GINormals[640] : register(t1280, space2);
ByteAddressBuffer GITangents[640] : register(t1920, space2);
static const uint RVX_GI_TEXTURE_LIMIT = 640u;
static const uint RVX_GI_GEOMETRY_LIMIT = 640u;
#else
static const uint RVX_GI_TEXTURE_LIMIT = 256u;
static const uint RVX_GI_GEOMETRY_LIMIT = 128u;
Texture2D<float4> GITextures[256] : register(t10);
ByteAddressBuffer GIIndices[128] : register(t266);
ByteAddressBuffer GIUVs[128] : register(t394);
ByteAddressBuffer GINormals[128] : register(t522);
ByteAddressBuffer GITangents[128] : register(t650);
RWByteAddressBuffer GIDiagnostics : register(u778);
Texture2D<float4> GIReceiverResponse : register(t779);
Texture2D<float4> GIReflectionGuide : register(t780);
Texture2D<float4> GISpecularResponse : register(t781);
#endif

#if RVX_SCENE_GI_ADAPTIVE
#include "SceneGIAdaptive.hlsli"
#endif
#if RVX_SCENE_GI_RADIANCE_CACHE
#include "SceneGIRadianceCache.hlsli"
#endif
#if RVX_SCENE_GI_SURFACE_CACHE
#include "SceneGISurfaceCache.hlsli"
#define RVX_SURFACE_PARAM , float3 preparedUV = float3(0, 0, 0)
#define RVX_SURFACE_ARG , preparedUV
#else
#define RVX_SURFACE_PARAM
#define RVX_SURFACE_ARG
#endif

struct GIResolvedSurface
{
    float3 position;
    float3 normal;
    float3 diffuse;
    float3 emission;
    float3 transmission;
#if RVX_SCENE_GI
    RVXTransportSurface material;
    uint materialFlags;
    bool unlit;
#endif
};

static const uint GI_MISS = 0u;
static const uint GI_DIFFUSE = 1u;
static const uint GI_TRANSMISSION = 2u;

// Validate both lobes in the hit shader. Only the selected transport
// coefficient crosses the TraceRay boundary (14 dwords, all full precision).
struct GIPayload
{
    float3 position;
    float3 normal;
    float3 transport;
    float3 emission;
    uint hit;
    uint valid;
#if RVX_SCENE_GI
    uint sceneSeed;
    uint sceneMode;
    float3 direct;
    float3 selected;
    uint lightIndex;
    uint instance;
    float4 volume;
    float attenuationDistance;
    uint sceneFlags;
#if RVX_SCENE_GI_RADIANCE_CACHE
    uint primitive;
#endif
#endif
};
#if RVX_SCENE_GI
static const uint RVX_SCENE_RADIANCE = 0u;
static const uint RVX_SCENE_SHADE = 1u;
static const uint RVX_SCENE_VISIBILITY = 2u;
static const uint RVX_SCENE_EXIT = 3u;
static const uint RVX_SCENE_SOLID_HIT = 1u;
static const uint RVX_SCENE_SOLID_ENTRY = 2u;
static const uint RVX_SCENE_EVALUATED_LIGHTS = 4u;
#if RVX_SCENE_GI_ADAPTIVE
static const uint RVX_ADAPTIVE_BOUNDARY = 32u;
#endif
#if RVX_SCENE_GI_RADIANCE_CACHE
static const uint RVX_SCENE_CACHEABLE = 8u;
static const uint RVX_SCENE_FRONT = 16u;
#endif
#endif

#if RVX_SCENE_GI_ORDERED_MATH
// Evaluate the cancelling depth and translation terms first. A general
// matrix multiply can reassociate the row differently across RT pipelines,
// moving the ray origin even with identical depth, jitter and view data.
float4 GISceneUnproject(float2 uv, float depth)
{
    precise float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    precise float4 world;
    [unroll] for (uint i = 0; i < 4u; ++i)
    {
        const float4 row = GIInverseViewProjection[i];
        precise float z = mad(row.z, depth, row.w);
        precise float y = mad(row.y, ndc.y, z);
        world[i] = mad(row.x, ndc.x, y);
    }
    return world;
}
#endif

uint GIHash(uint value)
{
    value ^= value >> 16; value *= 0x7feb352du;
    value ^= value >> 15; value *= 0x846ca68bu;
    return value ^ (value >> 16);
}

#if defined(RVX_SCENE_GI_BANDS)
// The full-density Vulkan program reserves only GISceneLimits.w.
// Absolute pixels drive all seeds, GBuffer reads, outputs and fault IDs.
bool GIHasTraceBand()
{
    return (GISceneLimits.w & 0xfffffff8u) == 0x564b4200u;
}

uint GITraceBandRow(uint index)
{
    return GIExtentSamplesSeed.y * index / 8u;
}

uint2 GIAbsolutePixel()
{
    const uint first = GIHasTraceBand() ? GITraceBandRow(GISceneLimits.w & 7u) : 0u;
    return DispatchRaysIndex().xy + uint2(0u, first);
}
#else
#define GIAbsolutePixel() DispatchRaysIndex().xy
#endif

bool GIInvalid(uint category)
{
    GIDiagnostics.InterlockedOr(16,category);
    uint2 pixel=GIAbsolutePixel();
    uint ignored;
    GIDiagnostics.InterlockedCompareExchange(20,0,1u+pixel.x+(pixel.y<<16),ignored);
    return false;
}

bool GIInvalidMaterial(uint category, float value)
{
    GIDiagnostics.InterlockedOr(16,category);
    uint2 pixel=GIAbsolutePixel();
    uint original;
    GIDiagnostics.InterlockedCompareExchange(20,0,1u+pixel.x+(pixel.y<<16),original);
    if(original==0) {GIDiagnostics.Store(24,InstanceID());GIDiagnostics.Store(28,asuint(value));}
    return false;
}

bool GILoadIndices(RayTracingInstanceAlphaMetadata g, out uint3 indices)
{
    indices = 0;
    if (g.IndexBufferTableIndex >= RVX_GI_GEOMETRY_LIMIT || (g.Flags & RT_ALPHA_HAS_INDEX_BUFFER) == 0 ||
        g.IndexElementOffset > 0xfffffffdu ||
        PrimitiveIndex() > (0xffffffffu - g.IndexElementOffset - 2u) / 3u) return GIInvalid(2);
    uint first = g.IndexElementOffset + PrimitiveIndex() * 3u;
    uint size; GIIndices[NonUniformResourceIndex(g.IndexBufferTableIndex)].GetDimensions(size);
    bool wide = (g.Flags & RT_ALPHA_INDEX_FORMAT_UINT32) != 0;
    uint stride = wide ? 4u : 2u;
    if ((!wide && (g.Flags & RT_ALPHA_INDEX_FORMAT_UINT16) == 0) ||
        size < stride * 3u || first > size / stride - 3u) return GIInvalid(2);
    if (wide)
    {
        // first <= size / 4 - 3 above proves the full triangle fits.
        uint3 values = GIIndices[NonUniformResourceIndex(g.IndexBufferTableIndex)].Load3(first * 4u);
        if (any(values > 0xffffffffu - g.BaseVertex)) return GIInvalid(2);
        indices = values + g.BaseVertex;
        return true;
    }
    for (uint i = 0; i < 3; ++i)
    {
        uint address = (first + i) * stride;
        if ((address & ~3u) > size - 4u) return GIInvalid(2);
        uint value = GIIndices[NonUniformResourceIndex(g.IndexBufferTableIndex)].Load(address & ~3u);
        value = (value >> ((address & 2u) * 8u)) & 0xffffu;
        if (value > 0xffffffffu - g.BaseVertex) return GIInvalid(2);
        indices[i] = value + g.BaseVertex;
    }
    return true;
}

int GIWrap(int value, int extent, bool clampEdge, bool mirror)
{
    if (clampEdge) return clamp(value, 0, extent - 1);
    int period = mirror ? extent * 2 : extent;
    // GISample normalizes each coordinate to one period before computing
    // its nearest or bilinear texels. Only the outermost tap can wrap.
    int wrapped = value < 0 ? value + period : (value >= period ? value - period : value);
    return mirror && wrapped >= extent ? period - wrapped - 1 : wrapped;
}

bool GISample(uint index, RayTracingMaterialTextureSamplingMetadata sampling,
    RayTracingInstanceAlphaMetadata geometry, uint3 indices, float3 bary, out float4 value RVX_SURFACE_PARAM)
{
    value = 0;
    if (index >= RVX_GI_TEXTURE_LIMIT || geometry.UVBufferTableIndex >= RVX_GI_GEOMETRY_LIMIT ||
        (geometry.Flags & RT_ALPHA_HAS_UV_BUFFER) == 0 ||
        sampling.UVSet != geometry.BaseColorUVSet || (sampling.SamplerFlags & ~31u) != 0) return GIInvalid(8);
    uint bytes; GIUVs[NonUniformResourceIndex(geometry.UVBufferTableIndex)].GetDimensions(bytes);
    if (bytes < 8 || any(indices >= bytes / 8u)) return GIInvalid(8);
    float2 uv = 0;
#if RVX_SCENE_GI_SURFACE_CACHE
    if (preparedUV.z != 0.0) uv = preparedUV.xy;
    else
#endif
    for (uint i=0; i<3; ++i)
        uv += asfloat(GIUVs[NonUniformResourceIndex(geometry.UVBufferTableIndex)].Load2(indices[i]*8u)) * bary[i];
    if (!all(isfinite(uv)) || !all(isfinite(sampling.UVScale)) ||
        !all(isfinite(sampling.UVOffset)) || !isfinite(sampling.UVRotation)) return GIInvalid(8);
    float sine, cosine; sincos(sampling.UVRotation, sine, cosine);
    uv *= sampling.UVScale;
    uv = float2(cosine*uv.x-sine*uv.y, sine*uv.x+cosine*uv.y) + sampling.UVOffset;
    if (!all(isfinite(uv))) return GIInvalid(8);
    uint width, height; GITextures[NonUniformResourceIndex(index)].GetDimensions(width,height);
    if (width == 0 || height == 0 || width > 1048576 || height > 1048576) return GIInvalid(8);
    bool cs = (sampling.SamplerFlags & RT_ALPHA_WRAP_S_CLAMP) != 0;
    bool ct = (sampling.SamplerFlags & RT_ALPHA_WRAP_T_CLAMP) != 0;
    bool ms = (sampling.SamplerFlags & RT_ALPHA_WRAP_S_MIRROR) != 0;
    bool mt = (sampling.SamplerFlags & RT_ALPHA_WRAP_T_MIRROR) != 0;
    // Bound coordinates before integer conversion, preserving mirror parity.
    uv.x = cs ? saturate(uv.x) : frac(uv.x / (ms ? 2.0 : 1.0)) * (ms ? 2.0 : 1.0);
    uv.y = ct ? saturate(uv.y) : frac(uv.y / (mt ? 2.0 : 1.0)) * (mt ? 2.0 : 1.0);
    float2 p = uv * float2(width,height);
    if ((sampling.SamplerFlags & RT_ALPHA_MAG_NEAREST) != 0)
    {
        int2 q = int2(floor(p));
        value = GITextures[NonUniformResourceIndex(index)].Load(int3(
            GIWrap(q.x,width,cs,ms),GIWrap(q.y,height,ct,mt),0));
    }
    else
    {
        p -= 0.5; int2 q = int2(floor(p)); float2 f = frac(p);
        const int x0 = GIWrap(q.x, width, cs, ms);
        const int x1 = GIWrap(q.x + 1, width, cs, ms);
        const int y0 = GIWrap(q.y, height, ct, mt);
        const int y1 = GIWrap(q.y + 1, height, ct, mt);
        float4 a = GITextures[NonUniformResourceIndex(index)].Load(int3(x0, y0, 0));
        float4 b = GITextures[NonUniformResourceIndex(index)].Load(int3(x1, y0, 0));
        float4 c = GITextures[NonUniformResourceIndex(index)].Load(int3(x0, y1, 0));
        float4 d = GITextures[NonUniformResourceIndex(index)].Load(int3(x1, y1, 0));
        value = lerp(lerp(a,b,f.x),lerp(c,d,f.x),f.y);
    }
    return all(isfinite(value)) ? true : GIInvalid(8);
}

#if RVX_SCENE_GI
#include "SceneGITransport.hlsli"
#include "SceneGIMaterial.hlsli"
#include "SceneLightGI.hlsli"
#include "SceneGIHits.hlsli"
#if RVX_SCENE_GI_SCREEN
#include "SceneGIScreenRay.hlsli"
#include "SceneGIScreenHit.hlsli"
#endif
#else
bool GIResolve(BuiltInTriangleIntersectionAttributes hit, out GIResolvedSurface surface, out float alpha)
{
    surface = (GIResolvedSurface)0; alpha = 0;
    uint count,stride,geometryCount; GIMaterials.GetDimensions(count,stride);
    GIGeometry.GetDimensions(geometryCount,stride);
    uint id = InstanceID();
    if (id >= count || id >= geometryCount) return GIInvalid(1);
    RayTracingInstanceMaterialMetadata m = GIMaterials[id];
    RayTracingInstanceAlphaMetadata g = GIGeometry[id];
    // First room implementation admits resolved core texture slots and
    // factor-only extensions. Unsupported slots must not become texel-zero.
    if (m.SourceMaterialValid != 1 || (m.SourceTextureFlags & ~31u) != 0 ||
        (m.ShadingModel != 2u && m.Workflow != 0u) ||
        m.ShadingModel == 1u || m.ShadingModel > 3u ||
        !all(isfinite(m.BaseColorFactor)) || !all(isfinite(m.MaterialFactors)) ||
        !all(isfinite(m.SpecularColorAndFactor)) || !all(isfinite(m.ClearcoatAndTransmission)) ||
        !all(isfinite(m.VolumeParameters)) || !all(isfinite(m.AttenuationColor))) return GIInvalid(1);
    uint3 indices; if (!GILoadIndices(g,indices)) return false;
    float3 bary = float3(1-hit.barycentrics.x-hit.barycentrics.y,hit.barycentrics);
    if (g.NormalBufferTableIndex >= 128 || (g.Flags & RT_ALPHA_HAS_NORMAL_BUFFER) == 0) return GIInvalid(4);
    uint bytes; GINormals[NonUniformResourceIndex(g.NormalBufferTableIndex)].GetDimensions(bytes);
    if (bytes < 12 || any(indices >= bytes/12u)) return GIInvalid(4);
    float3 normal = 0;
    for (uint i=0;i<3;++i) normal += asfloat(GINormals[NonUniformResourceIndex(g.NormalBufferTableIndex)].Load3(indices[i]*12u))*bary[i];
    normal = normalize(mul(normal,(float3x3)WorldToObject3x4()));
    if (!all(isfinite(normal))) return GIInvalid(4);
    float4 base = m.BaseColorFactor, sampled;
    if ((m.Flags & RT_MATERIAL_HAS_BASE_COLOR_TEXTURE) != 0)
    {
        if (!GISample(m.BaseColorTextureTableIndex,m.BaseColorTextureSampling,g,indices,bary,sampled)) return false;
        base *= sampled;
    }
    alpha = base.a;
    float metallic = m.MaterialFactors.x, roughness = m.MaterialFactors.y;
    if ((m.Flags & RT_MATERIAL_HAS_METALLIC_ROUGHNESS_TEXTURE) != 0)
    {
        if (!GISample(m.MetallicRoughnessTextureTableIndex,m.MetallicRoughnessTextureSampling,g,indices,bary,sampled)) return false;
        roughness *= sampled.g; metallic *= sampled.b;
    }
    float3 emission = m.EmissiveFactor.rgb * m.EmissiveFactor.a;
    if ((m.Flags & RT_MATERIAL_HAS_EMISSIVE_TEXTURE) != 0)
    {
        if (!GISample(m.EmissiveTextureTableIndex,m.EmissiveTextureSampling,g,indices,bary,sampled)) return false;
        emission *= sampled.rgb;
    }
    if ((m.Flags & RT_MATERIAL_HAS_NORMAL_TEXTURE) != 0)
    {
        if (g.TangentBufferTableIndex >= 128 || (g.Flags & RT_ALPHA_HAS_TANGENT_BUFFER) == 0 ||
            !GISample(m.NormalTextureTableIndex,m.NormalTextureSampling,g,indices,bary,sampled)) return false;
        GITangents[NonUniformResourceIndex(g.TangentBufferTableIndex)].GetDimensions(bytes);
        if (bytes < 16 || any(indices >= bytes/16u)) return GIInvalid(4);
        float4 tangent = 0;
        for (uint j=0;j<3;++j) tangent += asfloat(GITangents[NonUniformResourceIndex(g.TangentBufferTableIndex)].Load4(indices[j]*16u))*bary[j];
        float3 t = mul((float3x3)ObjectToWorld3x4(),tangent.xyz);
        t = normalize(t-normal*dot(t,normal));
        float sign = (tangent.w < 0 ? -1.0 : 1.0) * (determinant((float3x3)ObjectToWorld3x4()) < 0 ? -1.0 : 1.0);
        const float3 n = RVXDecodeTangentNormal(
            sampled.xyz, m.NormalMapEncoding, m.MaterialFactors.w);
        normal = normalize(t*n.x + cross(normal,t)*sign*n.y + normal*n.z);
    }
    if (dot(normal,WorldRayDirection()) > 0) normal = -normal;
    float3 view = -WorldRayDirection();
    float3 f0 = ComputeF0WithSpecular(base.rgb,metallic,m.VolumeParameters.x,
        m.SpecularColorAndFactor.w,m.SpecularColorAndFactor.rgb);
    float3 f = F_SchlickRoughnessWithF90(max(dot(normal,view),0.001),f0,
        ComputeSpecularF90(metallic,m.SpecularColorAndFactor.w),clamp(roughness,0.04,1));
    float3 coat = 1-EvaluateClearcoatFresnel(normal,view,m.ClearcoatAndTransmission.x);
    surface.diffuse = base.rgb*(1-max(f.x,max(f.y,f.z)))*(1-metallic)*coat*(1-m.ClearcoatAndTransmission.w);
    surface.emission = emission*coat;
    surface.transmission = m.ClearcoatAndTransmission.w*(1-f)*coat;
    if (m.VolumeParameters.z > 0)
        surface.transmission *= pow(max(m.AttenuationColor.rgb,1.0e-8),m.VolumeParameters.y/m.VolumeParameters.z);
    if (m.ShadingModel == 2u) { surface.diffuse = 0; surface.emission = base.rgb + emission; }
    surface.normal = normal;
    surface.position = WorldRayOrigin()+WorldRayDirection()*RayTCurrent();
    if(!RVX_IsDiffuseGIReflectance(surface.diffuse)) return GIInvalidMaterial(16,
        any(surface.diffuse<0) ? min(surface.diffuse.x,min(surface.diffuse.y,surface.diffuse.z)) :
        max(surface.diffuse.x,max(surface.diffuse.y,surface.diffuse.z)));
    if(!RVX_IsDiffuseGIReflectance(surface.transmission)) return GIInvalidMaterial(512,
        any(surface.transmission<0) ? min(surface.transmission.x,min(surface.transmission.y,surface.transmission.z)) :
        max(surface.transmission.x,max(surface.transmission.y,surface.transmission.z)));
    if(!RVX_IsDiffuseGIRadiance(surface.emission)) return GIInvalidMaterial(1024,surface.emission.x);
    if(!all(isfinite(normal))) return GIInvalidMaterial(2048,normal.x);
    return true;
}

GIPayload GITrace(float3 origin,float3 direction)
{
    GIPayload p=(GIPayload)0; p.valid=1;
    RayDesc ray; ray.Origin=origin; ray.Direction=direction;
    ray.TMin=GIEnvironmentAndBias.z; ray.TMax=GICameraAndDistance.w;
    TraceRay(GIScene,RAY_FLAG_NONE,255,0,1,0,ray,p);
    return p;
}

[shader("miss")]
void DiffuseGIMiss(inout GIPayload payload) { payload.hit=GI_MISS; }
[shader("anyhit")]
void DiffuseGIAnyHit(inout GIPayload payload,BuiltInTriangleIntersectionAttributes hit)
{
    GIResolvedSurface surface; float alpha;
    if (!GIResolve(hit,surface,alpha)) { payload.valid=0; return; }
    RayTracingInstanceMaterialMetadata m=GIMaterials[InstanceID()];
    if ((m.Flags & RT_MATERIAL_ALPHA_TEST)!=0 && alpha<m.MaterialFactors.z) IgnoreHit();
}
[shader("closesthit")]
void DiffuseGIClosestHit(inout GIPayload payload,BuiltInTriangleIntersectionAttributes hit)
{
    if (payload.valid==0) return;
    float alpha; GIResolvedSurface surface;
    if (!GIResolve(hit,surface,alpha)) { payload.valid=0; return; }
    const bool transmissive = any(surface.transmission > 0);
    payload.position = surface.position;
    payload.normal = surface.normal;
    payload.transport = transmissive ? surface.transmission : surface.diffuse;
    payload.emission = surface.emission;
    payload.hit = transmissive ? GI_TRANSMISSION : GI_DIFFUSE;
    payload.valid = 1u;
}

#endif

// Opt-in experiment cooked by CookRoomGIMIS.ps1. Keep the room baseline
// until paired captures demonstrate a repeatable reduction in noise.
#ifndef RVX_GI_ENVIRONMENT_MIS
#define RVX_GI_ENVIRONMENT_MIS 0
#endif

#if RVX_GI_ENVIRONMENT_MIS
float GIEnvironmentGuideWeight(float3 direction)
{
    const float3 radiance = GIEnvironment.SampleLevel(GIEnvironmentSampler, direction, 4.0).rgb;
    const float luminance = dot(radiance, float3(0.2126, 0.7152, 0.0722));
    return isfinite(luminance) ? sqrt(max(0.0, luminance)) : 0.0;
}

float4 GIDiffuseEnvironmentGuide(float3 normal)
{
    float4 weights;
    [unroll]
    for (uint sector = 0; sector < 4; ++sector)
        weights[sector] = GIEnvironmentGuideWeight(
            RVX_SampleCosineGI(normal, float2(0.5, (float(sector) + 0.5) / 4.0)));
    return weights;
}

float3 GISampleDiffuse(float3 normal, float4 guide, float2 u, out float weight)
{
    u.y = RVX_MixGIEnvironmentAzimuth(u.y, guide, weight);
    return RVX_SampleCosineGI(normal, u);
}
#endif

#if RVX_GI_POINT_BOUNCE_REFERENCE
#if RVX_GI_ENVIRONMENT_MIS
#error Point bounce reference requires cosine sampling without environment MIS
#endif
#include "DiffuseGIPoint.hlsli"
#elif !RVX_SCENE_GI
#include "PointLightGI.hlsli"
#endif

#ifndef RVX_GI_COAT_HIT_DISTANCE
#define RVX_GI_COAT_HIT_DISTANCE 0
#endif
#if RVX_GI_COAT_HIT_DISTANCE && (RVX_GI_POINT_BOUNCE_REFERENCE || RVX_GI_SEPARATE_POINT)
#error Coat distance requires the non-layered environment path
#endif

float3 GITraceIncident(float3 position, float3 direction, uint sequenceIndex, uint seed,
#if RVX_GI_POINT_BOUNCE_REFERENCE
    bool reusePointRay, inout GIPointSamples pointSamples,
#else
    bool pointLightsEnabled, inout GIPointLightSamples pointLightSamples,
#endif
    inout bool valid, inout uint rayCount, inout uint hitCount, inout uint transmissionCount
#if RVX_GI_COAT_HIT_DISTANCE || RVX_SCENE_GI_GATHER
    , out float firstDistance
#endif
    )
{
#if RVX_GI_COAT_HIT_DISTANCE || RVX_SCENE_GI_GATHER
    firstDistance = 65504.0;
#endif
    float3 radiance=0, throughput=1;
    uint diffuseBounces=0; bool terminated=false;
#if RVX_SCENE_GI_RADIANCE_CACHE
    RVXRadiancePath tail = (RVXRadiancePath)0;
    float3 tailWeight = 1.0, tailIncoming = 0.0;
    uint tailStart = 0u;
    bool completeTail = true;
#endif
    // The authored room contains overlapping thin dielectric shells.
    // Trace them instead of treating the former eight-layer budget as
    // corrupt input. Exhaustion still fails closed at this explicit cap.
#if RVX_SCENE_GI
    [loop] for (uint segment = 0; segment < GISceneLimits.x; ++segment)
#else
    for(uint segment=0;segment<32;++segment)
#endif
    {
#if RVX_SCENE_GI
        pointLightSamples.maxPath = max(pointLightSamples.maxPath, segment + 1u);
#if RVX_SCENE_GI_SCREEN
        const uint segmentSeed = GIHash(seed ^ GIHash(sequenceIndex) ^ GIHash(0x81ea1245u + segment));
        bool hardware = true;
        GIPayload hit;
        if (segment == 0u)
            hit = RVXScreenFirstSegment(position, direction, segmentSeed, pointLightSamples, hardware);
        else
            hit = GITraceSceneSegment(position, direction, GIEnvironmentAndBias.z, segmentSeed,
                diffuseBounces == 0u ? RVX_SCENE_SHADE : RVX_SCENE_RADIANCE, RT_INVALID_INDEX);
#else
        GIPayload hit = GITraceSceneSegment(position, direction, GIEnvironmentAndBias.z,
            GIHash(seed ^ GIHash(sequenceIndex) ^ GIHash(0x81ea1245u + segment)),
            diffuseBounces == 0u ? RVX_SCENE_SHADE : RVX_SCENE_RADIANCE, 0xffffffffu);
#endif
#else
        GIPayload hit=GITrace(position,direction);
#endif
#if RVX_SCENE_GI_SCREEN
        if (hardware)
#endif
        {
            ++rayCount;
            if(hit.hit!=GI_MISS) ++hitCount;
        }
        if(hit.valid==0) { valid=false; break; }
        if(hit.hit==GI_MISS)
        {
#if RVX_SCENE_GI_RADIANCE_CACHE
            const float3 sky = GIEnvironment.SampleLevel(GIEnvironmentSampler,direction,0).rgb;
            radiance += throughput * sky * GIEnvironmentAndBias.x;
            if (tail.key.x != 0u) tailIncoming += tailWeight * sky * GIEnvironmentAndBias.x;
#else
            radiance+=throughput*GIEnvironment.SampleLevel(GIEnvironmentSampler,direction,0).rgb*GIEnvironmentAndBias.x;
#endif
            terminated=true; break;
        }
#if RVX_GI_COAT_HIT_DISTANCE || RVX_SCENE_GI_GATHER
        // Measure the actual accepted segment from its biased launch point.
        // Preserve the first thin surface even if the subsequent ray escapes.
        if (segment == 0u)
        {
            const float distanceMeters = dot(hit.position - position, direction);
            firstDistance = hit.hit == GI_TRANSMISSION ? -distanceMeters : distanceMeters;
        }
#endif
#if RVX_SCENE_GI_ADAPTIVE
        if ((hit.sceneFlags & RVX_ADAPTIVE_BOUNDARY) != 0u) ++pointLightSamples.boundaries;
#endif
        radiance+=throughput*hit.emission;
#if RVX_SCENE_GI_RADIANCE_CACHE
        if (tail.key.x != 0u) tailIncoming += tailWeight * hit.emission;
#endif
        if(hit.hit==GI_TRANSMISSION)
        {
#if RVX_SCENE_GI
            if ((hit.sceneFlags & RVX_SCENE_SOLID_HIT) != 0u)
            {
                if (segment + 1u >= GISceneLimits.x)
                    break; // Keep terminated=false: no budget to certify an exit.
                const uint beforeExit = rayCount;
                const bool crossed = GITraverseSceneVolume(hit, position, direction,
                    throughput, rayCount, hitCount, transmissionCount, valid
#if RVX_SCENE_GI_RADIANCE_CACHE
                    , tailWeight
#endif
                    );
                if (rayCount > beforeExit)
                    pointLightSamples.maxPath = max(pointLightSamples.maxPath, segment + 2u);
                if (!crossed)
                {
                    terminated = true;
                    break;
                }
                ++segment; // The paired exit consumes a real path segment.
                continue;
            }
#endif
            // Thin straight-through visibility only; no caustics or thick
            // dielectric transport is claimed by this first diffuse path.
            throughput*=hit.transport;
#if RVX_SCENE_GI_RADIANCE_CACHE
            if (tail.key.x != 0u) tailWeight *= hit.transport;
#endif
            position=hit.position+direction*GIEnvironmentAndBias.y;
            ++transmissionCount;
            continue;
        }
#if RVX_GI_POINT_BOUNCE_REFERENCE
        // A transmission followed by a diffuse surface is not a first hit.
        // Test visibility before the zero-throughput termination below.
        if (reusePointRay && segment == 0u && hit.hit == GI_DIFFUSE)
        {
            ++pointSamples.diffuseFirstHits;
            const float3 contribution = GIVisiblePointRadiance(
                hit.position, hit.normal, hit.transport, pointSamples, valid);
            if (!valid) break;
            pointSamples.incoming += contribution;
        }
#else
#if RVX_SCENE_GI
        // A conductor can have zero diffuse transport and a nonzero lit lobe.
        if (pointLightsEnabled && diffuseBounces == 0u)
#else
        if (pointLightsEnabled && diffuseBounces == 0u && any(throughput * hit.transport > 0.0))
#endif
        {
            // Connection starts at the first diffuse bounce, never at the
            // receiver where the direct-lighting pass already owns this term.
#if RVX_GI_SEPARATE_POINT
            pointLightSamples.incident += throughput * GIEvaluatePointLights(
#else
            radiance += throughput * GIEvaluatePointLights(
#endif
                hit, pointLightSamples, valid, rayCount, hitCount, transmissionCount);
            if (!valid) break;
        }
#endif
        if(diffuseBounces>=2u) { terminated=true; break; }
        throughput*=hit.transport;
#if RVX_SCENE_GI_RADIANCE_CACHE
        if (tail.key.x != 0u)
        {
            tailWeight *= hit.transport;
            if (all(throughput == 0.0) && any(tailWeight > 0.0)) completeTail = false;
        }
#endif
        if(all(throughput==0)) { terminated=true; break; }
#if RVX_SCENE_GI_RADIANCE_CACHE
        // The first emission, material and direct light (including its
        // full shadow path) have already been evaluated for this direction.
        if (segment == 0u && diffuseBounces == 0u && (hit.sceneFlags & RVX_SCENE_CACHEABLE) != 0u &&
            all(throughput > 1.0e-6) && segment + 1u < GISceneLimits.x)
        {
            const uint4 key = RVXRadianceKey(hit.instance, hit.primitive,
                (hit.sceneFlags & RVX_SCENE_FRONT) != 0u, hit.position, hit.normal);
            if (all(key != 0u))
            {
                const bool refresh = RVXRadianceRefresh(seed ^ GIHash(sequenceIndex));
                if (!RVXRadianceProbe(key, refresh, tail))
                {
                    valid = GIInvalid(0x100000u);
                    break;
                }
                if (tail.reuse)
                {
                    radiance += throughput * tail.estimate;
                    terminated = true;
                    break;
                }
                // Do not estimate incident radiance by subtracting a bright
                // prefix or dividing it by a nearly zero transport channel.
                tailStart = rayCount;
            }
        }
#endif
#if RVX_GI_ENVIRONMENT_MIS
        float weight;
        direction = GISampleDiffuse(hit.normal, GIDiffuseEnvironmentGuide(hit.normal),
            RVX_DiffuseGIPathSample(sequenceIndex, seed, diffuseBounces + 1u), weight);
        throughput *= weight;
#if RVX_SCENE_GI_RADIANCE_CACHE
        if (tail.key.x != 0u) tailWeight *= weight;
#endif
#else
        direction = RVX_ProgressiveDiffuseGIDirection(
            hit.normal, sequenceIndex, seed, diffuseBounces + 1u);
#endif
        position=hit.position+hit.normal*GIEnvironmentAndBias.y;
        ++diffuseBounces;
    }
    if(valid && !terminated) GIInvalid(32);
    if(!RVX_IsDiffuseGIRadiance(radiance)) GIInvalid(64);
    valid=valid && terminated && RVX_IsDiffuseGIRadiance(radiance);
#if RVX_SCENE_GI_RADIANCE_CACHE
    if (valid && tail.key.x != 0u && !tail.reuse)
    {
        if (!RVXRadianceFinish(tail, tailIncoming, rayCount - tailStart, completeTail))
            valid = GIInvalid(0x100000u);
    }
#endif

    return radiance;
}
#if RVX_GI_COAT_HIT_DISTANCE
#include "FilteredClearcoat.hlsli"
#endif
#if RVX_SCENE_GI
static const uint GI_INVALID_PROBE_PLAN = 0x4000u;

// Only the anchor has a nonzero scatter mask. Targets never touch the UAV;
// no lane reads this dispatch's output or relies on wave membership across
// TraceRay calls. The next graph pass consumes completed stores.
void GIScatterProbe(uint2 pixel, uint mask, float4 value)
{
    const uint2 origin = pixel & ~3u;
    [loop] while (mask != 0u)
    {
        const uint index = firstbitlow(mask);
        GIOutput[origin + uint2(index & 3u, index >> 2u)] = value;
        mask &= mask - 1u;
    }
}
#endif
#if RVX_SCENE_GI_GATHER
#include "SceneGIGather.hlsli"
#endif
[shader("raygeneration")]
void DiffuseGIRayGen()
{
#if RVX_SCENE_GI_GATHER
    RVXTraceProbeCell();
#else
    uint2 pixel=GIAbsolutePixel();
#if defined(RVX_SCENE_GI_BANDS)
    if (GIHasTraceBand())
    {
        const uint index = GISceneLimits.w & 7u;
        const uint rows = GITraceBandRow(index + 1u) - GITraceBandRow(index);
        const uint3 size = DispatchRaysDimensions();
        // One lane per band certifies the complete launch rectangle before
        // the background/receiver tests. These words are reserved for this
        // layout only, not shared with any of the sampling variants.
        const bool validBand = rows != 0u && size.x == GIExtentSamplesSeed.x &&
            size.y == rows && size.z == 1u && GIEnvironmentAndBias.w == 1.0f &&
            GISceneLimits.x == 64u && GISceneLimits.y == 0u && GISceneLimits.z == 0u;
        if (all(DispatchRaysIndex() == 0u))
        {
            if (validBand)
            {
                GIDiagnostics.InterlockedOr(108u, 1u << index);
                GIDiagnostics.InterlockedAdd(112u, size.y);
                GIDiagnostics.InterlockedAdd(116u, size.x * size.y);
                GIDiagnostics.InterlockedAdd(120u, 1u);
            }
            else
            {
                GIDiagnostics.InterlockedOr(124u, 1u);
                GIDiagnostics.InterlockedAdd(4u, 1u);
            }
        }
        if (!validBand) return;
    }
#endif
#if RVX_GI_COAT_HIT_DISTANCE
    RVX_FilteredClearcoat(pixel);
#else
    if (any(pixel>=GIExtentSamplesSeed.xy)) return;
#if !RVX_SCENE_GI
    GIOutput[pixel]=0;
#endif
#if RVX_GI_SEPARATE_POINT
    GIPointOutput[pixel]=0;
    float3 pointSum=0;
#endif
#if RVX_GI_POINT_BOUNCE_REFERENCE
    GIPointSamples pointSamples = (GIPointSamples)0;
    const bool pointEnabled = GIPointHeader.x == GI_POINT_MAGIC;
    if (pointEnabled)
    {
        if (all(pixel == 0)) GIWritePointHeader();
        if (GIEnvironmentAndBias.w != 0 || GIPointHeader.w != GI_POINT_SCALE ||
            !all(isfinite(GIPointPositionRange)) || GIPointPositionRange.w <= 1.0e-4 ||
            !all(isfinite(GIPointColorCandela)) || any(GIPointColorCandela < 0) ||
            !all(isfinite(GIPointReceiverCenter.xyz)) || !all(isfinite(GIPointReceiverHalfExtent.xyz)) ||
            any(GIPointReceiverHalfExtent.xyz <= 0) || !all(isfinite(GIPointReceiverNormalCos)) ||
            !all(isfinite(GIPointRightPlane)))
        {
            if (all(pixel == 0))
            {
                GIInvalid(GI_POINT_INVALID);
                GIDiagnostics.InterlockedAdd(4, 1u);
            }
            GIOutput[pixel] = float4(0, 0, 0, -1);
            return;
        }
    }
#else
    GIPointLightSamples pointLightSamples = (GIPointLightSamples)0;
#if RVX_SCENE_GI
    // A sampling request must validate even if its light header is missing.
    const bool pointLightsEnabled = GIPointLightHeader.x != 0u || GISceneLimits.y != 0u;
#else
    const bool pointLightsEnabled = GIPointLightHeader.x != 0u;
#endif
#if RVX_GI_SEPARATE_POINT
    if (!pointLightsEnabled)
    {
        if (all(pixel == 0))
        {
            GIInvalid(GI_POINT_LIGHT_INVALID);
            GIDiagnostics.InterlockedAdd(4, 1u);
        }
        GIOutput[pixel] = float4(0, 0, 0, -1);
        return;
    }
#endif
    if (pointLightsEnabled)
    {
        if (!GIValidatePointLights())
        {
            if (all(pixel == 0))
            {
                GIInvalid(GI_POINT_LIGHT_INVALID);
                GIDiagnostics.InterlockedAdd(4, 1u);
            }
            GIOutput[pixel] = float4(0, 0, 0, -1);
            return;
        }
        if (all(pixel == 0))
        {
#if RVX_SCENE_GI
            GIDiagnostics.Store3(GI_POINT_HEADER_OFFSET, GIPointLightHeader.xyz);
            GIDiagnostics.Store3(72u, GISceneLightCounts());
            GIDiagnostics.Store(100u, GISceneLimits.x | (GISceneLimits.y << 8u) | (GISceneLimits.z << 16u));
#if RVX_SCENE_GI_SCREEN
            GIDiagnostics.Store(128u, GI_SCENE_SCREEN_TAG);
            GIDiagnostics.Store2(168u, GIScreenSlots[0].yz);
#endif
#else
            GIDiagnostics.Store4(GI_POINT_HEADER_OFFSET, GIPointLightHeader);
#endif
        }
    }
#endif
#if RVX_SCENE_GI
    bool borrowProbe = false;
    uint scatterMask = 0u;
    if ((GISceneLimits.y & GI_SCENE_SHARE_RECEIVERS) != 0u)
    {
        // In diffuse-only mode t12 is an immutable plan, not a specular guide.
        // Every lane in a cell must make the same decision before any clear.
        const uint2 tile = pixel >> 2u;
        uint2 size;
        GIReflectionGuide.GetDimensions(size.x, size.y);
        bool planValid = all(size == ((GIExtentSamplesSeed.xy + 3u) >> 2u));
        uint mask = 0u;
        uint2 anchor = 0u;
        if (planValid)
            planValid = RVXDecodeSceneGIProbePlan(GIReflectionGuide.Load(int3(tile, 0)),
                tile, GIExtentSamplesSeed.xy, GIExtentSamplesSeed.w, mask, anchor);
        if (!planValid)
        {
            // Reject the entire cell. Fall back to one writer per pixel and
            // report even empty cells that would otherwise skip all counters.
            if (all((pixel & 3u) == 0u))
            {
                GIInvalid(GI_INVALID_PROBE_PLAN);
                GIDiagnostics.InterlockedAdd(4u, 1u);
            }
        }
        else
        {
            borrowProbe = (mask & RVXSceneGIProbeBit(pixel)) != 0u;
            if (all(pixel == anchor)) scatterMask = mask;
        }
    }
    const float4 receiver = GIReceiverResponse.Load(int3(pixel, 0));
    if (!borrowProbe) GIOutput[pixel] = 0;
    if (receiver.a < 0.5)
    {
        if (borrowProbe || scatterMask != 0u)
        {
            GIInvalid(GI_INVALID_PROBE_PLAN);
            GIDiagnostics.InterlockedAdd(4u, 1u);
            if (scatterMask != 0u)
            {
                GIOutput[pixel] = float4(0, 0, 0, -1);
                GIScatterProbe(pixel, scatterMask, float4(0, 0, 0, -1));
            }
        }
        return;
    }
#else
    if (GIReceiverResponse.Load(int3(pixel,0)).a<0.5) return;
#endif
    float depth=GIDepth.Load(int3(pixel,0));
    float2 oct=GINormal.Load(int3(pixel,0)).xy*2-1;
    float3 n=float3(oct,1-abs(oct.x)-abs(oct.y));
    if(n.z<0) n.xy=(1-abs(n.yx))*float2(n.x>=0?1:-1,n.y>=0?1:-1);
    n=normalize(n);
#if RVX_SCENE_GI_ORDERED_MATH
    precise float2 uv = (float2(pixel) + 0.5) / float2(GIExtentSamplesSeed.xy);
    const float4 world = GISceneUnproject(uv, depth);
#else
    float2 uv=(float2(pixel)+0.5)/float2(GIExtentSamplesSeed.xy);
    float4 world=mul(GIInverseViewProjection,float4(uv.x*2-1,1-uv.y*2,depth,1));
#endif
    const bool backfacing=dot(n,GICameraAndDistance.xyz-world.xyz/world.w)<0;
    float3 origin=world.xyz/world.w+n*GIEnvironmentAndBias.y;
    bool valid=all(isfinite(origin)) && all(isfinite(n)) && GIExtentSamplesSeed.z>0 && GIExtentSamplesSeed.z<=16 &&
        RVXExposureStateIsValid(GIExposure[0]);
#if RVX_SCENE_GI
    if (borrowProbe || scatterMask != 0u)
    {
        const bool receiverValid = all(isfinite(origin)) && all(isfinite(n)) &&
            !backfacing && depth > 0.0 && depth < 1.0 &&
            all(isfinite(world)) && world.w > 1.e-6 && all(isfinite(oct)) && all(abs(oct) <= 1.0) &&
            all(isfinite(receiver)) && receiver.a == 1.0 && all(receiver.rgb >= 0.0) && all(receiver.rgb <= 1.0);
        if (!receiverValid) valid = GIInvalid(GI_INVALID_PROBE_PLAN);
    }
#endif
#if RVX_GI_ENVIRONMENT_MIS
    const float4 diffuseGuide = GIDiffuseEnvironmentGuide(n);
#endif
    float3 sum=0;
    uint rayCount=0,hitCount=0,transmissionCount=0;
#if RVX_GI_POINT_BOUNCE_REFERENCE == 2
    GIPointCone cone = (GIPointCone)0;
    if (pointEnabled && valid)
        cone = GIMakePointCone(origin, n, valid);
    const bool reusePointRay = pointEnabled && cone.reuse;
#elif RVX_GI_POINT_BOUNCE_REFERENCE == 1
    const bool reusePointRay = pointEnabled;
#endif
#if RVX_SCENE_GI
    if (!borrowProbe)
#endif
    for(uint sampleIndex=0;valid && sampleIndex<GIExtentSamplesSeed.z;++sampleIndex)
    {
        uint seed=GIHash(pixel.x+pixel.y*GIExtentSamplesSeed.x);
        uint sequenceIndex=GIExtentSamplesSeed.w*GIExtentSamplesSeed.z+sampleIndex;
#if RVX_GI_SEPARATE_POINT
        // Visibility counters span the entire dispatch. Incoming radiance
        // is per path and must receive the same weight as its environment.
        pointLightSamples.incident = 0;
#endif
#if RVX_GI_ENVIRONMENT_MIS
        float weight;
        const float3 direction = GISampleDiffuse(n, diffuseGuide,
            RVX_DiffuseGIPathSample(sequenceIndex, seed, 0u), weight);
        const float3 radiance = GITraceIncident(origin,direction,sequenceIndex,seed,
            pointLightsEnabled, pointLightSamples,
            valid,rayCount,hitCount,transmissionCount);
        sum += radiance * weight;
#if RVX_GI_SEPARATE_POINT
        pointSum += pointLightSamples.incident * weight;
#endif
#else
        const float3 direction = RVX_ProgressiveDiffuseGIDirection(n, sequenceIndex, seed, 0u);
#if RVX_GI_POINT_BOUNCE_REFERENCE
        // Classify every reused first ray, even a miss or a transmissive hit.
        if (reusePointRay)
            ++pointSamples.reusedRays;
#endif
        sum += GITraceIncident(origin, direction, sequenceIndex, seed,
#if RVX_GI_POINT_BOUNCE_REFERENCE
            reusePointRay, pointSamples,
#else
            pointLightsEnabled, pointLightSamples,
#endif
            valid, rayCount, hitCount, transmissionCount);
#if RVX_GI_SEPARATE_POINT
        pointSum += pointLightSamples.incident;
#endif
#if RVX_GI_POINT_BOUNCE_REFERENCE == 2
        if (pointEnabled && !reusePointRay && valid)
            GITracePointCone(cone, origin, n, sequenceIndex, seed, pointSamples, valid);
#endif
#endif
    }
#if RVX_GI_POINT_BOUNCE_REFERENCE
    if (pointEnabled) sum += pointSamples.incoming;
#endif
    uint reflectionRays=0;
    float3 irradiance=sum*(RVX_DIFFUSE_GI_PI/max(1u,GIExtentSamplesSeed.z));
    if (GIEnvironmentAndBias.w>0.5)
    {
        // Explicit output domain: materialized indirect radiance. Both terms
        // share receiver geometry/history, and their exact raster baselines
        // are removed together by the matching composite mode.
        float3 reflected=0; float weightSum=0;
        float4 guide=GIReflectionGuide.Load(int3(pixel,0));
        float3 response=GISpecularResponse.Load(int3(pixel,0)).rgb;
        valid=valid && all(isfinite(guide)) && all(isfinite(response)) && all(response>=0);
#if RVX_GI_SAMPLE_COAT
        const float tag = GISpecularResponse.Load(int3(pixel,0)).a;
        const float coatStrength = GIEnvironmentAndBias.w == 1.0 && !pointLightsEnabled &&
            guide.w == 2.0 && isfinite(tag) && tag >= -1.0 && tag < 0.0 ? -tag : 0.0;
        if (valid && guide.w > 0.5 && (coatStrength > 0.0 || any(response > 0.0)))
#else
        if (valid && guide.w>0.5 && any(response>0))
#endif
        {
            float2 g=guide.xy*2-1;
            float3 selectedNormal=float3(g,1-abs(g.x)-abs(g.y));
            if(selectedNormal.z<0) selectedNormal.xy=(1-abs(selectedNormal.yx))*float2(g.x>=0?1:-1,g.y>=0?1:-1);
            selectedNormal=normalize(selectedNormal);
            float3 reflection=reflect(normalize(world.xyz/world.w-GICameraAndDistance.xyz),selectedNormal);
            uint seed=GIHash(pixel.x+pixel.y*GIExtentSamplesSeed.x)^0x51633e2du;
            const float roughness = clamp(guide.z, 0.04, 1);
            for(uint sampleIndex=0;valid && sampleIndex<GIExtentSamplesSeed.z;++sampleIndex)
            {
                uint index=GIExtentSamplesSeed.w*GIExtentSamplesSeed.z+sampleIndex;
                float weight;
#if RVX_GI_SAMPLE_COAT
                float3 direction;
                if (coatStrength > 0.0)
                    direction = RVX_SampleClearcoatTransport(selectedNormal,
                        normalize(GICameraAndDistance.xyz-world.xyz/world.w), roughness,
                        RVX_ProgressiveTransportSample(index,seed), weight);
                else
                    direction = RVX_SampleReflectionPrefilter(reflection,roughness,index,seed,weight);
#else
                float3 direction = RVX_SampleReflectionPrefilter(reflection, roughness, index, seed, weight);
#endif
                if (weight<=0 || dot(direction,n)<=0) continue;
                uint before=rayCount;
                float3 incoming=GITraceIncident(origin,direction,index,seed,
#if RVX_GI_POINT_BOUNCE_REFERENCE
                    false, pointSamples,
#else
#if RVX_SCENE_GI
                    pointLightsEnabled, pointLightSamples,
#else
                    false, pointLightSamples,
#endif
#endif
                    valid,rayCount,hitCount,transmissionCount);
                reflectionRays+=rayCount-before;
                reflected+=incoming*weight; weightSum+=weight;
            }
        }
        irradiance=GIReceiverResponse.Load(int3(pixel,0)).rgb*irradiance/RVX_DIFFUSE_GI_PI+
#if RVX_GI_SAMPLE_COAT
            // The sampled coat already evaluates Fresnel, microfacet visibility
            // and actual ray visibility. Do not reapply the IBL response or AO.
            (coatStrength > 0.0 ? coatStrength * reflected / float(GIExtentSamplesSeed.z) :
                                  response * (weightSum > 0.0 ? reflected / weightSum : 0.0));
#else
            response*(weightSum>0 ? reflected/weightSum : 0);
#endif
    }
#if RVX_GI_POINT_BOUNCE_REFERENCE
    if (pointEnabled && valid)
        GIRecordPointSamples(world.xyz / world.w, n, GIReceiverResponse.Load(int3(pixel, 0)).rgb,
            irradiance, pointSamples, valid);
#endif
    irradiance*=RVXExposureProducerScale(GIExposure[0]);
#if RVX_GI_SEPARATE_POINT
    const float3 pointIrradiance = pointSum * (RVX_DIFFUSE_GI_PI / max(1u, GIExtentSamplesSeed.z)) *
                                   RVXExposureProducerScale(GIExposure[0]);
    const bool validPoint = RVX_IsDiffuseGIRadiance(pointIrradiance) && all(pointIrradiance <= 65504.0) &&
                            all(irradiance + pointIrradiance <= 65504.0);
    if (!validPoint) GIInvalid(GI_POINT_LIGHT_INVALID);
    valid = valid && validPoint;
#endif
#if RVX_SCENE_GI
    const float incidentPeak = RVXTransportPeak(irradiance);
    if (isfinite(incidentPeak) && incidentPeak > 65504.0)
        GIDiagnostics.InterlockedMax(104u, asuint(incidentPeak));
    irradiance *= RVX_SCENE_GI_STORAGE_SCALE;
    if (!RVX_IsDiffuseGIRadiance(irradiance) || any(irradiance > 65504.0))
    {
        const uint mask = 128u | (any(irradiance < 0.0) ? 0x400000u : 0u) |
                          (!all(isfinite(irradiance)) ? 0x800000u : 0u);
        GIDiagnostics.InterlockedOr(16, mask);
        uint previous;
        GIDiagnostics.InterlockedCompareExchange(20, 0u, 1u + pixel.x + (pixel.y << 16u), previous);
        if (previous == 0u)
        {
            GIDiagnostics.Store(24, 0xffffffffu);
            GIDiagnostics.Store(28, asuint(RVXTransportPeak(irradiance)));
        }
    }
#else
    if(!RVX_IsDiffuseGIRadiance(irradiance) || any(irradiance>65504.0)) GIInvalid(128);
#endif
    valid=valid && RVX_IsDiffuseGIRadiance(irradiance) && all(irradiance<=65504.0);
    // Aggregate diagnostics per wave after all trace calls. Per-ray atomics
    // otherwise serialize millions of rays on a single global address.
    uint rays=WaveActiveSum(rayCount), hits=WaveActiveSum(hitCount);
    uint transmission=WaveActiveSum(transmissionCount);
    uint invalid=WaveActiveCountBits(!valid), receivers=WaveActiveCountBits(true);
    uint backfaces=WaveActiveCountBits(backfacing);
    uint reflectedRays=WaveActiveSum(reflectionRays);
#if RVX_SCENE_GI
    if (GISceneLimits.y != 0u)
    {
#if RVX_SCENE_GI_SCREEN
        RVXScreenCounts(pointLightSamples.screenResult);
        const uint traced = WaveActiveCountBits(!borrowProbe);
#else
        const uint traced = WaveActiveCountBits(rayCount != 0u);
#endif
        const uint borrowed = WaveActiveCountBits(borrowProbe);
        if (WaveIsFirstLane())
        {
            GIDiagnostics.InterlockedAdd(108u, traced);
            GIDiagnostics.InterlockedAdd(112u, borrowed);
        }
    }
#endif
    if(WaveIsFirstLane())
    {
        GIDiagnostics.InterlockedAdd(0,rays);GIDiagnostics.InterlockedAdd(4,invalid);
        GIDiagnostics.InterlockedAdd(8,hits);GIDiagnostics.InterlockedAdd(12,transmission);
        GIDiagnostics.InterlockedAdd(32,receivers);GIDiagnostics.InterlockedAdd(36,backfaces);
        GIDiagnostics.InterlockedAdd(40,reflectedRays);
    }
#if !RVX_GI_POINT_BOUNCE_REFERENCE
    if (pointLightsEnabled)
    {
        const uint shadowRays = WaveActiveSum(pointLightSamples.shadowRays);
        const uint visible = WaveActiveSum(pointLightSamples.visible);
        const uint exhausted = WaveActiveSum(pointLightSamples.exhausted);
#if RVX_SCENE_GI
        const uint evaluations = WaveActiveSum(pointLightSamples.evaluations);
        const uint maxPath = WaveActiveMax(pointLightSamples.maxPath);
        const uint maxShadow = WaveActiveMax(pointLightSamples.maxShadow);
        const uint endpointStops = WaveActiveSum(pointLightSamples.endpointStops);
#endif
        if (WaveIsFirstLane())
        {
            GIDiagnostics.InterlockedAdd(GI_POINT_SHADOW_RAYS_OFFSET, shadowRays);
            GIDiagnostics.InterlockedAdd(GI_POINT_VISIBLE_OFFSET, visible);
            GIDiagnostics.InterlockedAdd(GI_POINT_EXHAUSTED_OFFSET, exhausted);
#if RVX_SCENE_GI
            GIDiagnostics.InterlockedAdd(84u, evaluations);
            GIDiagnostics.InterlockedMax(88u, maxPath);
            GIDiagnostics.InterlockedMax(92u, maxShadow);
            GIDiagnostics.InterlockedAdd(96u, endpointStops);
#endif
        }
    }
#endif
#if RVX_SCENE_GI
    if (borrowProbe) return;
    if (!valid)
    {
        GIOutput[pixel] = float4(0, 0, 0, -1);
        GIScatterProbe(pixel, scatterMask, float4(0, 0, 0, -1));
        return;
    }
    irradiance = RVXRoundSceneGIStorage(irradiance);
    GIScatterProbe(pixel, scatterMask, float4(irradiance, 0.5));
#else
    if(!valid) { GIOutput[pixel]=float4(0,0,0,-1); return; }
#endif
    GIOutput[pixel]=float4(irradiance,1);
#if RVX_GI_SEPARATE_POINT
    GIPointOutput[pixel]=float4(pointIrradiance,1);
#endif
#endif
#endif
}
