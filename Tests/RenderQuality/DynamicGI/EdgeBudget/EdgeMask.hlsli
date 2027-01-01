#if RVX_GI_SEPARATE_POINT
// This experiment uses the room's perspective projection. For clip coordinates
// divided by clip.w, the inverse VP returns homogeneous w = 1 / clip.w.
// Its reciprocal magnitude is axial view depth, independent of reversed Z.
bool EdgeReceiverBoundary(uint2 pixel, float centerW, float3 centerNormal)
{
    const float centerDepth = abs(rcp(centerW));
    const float tolerance = max(0.002, centerDepth * 0.01);
    [unroll]
    for (int i = 0; i < 4; ++i)
    {
        const int signAxis = (i & 1) == 0 ? -1 : 1;
        const int2 q = int2(pixel) + (i < 2 ? int2(signAxis, 0) : int2(0, signAxis));
        if (any(q < 0) || any(q >= int2(GIExtentSamplesSeed.xy))) continue;
        const float depth = GIDepth.Load(int3(q, 0));
        const float2 uv = (float2(q) + 0.5) / float2(GIExtentSamplesSeed.xy);
        const float w = mul(GIInverseViewProjection, float4(uv.x*2-1, 1-uv.y*2, depth, 1)).w;
        if (!isfinite(w) || abs(w) < 1.0e-8 || abs(abs(rcp(w)) - centerDepth) > tolerance)
            return true;
        const float2 oct = GINormal.Load(int3(q, 0)).xy * 2.0 - 1.0;
        float3 n = float3(oct, 1.0 - abs(oct.x) - abs(oct.y));
        if (n.z < 0.0)
            n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0 ? 1 : -1, n.y >= 0 ? 1 : -1);
        if (!all(isfinite(n)) || dot(centerNormal, normalize(n)) < 0.9)
            return true;
    }
    return false;
}
#endif
