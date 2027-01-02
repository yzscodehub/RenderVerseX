// Private GI experiment. This blend feeds composition only. Committed HDR
// history, history depth, the rejection mask and the ray set stay unchanged.
float3 RVXReconstructYoungGI(uint2 pixel, uint2 extent, float3 estimate,
                             float depth, float sampleCount, float exposure)
{
    if (sampleCount < 2.0 || sampleCount >= 48.0 || depth <= 0.0 ||
        !isfinite(depth) || !isfinite(exposure) || exposure <= 0.0)
        return estimate;

    const float3 luma = float3(0.2126, 0.7152, 0.0722);
    float3 sum = estimate;
    float total = 1.0;
    const float fade = 1.0 - smoothstep(20.0, 48.0, sampleCount);
#if RVX_RECOVER_RADIAL
    const int radius = 2;
    const int stride = 2;
#else
    const int radius = 1;
    const int stride = 1;
#endif
    for (int y = -radius; y <= radius; ++y)
    for (int x = -radius; x <= radius; ++x)
    {
        const int r2 = x*x + y*y;
        if (r2 == 0 || (!RVX_RECOVER_RADIAL && r2 > 1))
            continue;
        int2 p = int2(pixel) + int2(x, y) * stride;
        if (any(p < 0) || any(p >= int2(extent)))
            continue;

        const float4 h = HistoryColor.Load(int3(p, 0));
        const float previousZ = HistoryDepth.Load(int3(p, 0));
        const float d = CurrentDepth.Load(int3(p, 0));
        const float denominator = d * DepthProjection.z - DepthProjection.x;
        const float currentZ = abs(denominator) > 1.e-8
            ? abs((DepthProjection.y - d * DepthProjection.w) / denominator) : 0.0;
        const float react = ReactiveMask.Load(int3(p, 0));
        if (!all(isfinite(h)) || any(h.rgb < 0.0) || abs(h.a - (sampleCount - 1.0)) > 0.5 ||
            !isfinite(react) || react > 0.001 || !isfinite(currentZ) || !isfinite(previousZ) ||
            min(currentZ, previousZ) <= 0.0 || abs(previousZ - currentZ) > max(0.0005, currentZ * ResolveParams.x))
            continue;
        const float zError = abs(depth-currentZ) / max(0.002, depth * 0.01);
        if (zError > 1.0)
            continue;
        const float3 value = h.rgb * exposure;
        const float contrast = dot(abs(value - estimate), luma) /
                               max(0.001, dot(value + estimate, luma));
        const float weight = exp(-0.1*float(r2) - zError - 6.0*contrast*contrast);
        sum += weight*value;
        total += weight;
    }
    const float3 corrected = sum / total;
    return lerp(estimate, corrected, fade * saturate(1.0 - 1.0 / sampleCount));
}
