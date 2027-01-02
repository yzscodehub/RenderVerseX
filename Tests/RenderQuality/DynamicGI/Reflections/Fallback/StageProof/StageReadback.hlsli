// Private copy dispatch. No trace, filtering, normalization or exposure conversion.
uint2 StageHalf4(float4 value, inout bool valid)
{
    valid = valid && all(isfinite(value)) && all(abs(value) <= 65504.0);
    const uint4 halves = f32tof16(value);
    return halves.xz | (halves.yw << 16u);
}

void StageReadback(uint2 pixel)
{
    uint bytes;
    GIDiagnostics.GetDimensions(bytes);
    const bool capture = bytes == 256u + 640u * 360u * 64u;
    const uint2 extent = uint2(2560u, 1440u);
    // The host dispatches the exact extent. The examined and captured
    // totals prove coverage without changing the SPIR-V builtin inputs.
    if ((!capture && bytes != 256u) || any(GIExtentSamplesSeed.xy != extent) ||
        GIExtentSamplesSeed.z == 0u || GIExtentSamplesSeed.z > 16u)
    {
        if (all(pixel == 0u) && bytes >= 8u) GIDiagnostics.Store(4u, 1u);
        return;
    }

    const int3 texel = int3(pixel, 0);
    const float4 scene = GITextures[254].Load(texel);
    GIOutput[pixel] = scene;
    bool valid = all(isfinite(scene));
    if (all(pixel == 0u))
    {
        GIDiagnostics.Store(12u, GIExtentSamplesSeed.z);
        uint w, h;
        GITextures[254].GetDimensions(w,h);
        valid = valid && all(uint2(w,h) == extent);
        if (capture)
        {
            GIDepth.GetDimensions(w,h);
            valid = valid && all(uint2(w,h) == extent);
            GINormal.GetDimensions(w,h);
            valid = valid && all(uint2(w,h) == extent);
            GIReflectionGuide.GetDimensions(w,h);
            valid = valid && all(uint2(w,h) == extent);
            [unroll] for (uint slot = 250u; slot <= 255u; ++slot)
            {
                GITextures[slot].GetDimensions(w,h);
                valid = valid && all(uint2(w,h) == extent);
            }
        }
    }

    const bool samplePixel = capture && all((pixel & 3u) == 2u);
    [branch] if (samplePixel)
    {
        const uint offset = 256u + ((pixel.y >> 2u) * 640u + (pixel.x >> 2u)) * 64u;
        const float depth = GIDepth.Load(texel);
        valid = valid && isfinite(depth) && depth >= 0.0 && depth <= 1.0;
        const uint2 normal = StageHalf4(GINormal.Load(texel), valid);
        const uint guide = StageHalf4(float4(GIReflectionGuide.Load(texel).xy, 0, 0), valid).x;
        GIDiagnostics.Store4(offset, uint4(asuint(depth), normal, guide));
        GIDiagnostics.Store2(offset + 16u, StageHalf4(GITextures[250].Load(texel), valid));
        GIDiagnostics.Store2(offset + 24u, StageHalf4(GITextures[251].Load(texel), valid));
        GIDiagnostics.Store2(offset + 32u, StageHalf4(GITextures[252].Load(texel), valid));
        GIDiagnostics.Store2(offset + 40u, StageHalf4(GITextures[253].Load(texel), valid));
        GIDiagnostics.Store2(offset + 48u, StageHalf4(scene, valid));
        GIDiagnostics.Store2(offset + 56u, StageHalf4(GITextures[255].Load(texel), valid));
    }
    const uint3 counts = WaveActiveSum(uint3(1u, valid ? 0u : 1u, samplePixel ? 1u : 0u));
    if (WaveIsFirstLane())
    {
        GIDiagnostics.InterlockedAdd(0u, counts.x);
        if (counts.y) GIDiagnostics.InterlockedAdd(4u, counts.y);
        if (counts.z) GIDiagnostics.InterlockedAdd(8u, counts.z);
    }
}
