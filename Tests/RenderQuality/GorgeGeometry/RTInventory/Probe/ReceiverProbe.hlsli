// Current jittered raster only. The central 2x2 positions are reachable
// from every member of a 4x4 cell by the first spatial pass.
uint2 GorgeAnchor(uint2 pixel, uint phase)
{
    return (pixel & ~3u) + 1u + uint2(phase & 1u, phase >> 1u);
}

#if defined(RVX_GORGE_PROBE_RAY)
bool GorgeReceiver(uint2 p, out float3 position, out float3 normal)
{
    const int3 address = int3(p,0);
    const float depth = GIDepth.Load(address);
    const float4 response = GIReceiverResponse.Load(address);
    const float2 oct = GINormal.Load(address).xy*2-1;
    const float2 uv = (float2(p)+0.5)/float2(GIExtentSamplesSeed.xy);
    const float4 world = mul(GIInverseViewProjection,float4(uv.x*2-1,1-uv.y*2,depth,1));
    position = 0;
    normal = 0;
    if (!(depth > 0 && depth < 1) || !all(isfinite(world)) || world.w <= 1.e-6 ||
        !all(isfinite(response)) || response.a != 1.0 || any(response.rgb < 0) || any(response.rgb > 1) ||
        !all(isfinite(oct)) || any(abs(oct) > 1)) return false;
    position = world.xyz/world.w;
    normal = float3(oct,1-abs(oct.x)-abs(oct.y));
    if (normal.z < 0)
        normal.xy = (1-abs(normal.yx))*float2(normal.x>=0?1:-1,normal.y>=0?1:-1);
    normal = normalize(normal);
    return all(isfinite(position)) && all(isfinite(normal));
}

bool GorgeCompatible(uint2 p, float3 position, float3 normal, float distanceToEye)
{
    float3 q, n;
    if (!GorgeReceiver(p,q,n) || dot(normal,n) < 0.98) return false;
    const float3 eye = GICameraAndDistance.xyz-q;
    const float d = length(eye);
    const float scale = min(d,distanceToEye);
    const float3 delta = q-position;
    // Relative limits scale with the outdoor pixel footprint. Absolute
    // caps prevent accepting large gaps at the far end of the gorge.
    return isfinite(d) && d > 0 && dot(n,eye) > 0.2*d &&
           abs(d-distanceToEye) < 0.005*scale &&
           length(delta) < min(0.40,0.005*scale) &&
           max(abs(dot(delta,normal)),abs(dot(delta,n))) < min(0.035,0.0006*scale);
}

bool GorgeShare(uint2 pixel, out uint phase)
{
    const uint2 cell = pixel >> 2u;
    phase = (GIExtentSamplesSeed.w ^ GIHash(cell.x+640u*cell.y)) & 3u;
    const uint2 anchor = GorgeAnchor(pixel,phase);
    if (any(GIExtentSamplesSeed.xy != uint2(2560,1440)) || GIExtentSamplesSeed.z != 1u ||
        GIEnvironmentAndBias.w != 0.0 || GIPointLightHeader.x != 0u || all(pixel == anchor) ||
        any(pixel == 0u) || any(pixel+1u >= GIExtentSamplesSeed.xy)) return false;

    float3 position, normal;
    if (!GorgeReceiver(pixel,position,normal)) return false;
    const float3 eye = GICameraAndDistance.xyz-position;
    const float d = length(eye);
    if (!isfinite(d) || d <= 0 || dot(normal,eye) <= 0.2*d ||
        !GorgeCompatible(anchor,position,normal,d)) return false;

    // No leaf identity is bound here. Require connected support on both
    // sides of the receiver and anchor; isolated silhouettes trace directly.
    const int2 steps[4] = {int2(-1,0),int2(1,0),int2(0,-1),int2(0,1)};
    [loop] for (uint i=0; i<4; ++i)
    {
        if (!GorgeCompatible(uint2(int2(pixel)+steps[i]),position,normal,d) ||
            !GorgeCompatible(uint2(int2(anchor)+steps[i]),position,normal,d)) return false;
    }
    return true;
}
#else
bool GorgeValid(float4 value)
{
    return value.a == 1.0 && all(isfinite(value.rgb)) && all(value.rgb >= 0.0);
}

bool GorgeRestore(uint2 pixel, inout float4 center, out uint2 source)
{
    source = pixel;
    if (GorgeValid(center)) return true;
    // 2..5 are exact half-float tags, never history weights. Only the first
    // step may dereference one, and an anchor must itself be a traced sample.
    if (ExtentAndStep.z != 1u || ExtentAndStep.w != 0u ||
        !isfinite(center.a) || center.a < 2.0 || center.a > 5.0 ||
        center.a != floor(center.a) || any(center.rgb != 0.0)) return false;
    source = GorgeAnchor(pixel,uint(center.a)-2u);
    if (any(source >= ExtentAndStep.xy) || all(source == pixel)) return false;
    center = Irradiance.Load(int3(source,0));
    return GorgeValid(center);
}
#endif
