#ifndef RVX_DIFFUSE_GI_RECOVERY_HLSLI
#define RVX_DIFFUSE_GI_RECOVERY_HLSLI

// Immediately after a reset the illumination history has not accumulated.
// Reconstruct a display-only estimate. Never filter the material response,
// re-expose values, or overwrite the diffuse/coat history buffers.
// Presentation TAA still receives the normal final HDR composite.
float RVX_RecoveryZ(float value)
{
    float denom=value*DepthProjection.z-DepthProjection.x;
    return abs(denom)>1.e-8 ? abs((DepthProjection.y-value*DepthProjection.w)/denom) : 0;
}

float RVX_RecoverySlope(int2 p, int2 dir, float z)
{
    const int2 last=int2(ExtentAndStep.xy)-1;
    float a=z-Depth.Load(int3(max(p-dir,0),0));
    float b=Depth.Load(int3(min(p+dir,last),0))-z;
    // Device depth is affine on a projected planar triangle. The smaller
    // one-sided change avoids fitting the plane through an occlusion edge.
    return abs(a)<abs(b) ? a:b;
}

struct RVX_RecoverySurface
{
    int2 pixel;
    uint material;
    float3 normal;
    float z;
    float2 slope;
    float tolerance;
};

float RVX_RecoveryTap(RVX_RecoverySurface surface, int2 offset, out float3 value)
{
    value = 0;
    const int2 q = surface.pixel + offset;
    if (any(q < 0) || any(q >= int2(ExtentAndStep.xy))) return 0;
    const int2 mid = surface.pixel + offset/2;
    if (MaterialIdentity.Load(int3(q,0)) != surface.material ||
        MaterialIdentity.Load(int3(mid,0)) != surface.material) return 0;

    const float4 other = Irradiance.Load(int3(q,0));
    if (other.a < .999 || !all(isfinite(other))) return 0;
    const float normalDot = dot(surface.normal, DecodeNormal(Normal.Load(int3(q,0)).xy));
    if (!(normalDot >= .94)) return 0;

    const float change = dot(surface.slope, float2(offset));
    const float deviation = abs(LinearDepth(q)-RVX_RecoveryZ(surface.z+change))/surface.tolerance;
    const float middleError = abs(LinearDepth(mid)-RVX_RecoveryZ(surface.z+change*.5));
    if (!(deviation <= 2 && middleError <= surface.tolerance)) return 0;
    value = other.rgb;
    return exp2(-32.0*(1.0-saturate(normalDot))-deviation*deviation);
}

float4 RVX_ReconstructIrradiance(uint2 pixel, float4 center)
{
    if (center.a < .999 || !all(isfinite(center))) return center;
    const int2 p = int2(pixel);
    const float z = Depth.Load(int3(p,0));
    const float distance = RVX_RecoveryZ(z);
    if (!(distance > 0) || !isfinite(distance)) return center;
    const int stride = int(ExtentAndStep.z);
    RVX_RecoverySurface surface;
    surface.pixel = p;
    surface.z = z;
    surface.normal = DecodeNormal(Normal.Load(int3(p,0)).xy);
    surface.material = MaterialIdentity.Load(int3(p,0));
    surface.slope = float2(RVX_RecoverySlope(p,int2(1,0),z),RVX_RecoverySlope(p,int2(0,1),z));
    surface.tolerance = max(.003,distance*(.0025+.0005*stride));

    float3 sum = center.rgb;
    float total = 1.0;
    const float kernel[3] = {1.0,4.0/6.0,1.0/6.0};
    // A one-sided footprint moves its centroid inward and brightens dark
    // trim along a window. Pair opposite taps and use their common support.
    // Even at an occlusion the kernel preserves a linear irradiance ramp.
    [loop] for (int y=0; y<=2; ++y)
    {
        [unroll] for (int x=-2; x<=2; ++x)
        {
            if (y==0 && x<=0) continue;
            const int2 offset = int2(x,y)*stride;
            float3 a,b;
            const float forward = RVX_RecoveryTap(surface,offset,a);
            if (forward<=0) continue;
            const float backward = RVX_RecoveryTap(surface,-offset,b);
            const float weight = kernel[abs(x)]*kernel[y]*min(forward,backward);
            sum += (a+b)*weight;
            total += 2.0*weight;
        }
    }
    const float blend = float((ExtentAndStep.w>>8u)&255u)/255.0;
    return float4(lerp(center.rgb,sum/total,blend),center.a);
}

#endif
