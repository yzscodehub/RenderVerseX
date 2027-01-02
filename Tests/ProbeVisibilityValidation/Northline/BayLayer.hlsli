#ifndef RVX_BAY_LAYER_HLSLI
#define RVX_BAY_LAYER_HLSLI

#include "BayLayout.hlsli"

// Isolated static Bay reference only. Counter bytes 416..511 contain
// the segment splits. The otherwise-unused 256-site field holds twelve
// 128-byte visibility witnesses and the 160 per-instance histograms.
static const uint RVX_LAYER_MISS = 0;
static const uint RVX_LAYER_OPAQUE = 1;
static const uint RVX_LAYER_COAT = 2;
static const uint RVX_LAYER_BLEND = 3;
static const uint RVX_LAYER_THIN = 4;
static const uint RVX_LAYER_UNKNOWN = 5;

uint LayerClass(GIPayload hit)
{
    if (hit.hit == GI_MISS) return RVX_LAYER_MISS;
    if (hit.hit == GI_UNSUPPORTED) return RVX_LAYER_COAT;
    if (hit.hit == GI_DIFFUSE) return RVX_LAYER_OPAQUE;
    const RayTracingInstanceMaterialMetadata m = GIMaterials[hit.contact.x & 255u];
    const float transmission = m.ClearcoatAndTransmission.w;
    if (transmission == 0.0 && (m.Flags & RT_MATERIAL_TRANSPARENT) != 0)
        return RVX_LAYER_BLEND;
    if (m.ShadingModel == 3 && transmission == 1.0 && m.VolumeParameters.y == 0.0 &&
        (m.Flags & RT_MATERIAL_ALPHA_TEST) == 0 && (m.SourceTextureFlags & ~31u) == 0)
        return RVX_LAYER_THIN;
    return RVX_LAYER_UNKNOWN;
}

void BayCount(uint offset)
{
    uint unused;
    GIDiagnostics.InterlockedAdd(offset,1u,unused);
}

void CountLayer(GIPayload hit, uint kind, bool shadow)
{
    if (kind < RVX_LAYER_COAT) return;
    // Render-table identity determines the material class. The alpha
    // histogram must use the post-texture value, not the scalar factor.
    if (kind == RVX_LAYER_BLEND)
        BayCount((shadow ? 448u : 432u) + 4*(hit.contact.x >> 30));
    const uint instance = hit.contact.x & 255u;
    const uint face = (hit.contact.x >> 8) & 1u;
    BayCount(BAY_FIELD + 12*128 + 16*instance + (shadow ? 8 : 0) + face*4);
}

// Do not skip a second interface only a few millimeters away. Keep the
// original origin, normalized ray and finite endpoint. Advance just the
// lower bound to the next representable positive t.
GIPayload ContinueLayer(RayDesc ray, GIPayload first, inout bool valid)
{
    GIPayload next = (GIPayload)0;
    next.valid = 1;
    const float firstT = asfloat(first.contact.y);
    if (!(firstT >= ray.TMin && firstT <= ray.TMax))
    {
        valid = GIInvalid(0x4000000u);
        return next;
    }
    ray.TMin = asfloat(first.contact.y+1u);
    if (ray.TMin < ray.TMax)
    {
        TraceRay(GIScene,RAY_FLAG_NONE,255,0,1,0,ray,next);
        valid = valid && next.valid != 0;
    }
    return next;
}

struct LayerQuery
{
    GIPayload last;
    float3 weight;
    bool advanced;
};

LayerQuery ResolveLayer(RayDesc ray, GIPayload first, bool shadow, bool crossed,
                        bool collect, inout bool valid)
{
    LayerQuery result;
    result.last = first;
    result.weight = 1;
    result.advanced = false;
    if (!valid || !first.valid)
    {
        valid = false;
        return result;
    }
    const uint kind = LayerClass(first);
    if (collect) CountLayer(first,kind,shadow);
#if defined(RVX_BAY_SINGLE_LAYER) || defined(RVX_BAY_OPACITY)
#if defined(RVX_BAY_OPACITY)
    // A sensitivity test for one geometric coverage event on the lamp
    // segment. Leave camera-side blend and physical glass unsupported.
    const bool eligible = shadow && kind == RVX_LAYER_BLEND;
    if (eligible && ((first.contact.x >> 30) == 3 ||
                     (GIMaterials[first.contact.x & 255u].Flags & RT_MATERIAL_ALPHA_TEST) != 0))
    {
        valid = GIInvalid(0x4000000u);
        result.weight = 0;
        return result;
    }
    if (eligible && (first.contact.x >> 30) == 2)
    {
        result.last.hit = GI_DIFFUSE;
        result.weight = 0;
        if (collect) BayCount(508);
        return result;
    }
    if (eligible)
#else
    if (kind == RVX_LAYER_THIN)
#endif
    {
        if (crossed)
        {
            if (collect) BayCount(496);
            return result;
        }
        result.last = ContinueLayer(ray,first,valid);
        result.weight = first.transport;
        result.advanced = true;
        if (valid && collect)
        {
            const uint terminal = LayerClass(result.last);
            const uint category = terminal == RVX_LAYER_MISS ? 0 :
                terminal == RVX_LAYER_OPAQUE ? 1 : terminal == RVX_LAYER_COAT ? 3 : 2;
            BayCount((shadow ? 480u : 464u) + category*4);
            if (asfloat(first.contact.y+1u) < ray.TMax)
            {
                BayCount(shadow ? 428u : 424u);
                BayCount(0);
            }
        }
    }
#endif
    return result;
}

// Finite, measured segments in the pinned cooked scene. Limits bracket
// the surfaces. They are already ray limits, with no second bias deduction.
void LayerWitness(uint lane, inout bool valid)
{
    const float3 origins[5] = {
        float3(-0.739199255,2.281000525,-4.948347844),
        float3(-0.780729604,2.216449998,-4.907498262),
        float3(-0.497391583,0.428469924,1.611517314),
        float3(8.350000000,1.237999956,2.441666643),
        float3(0.374640694,0.291424284,0.772538064)};
    const float3 directions[5] = {
        float3(-0.996917391,0.0,-0.078458371),
        float3(-0.842902932,0.537921058,0.012473270),
        float3(-0.054496121,0.997568842,-0.043434762),
        float3(-1.0,0.0,0.0),
        float3(0.097526779,0.983497510,0.152384956)};
    const float ends[12] = {0.115,0.125,0.298,0.115,0.125,0.276,0.019,0.0231,0.028,0.345,0.36,0.36};
    const uint group = lane<9 ? lane/3 : lane<11 ? 3 : 4;
    RayDesc ray;
    ray.Origin = origins[group];
    ray.Direction = normalize(directions[group]);
    ray.TMin = GIEnvironmentAndBias.z;
    ray.TMax = ends[lane];
    GIPayload first = (GIPayload)0;
    first.valid = 1;
    TraceRay(GIScene,RAY_FLAG_NONE,255,0,1,0,ray,first);
    LayerQuery query = ResolveLayer(ray,first,true,false,false,valid);
    if (!valid) return;
    GIPayload next = (GIPayload)0;
    if (query.advanced) next = query.last;
    uint4 one = uint4(0xffffffffu,0,0,0);
    uint4 two = one;
    uint4 ids = 0;
    uint textureFlags = 0;
    if (first.hit != GI_MISS)
    {
        one = uint4(first.contact,LayerClass(first));
        one.x &= 0x3fffffffu;
        const RayTracingInstanceMaterialMetadata m = GIMaterials[first.contact.x & 255u];
        ids.xy = m.MaterialId;
        textureFlags = m.SourceTextureFlags;
    }
    if (next.hit != GI_MISS)
    {
        two = uint4(next.contact,LayerClass(next));
        two.x &= 0x3fffffffu;
        ids.zw = GIMaterials[next.contact.x & 255u].MaterialId;
    }
    const uint state = query.last.hit == GI_MISS ? 0 :
        query.last.hit == GI_TRANSMISSION ? 2 : 1;
    const uint at = BAY_FIELD + lane*128;
    GIDiagnostics.Store4(at,one);
    GIDiagnostics.Store4(at+16,two);
    GIDiagnostics.Store4(at+32,uint4(asuint(first.normal),textureFlags));
    GIDiagnostics.Store4(at+48,uint4(asuint(first.transport),0));
    GIDiagnostics.Store4(at+64,uint4(asuint(state == 0 ? query.weight : float3(0,0,0)),state));
    GIDiagnostics.Store4(at+80,ids);
    GIDiagnostics.Store4(at+96,asuint(float4(ray.Origin,ray.TMax)));
    GIDiagnostics.Store4(at+112,asuint(float4(ray.Direction,ray.TMin)));
}
#endif
