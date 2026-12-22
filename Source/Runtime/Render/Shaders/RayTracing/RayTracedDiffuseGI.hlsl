#include "DiffuseGITransport.hlsli"
#include "RayTracingSceneMetadata.hlsli"
#include "../Include/BRDF.hlsli"
#include "../Include/Exposure.hlsli"
#include "../Include/NormalMapEncoding.hlsli"

#ifndef RVX_GI_POINT_BOUNCE_REFERENCE
#define RVX_GI_POINT_BOUNCE_REFERENCE 0
#endif

RaytracingAccelerationStructure GIScene : register(t0);
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> GIOutput : register(u1);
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
#if RVX_GI_POINT_BOUNCE_REFERENCE
    uint4 GIPointHeader; // magic, frame sequence low/high, fixed-point scale
    float4 GIPointPositionRange;
    float4 GIPointColorCandela;
    float4 GIPointReceiverCenter;
    float4 GIPointReceiverHalfExtent;
    float4 GIPointReceiverNormalCos;
    float4 GIPointRightPlane;
#endif
};
StructuredBuffer<RVXExposureState> GIExposure : register(t7);
StructuredBuffer<RayTracingInstanceMaterialMetadata> GIMaterials : register(t8);
StructuredBuffer<RayTracingInstanceAlphaMetadata> GIGeometry : register(t9);
Texture2D<float4> GITextures[256] : register(t10);
ByteAddressBuffer GIIndices[128] : register(t266);
ByteAddressBuffer GIUVs[128] : register(t394);
ByteAddressBuffer GINormals[128] : register(t522);
ByteAddressBuffer GITangents[128] : register(t650);
RWByteAddressBuffer GIDiagnostics : register(u778);
Texture2D<float4> GIReceiverResponse : register(t779);
Texture2D<float4> GIReflectionGuide : register(t780);
Texture2D<float4> GISpecularResponse : register(t781);

struct GIResolvedSurface
{
    float3 position;
    float3 normal;
    float3 diffuse;
    float3 emission;
    float3 transmission;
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
};

uint GIHash(uint value)
{
    value ^= value >> 16; value *= 0x7feb352du;
    value ^= value >> 15; value *= 0x846ca68bu;
    return value ^ (value >> 16);
}

bool GIInvalid(uint category)
{
    GIDiagnostics.InterlockedOr(16,category);
    uint2 pixel=DispatchRaysIndex().xy;
    uint ignored;
    GIDiagnostics.InterlockedCompareExchange(20,0,1u+pixel.x+(pixel.y<<16),ignored);
    return false;
}

bool GIInvalidMaterial(uint category, float value)
{
    GIDiagnostics.InterlockedOr(16,category);
    uint2 pixel=DispatchRaysIndex().xy;
    uint original;
    GIDiagnostics.InterlockedCompareExchange(20,0,1u+pixel.x+(pixel.y<<16),original);
    if(original==0) {GIDiagnostics.Store(24,InstanceID());GIDiagnostics.Store(28,asuint(value));}
    return false;
}

bool GILoadIndices(RayTracingInstanceAlphaMetadata g, out uint3 indices)
{
    indices = 0;
    if (g.IndexBufferTableIndex >= 128 || (g.Flags & RT_ALPHA_HAS_INDEX_BUFFER) == 0 ||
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
    RayTracingInstanceAlphaMetadata geometry, uint3 indices, float3 bary, out float4 value)
{
    value = 0;
    if (index >= 256 || geometry.UVBufferTableIndex >= 128 ||
        (geometry.Flags & RT_ALPHA_HAS_UV_BUFFER) == 0 ||
        sampling.UVSet != geometry.BaseColorUVSet || (sampling.SamplerFlags & ~31u) != 0) return GIInvalid(8);
    uint bytes; GIUVs[NonUniformResourceIndex(geometry.UVBufferTableIndex)].GetDimensions(bytes);
    if (bytes < 8 || any(indices >= bytes / 8u)) return GIInvalid(8);
    float2 uv = 0;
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
#endif

float3 GITraceIncident(float3 position, float3 direction, uint sequenceIndex, uint seed,
#if RVX_GI_POINT_BOUNCE_REFERENCE
    bool reusePointRay, inout GIPointSamples pointSamples,
#endif
    inout bool valid, inout uint rayCount, inout uint hitCount, inout uint transmissionCount)
{
    float3 radiance=0, throughput=1;
    uint diffuseBounces=0; bool terminated=false;
    // The authored room contains overlapping thin dielectric shells.
    // Trace them instead of treating the former eight-layer budget as
    // corrupt input. Exhaustion still fails closed at this explicit cap.
    for(uint segment=0;segment<32;++segment)
    {
        GIPayload hit=GITrace(position,direction);
        ++rayCount;
        if(hit.hit!=GI_MISS) ++hitCount;
        if(hit.valid==0) { valid=false; break; }
        if(hit.hit==GI_MISS)
        {
            radiance+=throughput*GIEnvironment.SampleLevel(GIEnvironmentSampler,direction,0).rgb*GIEnvironmentAndBias.x;
            terminated=true; break;
        }
        radiance+=throughput*hit.emission;
        if(hit.hit==GI_TRANSMISSION)
        {
            // Thin straight-through visibility only; no caustics or thick
            // dielectric transport is claimed by this first diffuse path.
            throughput*=hit.transport;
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
#endif
        if(diffuseBounces>=2u) { terminated=true; break; }
        throughput*=hit.transport;
        if(all(throughput==0)) { terminated=true; break; }
#if RVX_GI_ENVIRONMENT_MIS
        float weight;
        direction = GISampleDiffuse(hit.normal, GIDiffuseEnvironmentGuide(hit.normal),
            RVX_DiffuseGIPathSample(sequenceIndex, seed, diffuseBounces + 1u), weight);
        throughput *= weight;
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

    return radiance;
}
[shader("raygeneration")]
void DiffuseGIRayGen()
{
    uint2 pixel=DispatchRaysIndex().xy;
    if (any(pixel>=GIExtentSamplesSeed.xy)) return;
    GIOutput[pixel]=0;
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
#endif
    if (GIReceiverResponse.Load(int3(pixel,0)).a<0.5) return;
    float depth=GIDepth.Load(int3(pixel,0));
    float2 oct=GINormal.Load(int3(pixel,0)).xy*2-1;
    float3 n=float3(oct,1-abs(oct.x)-abs(oct.y));
    if(n.z<0) n.xy=(1-abs(n.yx))*float2(n.x>=0?1:-1,n.y>=0?1:-1);
    n=normalize(n);
    float2 uv=(float2(pixel)+0.5)/float2(GIExtentSamplesSeed.xy);
    float4 world=mul(GIInverseViewProjection,float4(uv.x*2-1,1-uv.y*2,depth,1));
    const bool backfacing=dot(n,GICameraAndDistance.xyz-world.xyz/world.w)<0;
    float3 origin=world.xyz/world.w+n*GIEnvironmentAndBias.y;
    bool valid=all(isfinite(origin)) && all(isfinite(n)) && GIExtentSamplesSeed.z>0 && GIExtentSamplesSeed.z<=16 &&
        RVXExposureStateIsValid(GIExposure[0]);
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
    for(uint sampleIndex=0;valid && sampleIndex<GIExtentSamplesSeed.z;++sampleIndex)
    {
        uint seed=GIHash(pixel.x+pixel.y*GIExtentSamplesSeed.x);
        uint sequenceIndex=GIExtentSamplesSeed.w*GIExtentSamplesSeed.z+sampleIndex;
#if RVX_GI_ENVIRONMENT_MIS
        float weight;
        const float3 direction = GISampleDiffuse(n, diffuseGuide,
            RVX_DiffuseGIPathSample(sequenceIndex, seed, 0u), weight);
        const float3 radiance = GITraceIncident(origin,direction,sequenceIndex,seed,
            valid,rayCount,hitCount,transmissionCount);
        sum += radiance * weight;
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
#endif
            valid, rayCount, hitCount, transmissionCount);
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
        if (valid && guide.w>0.5 && any(response>0))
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
                float3 direction = RVX_SampleReflectionPrefilter(reflection, roughness, index, seed, weight);
                if (weight<=0 || dot(direction,n)<=0) continue;
                uint before=rayCount;
                float3 incoming=GITraceIncident(origin,direction,index,seed,
#if RVX_GI_POINT_BOUNCE_REFERENCE
                    false, pointSamples,
#endif
                    valid,rayCount,hitCount,transmissionCount);
                reflectionRays+=rayCount-before;
                reflected+=incoming*weight; weightSum+=weight;
            }
        }
        irradiance=GIReceiverResponse.Load(int3(pixel,0)).rgb*irradiance/RVX_DIFFUSE_GI_PI+
            response*(weightSum>0 ? reflected/weightSum : 0);
    }
#if RVX_GI_POINT_BOUNCE_REFERENCE
    if (pointEnabled && valid)
        GIRecordPointSamples(world.xyz / world.w, n, GIReceiverResponse.Load(int3(pixel, 0)).rgb,
            irradiance, pointSamples, valid);
#endif
    irradiance*=RVXExposureProducerScale(GIExposure[0]);
    if(!RVX_IsDiffuseGIRadiance(irradiance) || any(irradiance>65504.0)) GIInvalid(128);
    valid=valid && RVX_IsDiffuseGIRadiance(irradiance) && all(irradiance<=65504.0);
    // Aggregate diagnostics per wave after all trace calls. Per-ray atomics
    // otherwise serialize millions of rays on a single global address.
    uint rays=WaveActiveSum(rayCount), hits=WaveActiveSum(hitCount);
    uint transmission=WaveActiveSum(transmissionCount);
    uint invalid=WaveActiveCountBits(!valid), receivers=WaveActiveCountBits(true);
    uint backfaces=WaveActiveCountBits(backfacing);
    uint reflectedRays=WaveActiveSum(reflectionRays);
    if(WaveIsFirstLane())
    {
        GIDiagnostics.InterlockedAdd(0,rays);GIDiagnostics.InterlockedAdd(4,invalid);
        GIDiagnostics.InterlockedAdd(8,hits);GIDiagnostics.InterlockedAdd(12,transmission);
        GIDiagnostics.InterlockedAdd(32,receivers);GIDiagnostics.InterlockedAdd(36,backfaces);
        GIDiagnostics.InterlockedAdd(40,reflectedRays);
    }
    if(!valid) { GIOutput[pixel]=float4(0,0,0,-1); return; }
    GIOutput[pixel]=float4(irradiance,1);
}
