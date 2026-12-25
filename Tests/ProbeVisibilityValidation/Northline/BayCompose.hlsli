#include "BayLayout.hlsli"

[numthreads(8,8,1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    uint bytes;
    Diagnostics.GetDimensions(bytes);
    if (bytes != BAY_BYTES) return;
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
            [loop] for(uint i=0; i<BAY_BLOCKS; ++i)
            {
                float4 t = asfloat(Diagnostics.Load4(BAY_PARTIAL + (id.x*BAY_BLOCKS+i)*16));
                ok = ok && t.w == 1 && all(isfinite(t.xyz)) && all(t.xyz >= 0);
                sum += t.xyz;
            }
            float3 value = sum / BAY_BLOCKS;
            ok = ok && all(isfinite(value)) && all(value >= 0);
            Diagnostics.Store4(BAY_FIELD + (slice.x + id.x)*16, asuint(float4(value,ok ? 1 : 0)));
            uint old;
            Diagnostics.InterlockedAdd(ok ? 216u : 4u, 1u, old);
        }
    }

    const float4 scene = Scene.Load(int3(id.xy,0));
    float3 color = scene.rgb;
    if (all(id.xy >= BAY_MIN) && all(id.xy < BAY_MIN + BAY_EXTENT))
    {
        float4 irradiance = FilteredIrradiance.Load(int3(id.xy,0));
        if (irradiance.a > 0.5)
        {
            float3 bounce = DiffuseResponse.Load(int3(id.xy,0)).rgb * irradiance.rgb / RVX_DIFFUSE_GI_PI;
            const uint offset = BAY_PIXELS + ((id.y-BAY_MIN.y)*BAY_EXTENT + id.x-BAY_MIN.x)*64;
            Diagnostics.Store(offset + 60u, asuint(bounce.x));
            if (Diagnostics.Load(72u) != 3u)
                color += bounce;
        }
    }
    Output[id.xy] = float4(color,scene.a);
}
