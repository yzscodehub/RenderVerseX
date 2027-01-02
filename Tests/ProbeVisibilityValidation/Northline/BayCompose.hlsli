#include "BayLayout.hlsli"

#if defined(RVX_BAY_SPLIT)
// This is a separate graph pass. Keep the full irradiance texture valid
// for the spatial filter and temporal history, even in RawDiffuse mode.
// Only reference receivers have outstanding partials. Raygen has already
// initialized every pixel and filled any usable resident samples.
void FinishBaySamples(uint linearId)
{
    if (linearId >= BAY_WINDOW_PIXELS) return;
    const uint offset = BAY_PIXELS + linearId*64;
    if ((Diagnostics.Load(offset+12) >> 30) != 2u) return;
    const uint2 origin = Diagnostics.Load2(236);
    const uint2 extent = Diagnostics.Load2(244);
    if (extent.x == 0 || extent.x*extent.y != BAY_WINDOW_PIXELS)
    {
        uint old;
        Diagnostics.InterlockedAdd(4u,1u,old);
        return;
    }
    const uint2 pixel = origin + uint2(linearId%extent.x,linearId/extent.x);
    float3 sum = 0;
    bool ok = true;
    [unroll] for (uint i=0; i<BAY_SLICES; ++i)
    {
        const uint4 raw = Diagnostics.Load4(BAY_SHARDS + (linearId*BAY_SLICES+i)*16);
        ok = ok && raw.w == (i+1) && all(isfinite(asfloat(raw.xyz))) && all(asfloat(raw.xyz)>=0);
        sum += asfloat(raw.xyz);
    }
    const float3 incoming = sum / BAY_SLICES;
    const float3 exposed = incoming * RVX_DIFFUSE_GI_PI * asfloat(Diagnostics.Load(212));
    if (!ok || !all(isfinite(exposed)) || any(exposed > 65504))
    {
        uint old;
        Diagnostics.InterlockedAdd(4u,1u,old);
        return;
    }
    Output[pixel] = float4(exposed,1);
#if !defined(RVX_BAY_BUDGET)
    Diagnostics.Store3(offset+48,asuint(incoming * DiffuseResponse.Load(int3(pixel,0)).rgb));
#endif
}
#endif

[numthreads(8,8,1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    uint bytes;
    Diagnostics.GetDimensions(bytes);
    if (bytes != BAY_BYTES) return;
#if defined(RVX_BAY_SPLIT)
    if (DiagnosticView.z == 1)
    {
        FinishBaySamples(id.y*240+id.x);
        return;
    }
#endif
    uint width, height;
    Output.GetDimensions(width,height);
    if (id.x>=width || id.y>=height) return;
    // UAV dependency on the ray pass. Independent output sites per thread.
    if (id.y == 0 && id.x < BAY_BATCH)
    {
        const uint2 slice = Diagnostics.Load2(64);
        if (id.x < slice.y && slice.x + id.x < BAY_SITES)
        {
            float3 sum = 0;
            bool ok = true;
#if defined(RVX_BAY_COVERAGE)
            uint tag = 0;
#endif
            [loop] for(uint i=0; i<BAY_BLOCKS; ++i)
            {
                uint4 raw = Diagnostics.Load4(BAY_PARTIAL + (id.x*BAY_BLOCKS+i)*16);
                float4 t = asfloat(raw);
                ok = ok && all(isfinite(t.xyz)) && all(t.xyz >= 0);
#if defined(RVX_BAY_COVERAGE)
                if (i == 0) tag = raw.w;
                ok = ok && tag != 0 && raw.w == tag;
#else
                ok = ok && t.w == 1;
#endif
                sum += t.xyz;
            }
            float3 value = sum / BAY_BLOCKS;
            ok = ok && all(isfinite(value)) && all(value >= 0);
            uint old;
#if defined(RVX_BAY_COVERAGE)
            Diagnostics.Store4(BAY_FIELD + (slice.x + id.x)*16, uint4(asuint(value),ok ? tag : 0));
            if (ok && tag != BAY_NO_SURFACE)
                Diagnostics.InterlockedAdd(252,1,old);
#else
            Diagnostics.Store4(BAY_FIELD + (slice.x + id.x)*16, asuint(float4(value,ok ? 1 : 0)));
#endif
            Diagnostics.InterlockedAdd(ok ? 216u : 4u, 1u, old);
        }
    }

    const float4 scene = Scene.Load(int3(id.xy,0));
    float3 color = scene.rgb;
#if defined(RVX_BAY_COVERAGE)
    const uint2 origin = Diagnostics.Load2(236);
    const uint2 extent = Diagnostics.Load2(244);
#else
    const uint2 origin = BAY_MIN;
    const uint2 extent = BAY_EXTENT;
#endif
    if (all(id.xy >= origin) && all(id.xy < origin + extent))
    {
        float4 irradiance = FilteredIrradiance.Load(int3(id.xy,0));
        if (irradiance.a > 0.5)
        {
            const uint linearId = (id.y-origin.y)*extent.x + id.x-origin.x;
            const uint offset = BAY_PIXELS + linearId*64;
            const float3 albedo = DiffuseResponse.Load(int3(id.xy,0)).rgb;
            float3 bounce = albedo * irradiance.rgb / RVX_DIFFUSE_GI_PI;
#if !defined(RVX_BAY_BUDGET)
            Diagnostics.Store(offset + 60u, asuint(bounce.x));
#endif
            if (Diagnostics.Load(72u) != 3u)
                color += bounce;
        }
    }
    Output[id.xy] = float4(color,scene.a);
}
