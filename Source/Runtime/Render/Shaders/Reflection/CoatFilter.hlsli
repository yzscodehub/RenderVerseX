// Selected clearcoat only. The trace is in pre-exposed linear RGB, before
// application of the current screen/probe residual. No color from the other
// lobes enters either the spatial neighborhood or the temporal estimate.
#include "../Include/Exposure.hlsli"
#include "HybridCoatRoute.hlsli"

#ifndef RVX_COAT_DIAGNOSTICS
#error Select the capture or budget permutation
#endif

cbuffer CoatFrame : register(b0)
{
    column_major float4x4 CurrentToPrevious;
    float4 Depth;
    float4 PreviousDepth;
    float4 PreviousEyeClip;
    float4 InverseFocal;
    uint4 Grid;   // extent, mode (spatial bit 0, temporal bit 1), history offered
    uint4 Limits; // material slots, proposals, recording sequence, policy
};
Texture2D<float4> Raw : register(t1);
Texture2D<float> DeviceDepth : register(t2);
Texture2D<float4> Guide : register(t3);
Texture2D<uint> Material : register(t4);
Texture2D<float4> Response : register(t5);
Texture2D<float> Route : register(t6);
Texture2D<float4> Scene : register(t7);
Texture2D<float4> Baseline : register(t8);
Texture2D<float4> PriorColor : register(t9);
Texture2D<uint4> PriorSurface : register(t10);
StructuredBuffer<RVXExposureState> Exposure : register(t11);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> Output : register(u12);
[[vk::image_format("rgba16f")]] RWTexture2D<float4> HistoryColor : register(u13);
[[vk::image_format("rgba32ui")]] RWTexture2D<uint4> HistorySurface : register(u14);
RWByteAddressBuffer Counters : register(u15);

static const uint RVX_SKIP = 0;
static const uint RVX_COLD = 1;
static const uint RVX_OUTSIDE = 2;
static const uint RVX_RECEIVER = 3;
static const uint RVX_HIT = 4;
static const uint RVX_CHANGE = 5;
static const uint RVX_REUSE = 6;
static const uint RVX_NO_RAY = 7;
static const float RVX_SKY = 65504.0;

#include "CoatGather.hlsli"
#include "CoatReprojection.hlsli"
#include "CoatDiagnostics.hlsli"

[numthreads(8,8,1)]
void CSMain(uint3 id : SV_DispatchThreadID, uint3 block : SV_GroupID, uint lane : SV_GroupIndex)
{
    [unroll] for (uint n=0;n<3;++n)
    {
        uint k = lane + 64u*n;
        if (k < 144u)
            Tile[k] = LoadCoat(int2(block.xy*8u)+int2(k%12u,k/12u)-2);
    }
    GroupMemoryBarrierWithGroupSync();
    const uint2 pixel = id.xy;
    if (any(pixel >= Grid.xy)) return;

    const uint tile = (lane/8u+2u)*12u + (lane%8u+2u);
    const int3 at = int3(pixel,0);
    const CoatTap tap = Tile[tile];
    const float4 scene = Scene.Load(at);
    const float4 guide = Guide.Load(at);
    const float tag = Response.Load(at).a;
    const float z = DeviceDepth.Load(at);
    const float route = Route.Load(at);
    const float3 baseline = Baseline.Load(at).rgb;
    const RVXExposureState exposure = Exposure[0];
    float residual;
    const bool encoded = RVX_DecodeCoatFallback(route,residual);
    const bool selected = RVX_IsSelectedCoat(guide.w,tag);
    const bool active = encoded && selected && residual>0;
    const float4 raw = tap.raw;
    bool valid = all(isfinite(scene)) && all(isfinite(raw)) && all(raw.rgb >= 0) &&
                 encoded == selected && (active == (raw.w!=0)) && RVXExposureStateIsValid(exposure);
    Estimate current = (Estimate)0;
    Reuse reuse = (Reuse)0;
    float4 history = 0;
    uint4 surface = 0;
    float4 color = scene;
    bool clamped = false;
    [branch] if (active && valid)
    {
        valid = tap.depth>0 && isfinite(tap.depth) && all(isfinite(baseline)) && all(baseline>=0) &&
                tap.material<Limits.x && all(isfinite(tap.normal)) && all(isfinite(guide));
        current = GatherCoat(tile,tap);
        reuse = ReprojectCoat(pixel,z,tap,current,exposure);
        const float3 estimate = lerp(current.color,reuse.prior.rgb,reuse.weight);
        history = float4(estimate,1.0/(1.0-reuse.weight));
        const float innovation = CoatY(current.color-reuse.prior.rgb);
        const float variance = lerp(current.sigma*current.sigma,reuse.sigma*reuse.sigma,reuse.weight)
                             + reuse.weight*(1.0-reuse.weight)*innovation*innovation;
        const float sigma = sqrt(max(variance,0));
        surface = uint4(asuint(z),tap.material,CoatPackGuide(float4(guide.xyz,-tag)),
                        f32tof16(raw.w) | (f32tof16(min(sigma,65504.0))<<16u));
        const float3 value = scene.rgb + residual*(estimate-baseline);
        clamped = any(value<0);
        color = float4(max(0,value),scene.a);
        valid = valid && all(isfinite(history)) && all(history>=0) && all(history<=65504.0)
                      && all(isfinite(color)) && all(color<=65504.0) && isfinite(sigma);
    }
    if (!valid)
    {
        Counters.InterlockedAdd(100u,1u);
        color = scene;
        history = 0;
        surface = 0;
    }
    Output[pixel] = color;
    HistoryColor[pixel] = history;
    HistorySurface[pixel] = surface;

#if RVX_COAT_DIAGNOSTICS
    RecordCoatProbe(pixel,z,tag,residual,route,guide,baseline,scene,tap,
                    current,reuse,history,color,clamped,exposure);
#endif
}
