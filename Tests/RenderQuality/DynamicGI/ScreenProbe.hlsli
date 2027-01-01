// Lab-only. Each cell retains a rotating full transport sample.
// Reuse requires a nearby coplanar receiver with matching diffuse response.
bool CanGatherScreenProbe(uint2 pixel, float3 world, float3 normal, out uint2 anchor)
{
    const uint phase = GIExtentSamplesSeed.w & 3u;
#if RVX_PROBE_SPACING == 4
    // Rotate inside the central four pixels so every member is in the
    // radius-two filter footprint even at the outside corners.
    anchor = (pixel & ~3u) + 1u + uint2(phase & 1u, phase >> 1u);
#else
    anchor = (pixel & ~1u) + uint2(phase & 1u, phase >> 1u);
#endif
    if (all(anchor == pixel) || any(anchor >= GIExtentSamplesSeed.xy) || GIEnvironmentAndBias.w != 0)
        return false;
    const float4 response = GIReceiverResponse.Load(int3(anchor, 0));
    const float4 current = GIReceiverResponse.Load(int3(pixel, 0));
    if (!all(isfinite(response)) || !all(isfinite(current)) || response.a < 0.5 ||
        any(abs(response.rgb - current.rgb) > 0.04))
        return false;
    const float2 oct = GINormal.Load(int3(anchor, 0)).xy * 2 - 1;
    float3 n = float3(oct, 1-abs(oct.x)-abs(oct.y));
    if (n.z < 0)
        n.xy = (1-abs(n.yx))*float2(n.x>=0?1:-1, n.y>=0?1:-1);
    n = normalize(n);
    if (!all(isfinite(n)) || dot(n, normal) < 0.99)
        return false;
    const float2 uv = (float2(anchor)+0.5)/float2(GIExtentSamplesSeed.xy);
    const float depth = GIDepth.Load(int3(anchor,0));
    const float4 p = mul(GIInverseViewProjection, float4(uv.x*2-1,1-uv.y*2,depth,1));
    if (!all(isfinite(p)) || p.w <= 1.e-6)
        return false;
    const float3 delta = p.xyz / p.w - world;
    const float scale = max(0.1, length(world - GICameraAndDistance.xyz));
    return length(delta) < min(0.025, 0.004 * scale) &&
           max(abs(dot(delta, normal)), abs(dot(delta, n))) < min(0.002, 0.0005 * scale);
}
