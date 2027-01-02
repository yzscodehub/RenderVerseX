Texture2D<float4> Irradiance : register(t0);
Texture2D<float> Depth : register(t1);
Texture2D<float4> Normal : register(t2);
Texture2D<uint> MaterialIdentity : register(t5);
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> Output : register(u3);
cbuffer Parameters : register(b4)
{
    float4 DepthProjection;
    uint4 ExtentAndStep;
    float4x4 ProbeInverseViewProjection;
    float4 ProbeCameraPosition;
};
float3 DecodeNormal(float2 encoded)
{
    float2 p=encoded*2-1;
    float3 n=float3(p,1-abs(p.x)-abs(p.y));
    if(n.z<0) n.xy=(1-abs(n.yx))*float2(n.x>=0?1:-1,n.y>=0?1:-1);
    return normalize(n);
}
float LinearDepth(uint2 p)
{
    float depth=Depth.Load(int3(p,0));
    float denominator=depth*DepthProjection.z-DepthProjection.x;
    return abs(denominator)>1e-8 ? abs((DepthProjection.y-depth*DepthProjection.w)/denominator) : 0;
}
#include "SceneGIProbeSelection.hlsli"

// Only a traced sample contributes to the kernel. A scattered center still
// carries real incident lighting and can stand alone at a rejected edge.
float4 RVXFilterSceneGIProbe(uint2 pixel, float4 center)
{
    const bool first = ExtentAndStep.z == 1u;
    if (center.a == 0.0 || center.a == -1.0) return center;
    if ((center.a != 1.0 && !(first && center.a == 0.5)) ||
        !all(isfinite(center.rgb)) || any(center.rgb < 0.0))
        return float4(0, 0, 0, -1);
    const float3 normal = DecodeNormal(Normal.Load(int3(pixel, 0)).xy);
    const float depth = LinearDepth(pixel);
    const uint material = MaterialIdentity.Load(int3(pixel, 0));
    const float4 fallback = float4(center.rgb, 1.0);
    if (!(depth > 0.0) || !isfinite(depth) || !all(isfinite(normal)) || material == 0xffffffffu)
        return fallback;
    float3 sum = 0.0;
    float total = 0.0;
    for (int y = -2; y <= 2; ++y) for (int x = -2; x <= 2; ++x)
    {
        const int2 p = int2(pixel) + int2(x, y) * int(ExtentAndStep.z);
        if (any(p < 0) || any(p >= int2(ExtentAndStep.xy))) continue;
        const float4 value = Irradiance.Load(int3(p, 0));
        if (value.a != 1.0 || !all(isfinite(value.rgb)) || any(value.rgb < 0.0) ||
            MaterialIdentity.Load(int3(p, 0)) != material) continue;
        const float agreement = dot(normal, DecodeNormal(Normal.Load(int3(p, 0)).xy));
        const float otherDepth = LinearDepth(uint2(p));
        if (!(agreement >= 0.9) || !isfinite(agreement) || !isfinite(otherDepth) || otherDepth <= 0.0)
            continue;
        const float weight = exp(-0.25 * float(x*x + y*y)) * pow(saturate(agreement), 32.0) *
            exp(-abs(depth - otherDepth) / max(0.002, depth * 0.01));
        sum += value.rgb * weight;
        total += weight;
    }
    const float3 filtered = sum / max(total, 1.e-8);
    return total > 1.e-8 && all(isfinite(filtered)) && all(filtered <= 65504.0)
        ? float4(filtered, 1.0) : fallback;
}
#ifndef RVX_GI_RECOVERY
#define RVX_GI_RECOVERY 0
#endif
#if RVX_GI_RECOVERY == 1
#include "DiffuseGIRecovery.hlsli"
#elif RVX_GI_RECOVERY != 0
#error Unknown irradiance reconstruction mode
#endif
[numthreads(8,8,1)]
void CSMain(uint3 id:SV_DispatchThreadID)
{
    // All 64 lanes must reach the barriers, including partial edge groups.
    if (ExtentAndStep.w == 4u)
    {
        RVXBuildSceneGIProbePlan(id.xy);
        return;
    }
    if(any(id.xy>=ExtentAndStep.xy)) return;
    float4 center=Irradiance.Load(int3(id.xy,0));
    if (ExtentAndStep.w == 8u)
    {
        Output[id.xy] = RVXFilterSceneGIProbe(id.xy, center);
        return;
    }
#if RVX_GI_RECOVERY
    if ((ExtentAndStep.w & 2u) != 0u)
    {
        Output[id.xy]=RVX_ReconstructIrradiance(id.xy,center);
        return;
    }
#endif
    if(center.a<0.5) {Output[id.xy]=center;return;}
    float3 normal=DecodeNormal(Normal.Load(int3(id.xy,0)).xy);
    float depth=LinearDepth(id.xy);
    float3 sum=0; float total=0;
    for(int y=-2;y<=2;++y) for(int x=-2;x<=2;++x)
    {
        int2 p=clamp(int2(id.xy)+int2(x,y)*int(ExtentAndStep.z),int2(0,0),int2(ExtentAndStep.xy)-1);
        float4 value=Irradiance.Load(int3(p,0));
        if(value.a<0.5) continue;
        // Irradiance is material-independent, while materialized radiance
        // includes albedo and lobe response. Never spread it across materials.
        if(ExtentAndStep.w!=0 && MaterialIdentity.Load(int3(p,0))!=MaterialIdentity.Load(int3(id.xy,0))) continue;
        float agreement=saturate(dot(normal,DecodeNormal(Normal.Load(int3(p,0)).xy)));
        if(agreement<0.9) continue;
        float weight=exp(-0.5*float(x*x+y*y)/2.0)*pow(agreement,32.0)*
            exp(-abs(depth-LinearDepth(p))/max(0.002,depth*0.01));
        sum+=value.rgb*weight;total+=weight;
    }
    Output[id.xy]=float4(sum/max(total,1e-8),center.a);
}
