#ifndef RVX_LANDSCAPE_MATERIAL_HLSLI
#define RVX_LANDSCAPE_MATERIAL_HLSLI

// The four scan groups use identical tiled gutters in all PBR maps. Each
// tile contains 1920 unique texels and a 64 texel wrap gutter on each side.
// Evaluate gradients before wrapping to avoid seams and false mip selection.
struct RVXGroundLayer
{
    float3 color;
    float3 perturbation;
    float3 aoRoughnessHeight;
};

RVXGroundLayer RVXSampleGroundLayer(
    float2 worldUV, float2 dx, float2 dy, float2 tile,
    float3 tangent, float3 bitangent, uint normalEncoding)
{
    const float2 uv = 0.5 * tile + 0.015625 + frac(worldUV) * 0.46875;
    const float footprint = max(length(dx), length(dy));
    // The safe filter footprint fits the gutter at the coarsest allowed
    // mip. Distant detail converges to the tile instead of its neighbour.
    dx *= 0.46875 * min(1.0, 0.015 / max(length(dx), 1.0e-7));
    dy *= 0.46875 * min(1.0, 0.015 / max(length(dy), 1.0e-7));
    RVXGroundLayer layer;
    layer.color = BaseColorTexture.SampleGrad(BaseColorSampler, uv, dx, dy).rgb;
    layer.aoRoughnessHeight = MetallicRoughnessTexture.SampleGrad(MetallicRoughnessSampler, uv, dx, dy).rgb;
    float3 detail = RVXDecodeTangentNormal(NormalTexture.SampleGrad(NormalSampler, uv, dx, dy).xyz,
                                            normalEncoding, 1.0);
    layer.perturbation = (tangent * detail.x + bitangent * detail.y) / max(.42, detail.z);
    [branch] if (footprint > .015)
    {
        // In a 4096 atlas level 11 contains one texel per layer. Blend to
        // each tile's own mean as the unwrapped footprint exceeds the gutter.
        const float2 center = .5 * tile + .25;
        const float blend = smoothstep(.015, .19, footprint);
        layer.color = lerp(layer.color, BaseColorTexture.SampleLevel(BaseColorSampler, center, 11).rgb, blend);
        layer.aoRoughnessHeight = lerp(layer.aoRoughnessHeight,
            MetallicRoughnessTexture.SampleLevel(MetallicRoughnessSampler, center, 11).rgb, blend);
        layer.perturbation *= 1.0 - blend;
    }
    return layer;
}

RVXGroundLayer RVXBlendGroundLayer(RVXGroundLayer a, RVXGroundLayer b, float blend)
{
    RVXGroundLayer value;
    value.color = lerp(a.color, b.color, blend);
    value.perturbation = lerp(a.perturbation, b.perturbation, blend);
    value.aoRoughnessHeight = lerp(a.aoRoughnessHeight, b.aoRoughnessHeight, blend);
    return value;
}

void RVXResolveLandscape(float3 p, float3 n, float elevation, uint normalEncoding,
    out float3 albedo, out float3 normal, out float roughness, out float occlusion)
{
    const float3 dx = ddx(p), dy = ddy(p);
    const float3 axisX = float3(1, 0, 0), axisY = float3(0, 1, 0), axisZ = float3(0, 0, 1);
    const float macro = .50 * sin(p.x * .41 + p.z * .63)
                      + .31 * cos(p.x * 1.36 - p.z * .85)
                      + .19 * sin(p.z * 2.79 + p.x * 2.47);
    // A gravel lens follows the local river surface, not a fixed global
    // sea level. Higher ground exposes decayed leaves and pine needles.
    const float moss = smoothstep(-.51, .33, macro);
    const float beach = 1.0 - smoothstep(.10, .49, elevation + .14 * macro);
    const float cliff = 1.0 - smoothstep(.47, .88, n.y + .10 * macro);
    RVXGroundLayer ground = RVXSampleGroundLayer(
        p.xz / 3.4, dx.xz / 3.4, dy.xz / 3.4, float2(0, 0), axisX, axisZ, normalEncoding);
    [branch] if (moss > .005 && beach < .999)
    {
        RVXGroundLayer litter = RVXSampleGroundLayer(
            p.zx / 2.35, dx.zx / 2.35, dy.zx / 2.35, float2(1, 0), axisZ, axisX, normalEncoding);
        // Moist moss collects in sheltered low spots between the leaves.
        float pocket = (1.0 - smoothstep(.23, .64, litter.aoRoughnessHeight.z)) *
                       (1.0 - smoothstep(1.2, 2.8, elevation));
        litter.color *= lerp(float3(.74, .81, .83), float3(.20, .57, .31), pocket);
        ground = RVXBlendGroundLayer(ground, litter, moss);
    }
    [branch] if (beach > .001)
    {
        RVXGroundLayer stones = RVXSampleGroundLayer(
            p.xz / 1.5, dx.xz / 1.5, dy.xz / 1.5, float2(0, 1), axisX, axisZ, normalEncoding);
        float contact = saturate(beach + (stones.aoRoughnessHeight.z - .5) * beach * (1 - beach) * 2);
        ground = RVXBlendGroundLayer(ground, stones, contact);
    }
    [branch] if (cliff > .001)
    {
        const float2 invScale = float2(.154, -.196);
        RVXGroundLayer wallX = RVXSampleGroundLayer(p.zy * invScale, dx.zy * invScale, dy.zy * invScale,
            float2(1, 1), axisZ, -axisY, normalEncoding);
        RVXGroundLayer wallZ = RVXSampleGroundLayer(p.xy * invScale, dx.xy * invScale, dy.xy * invScale,
            float2(1, 1), axisX, -axisY, normalEncoding);
        const float2 plane = n.xz * n.xz;
        RVXGroundLayer wall = RVXBlendGroundLayer(wallX, wallZ, plane.y / max(dot(plane, float2(1,1)), 1e-5));
        ground = RVXBlendGroundLayer(ground, wall, cliff);
    }
    // Wet mineral surfaces absorb more light. The water film preferentially
    // settles in depressions on level gravel and smooths the normal there.
    float wet = 1 - smoothstep(.05, .74, elevation + .09 * macro);
    float film = wet * smoothstep(.83, .995, n.y) * (1.0 - smoothstep(.22, .59, ground.aoRoughnessHeight.z));
    float3 slope = ground.perturbation - n * dot(n, ground.perturbation);
    normal = normalize(n + slope * (.66 - .36 * film));
    albedo = ground.color * (1.0 - .32 * wet) * (1.0 + .19 * macro);
    roughness = clamp(ground.aoRoughnessHeight.y * (1.0 - .31 * wet - .25 * film), .10, 1.0);
    occlusion = lerp(1.0, ground.aoRoughnessHeight.x, .76);
}

#endif
