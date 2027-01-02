#ifndef RVX_SCENE_GI_SCREEN_HIT_HLSLI
#define RVX_SCENE_GI_SCREEN_HIT_HLSLI

// A screen sample represents a pixel centre. Reconstruct the projected
// contact on one connected patch. Never filter across a slot, shadow
// reception change, silhouette or a high-frequency shading discontinuity.
bool RVXScreenFootprint(RVXScreenHit proposal, out float4 base, out float3 normal,
                        out float2 roughMetal, out float4 emission)
{
    const int2 p = int2(proposal.pixel);
    const float4 base0 = GIScreenBase.Load(int3(p, 0));
    const float4 emission0 = GIScreenEmission.Load(int3(p, 0));
    const float2 rm0 = GINormal.Load(int3(p, 0)).zw;
    base = 0.0;
    normal = 0.0;
    roughMetal = 0.0;
    emission = 0.0;
    const float2 uv = abs(proposal.offset);
    const int2 quadrant = int2(proposal.offset.x >= 0.0 ? 1 : -1, proposal.offset.y >= 0.0 ? 1 : -1);
    [unroll] for (uint i = 0u; i < 4u; ++i)
    {
        const uint2 axis = uint2(i & 1u, i >> 1u);
        const float2 factors = lerp(1.0 - uv, uv, float2(axis));
        const float weight = factors.x * factors.y;
        if (weight <= 0.0) continue;
        const int2 q = p + int2(axis) * quadrant;
        const int3 address = int3(q, 0);
        float4 surface;
        if (!RVXScreenSurface(q, surface)) return false;
        if (GIScreenIdentity.Load(address) != proposal.slot || GIReceiverResponse.Load(address).a != 1.0 ||
            abs(dot(surface.xyz - proposal.position, proposal.geometric)) > min(0.003, 0.00015 * surface.w))
            return false;
        const float3 n = RVXScreenNormal(q);
        const float4 albedo = GIScreenBase.Load(address);
        const float4 light = GIScreenEmission.Load(address);
        const float2 rm = GINormal.Load(address).zw;
        if (!(dot(n, proposal.normal) >= 0.997) || any(abs(albedo - base0) > 0.065) ||
            any(abs(rm - rm0) > 0.05) || (light.a > 0.5) != (emission0.a > 0.5) ||
            any(abs(light.rgb - emission0.rgb) > 0.01 * max(1.0, emission0.rgb)))
            return false;
        base += albedo * weight;
        normal += n * weight;
        roughMetal += rm * weight;
        emission += light * weight;
    }
    normal = normalize(normal);
    return all(isfinite(base)) && all(isfinite(normal)) && all(isfinite(roughMetal)) &&
           all(isfinite(emission)) && all(emission.rgb >= 0.0) &&
           emission.a >= 0.0 && emission.a <= 1.5;
}

// The slot identifies material coefficients, never a geometric instance.
// Any ambiguous surface mapped to the same slot disables reuse on the host.
bool RVXLoadScreenHit(RVXScreenHit proposal, float3 direction, uint seed, out GIPayload hit)
{
    hit = (GIPayload)0;
    uint count, stride, extraCount, extraStride;
    GIMaterials.GetDimensions(count, stride);
    GISupplement.GetDimensions(extraCount, extraStride);
    const uint row = proposal.materialRow;
    if (row >= count || stride != 288u || count != extraCount || extraStride != 400u)
        return GIInvalid(GI_POINT_LIGHT_INVALID);
    const RayTracingInstanceMaterialMetadata m = GIMaterials[row];
    const SceneGIMaterialRecord extra = GISupplement[row];
    const uint4 key = GIScreenSlots[proposal.slot];
    if (m.MaterialId.y != proposal.slot || m.MaterialId.x != key.z ||
        extra.magic != 0x53474d31u || extra.sourceFlags != m.SourceTextureFlags || m.SourceMaterialValid != 1u)
        return GIInvalid(GI_POINT_LIGHT_INVALID);
    if ((m.Flags & (RT_MATERIAL_ALPHA_TEST | RT_MATERIAL_TRANSPARENT |
                    RT_MATERIAL_DOUBLE_SIDED | RT_MATERIAL_UNLIT)) != 0u ||
        m.ShadingModel != 0u || m.Workflow != 0u || extra.transport.header.y != 0u ||
        (m.SourceTextureFlags & ~31u) != 0u || any(m.ClearcoatAndTransmission.xw != 0.0))
        return false;

    float4 base, emission;
    float3 shading;
    float2 roughMetal;
    if (!RVXScreenFootprint(proposal, base, shading, roughMetal, emission) ||
        dot(shading, direction) >= -0.1) return false;
    RVXTransportSurface s = (RVXTransportSurface)0;
    s.parameters = extra.transport;
    s.normal = s.coatNormal = shading;
    // Exact untextured factors need no GBuffer quantization.
    s.baseColor = (m.SourceTextureFlags & 1u) != 0u ? saturate(base.rgb) : saturate(m.BaseColorFactor.rgb);
    s.metallic = saturate((m.SourceTextureFlags & 4u) != 0u ? roughMetal.y : m.MaterialFactors.x);
    s.roughness = clamp((m.SourceTextureFlags & 4u) != 0u ? roughMetal.x : m.MaterialFactors.y, 0.04, 1.0);
    s.ior = m.VolumeParameters.x;
    s.specular = saturate(m.SpecularColorAndFactor.w);
    s.specularColor = m.SpecularColorAndFactor.rgb;
    s.coatRoughness = clamp(m.ClearcoatAndTransmission.y, 0.04, 1.0);
    s.attenuationColor = m.AttenuationColor.rgb;
    s.attenuationDistance = m.VolumeParameters.z;
    if (!RVXTransportInputsValid(s)) return false;
    const float3 V = RVXTransportUnit(-direction);
    GIResolvedSurface surface = (GIResolvedSurface)0;
    surface.position = proposal.position;
    surface.normal = s.normal;
    surface.material = s;
    surface.materialFlags = (m.Flags & ~RT_MATERIAL_DISABLE_SHADOW_RECEPTION) |
        (emission.a > 0.5 ? 0u : RT_MATERIAL_DISABLE_SHADOW_RECEPTION);
    const float ao = (m.SourceTextureFlags & 8u) != 0u ? saturate(base.a) : 1.0;
    surface.diffuse = RVXTransportDiffuseResponse(s, V) * ao;
    surface.emission = (m.SourceTextureFlags & 16u) != 0u ? emission.rgb : m.EmissiveFactor.rgb * m.EmissiveFactor.a;
    if (!RVX_IsDiffuseGIRadiance(surface.emission) || !RVX_IsDiffuseGIReflectance(surface.diffuse))
        return false;

    hit.valid = 1u;
    hit.hit = GI_DIFFUSE;
    hit.normal = surface.normal;
    hit.position = surface.position;
    hit.emission = surface.emission;
    hit.transport = surface.diffuse;
    hit.sceneMode = RVX_SCENE_SHADE;
    hit.sceneSeed = seed;
    hit.instance = RT_INVALID_INDEX;
    // Use the incoming ray direction and the original light distribution.
    // The existing visibility loop still traces every shadow connection.
    // A rejected estimate must not poison a valid hardware fallback.
    GISelectSceneLights(surface, -direction, hit, false);
    return hit.valid != 0u;
}

static const uint SCREEN_FALLBACK = 1u;
static const uint SCREEN_REUSE = 2u;
static const uint SCREEN_MATCH = 3u;
static const uint SCREEN_MATERIAL = 4u;
static const uint SCREEN_POSITION = 5u;
static const uint SCREEN_NORMAL = 6u;
static const uint SCREEN_TRANSPORT = 7u;

// Mutually exclusive first failing condition. This verifies local surface
// correspondence before any subsequent bounce or exposure operation.
uint RVXCompareScreenHit(RVXScreenHit proposal, GIPayload screen, GIPayload actual)
{
    if (actual.hit != GI_DIFFUSE || actual.valid == 0u || actual.instance == RT_INVALID_INDEX)
        return SCREEN_MATERIAL;
    uint count, stride;
    GIMaterials.GetDimensions(count, stride);
    if (actual.instance >= count) return SCREEN_MATERIAL;
    const uint2 expected = GIMaterials[proposal.materialRow].MaterialId;
    if (any(GIMaterials[actual.instance].MaterialId != expected))
        return SCREEN_MATERIAL;
    if (!(length(screen.position - actual.position) <= min(0.01, max(0.002, proposal.t * 0.01))))
        return SCREEN_POSITION;
    if (!(dot(screen.normal, actual.normal) >= 0.98))
        return SCREEN_NORMAL;
    if (any(abs(screen.transport - actual.transport) > 0.05) ||
        any(abs(screen.emission - actual.emission) > 0.01 * max(1.0, actual.emission)) ||
        screen.lightIndex != actual.lightIndex ||
        any(abs(screen.direct - actual.direct) > 0.05 * max(1.0, actual.direct)) ||
        any(abs(screen.selected - actual.selected) > 0.05 * max(1.0, actual.selected)))
        return SCREEN_TRANSPORT;
    return SCREEN_MATCH;
}

GIPayload RVXScreenFirstSegment(float3 origin, float3 direction, uint seed,
                                inout GIPointLightSamples samples, out bool hardware)
{
    const bool verify = (GISceneLimits.y & GI_SCENE_SCREEN_VERIFY) != 0u;
    RVXScreenHit proposal;
    GIPayload candidate = (GIPayload)0;
    bool usable = RVXTraceScreenFirst(origin, direction, proposal);
    if (usable) usable = RVXLoadScreenHit(proposal, direction, seed, candidate);
    hardware = !usable || verify;
    if (!hardware)
    {
        samples.screenResult = SCREEN_REUSE;
        return candidate;
    }
    GIPayload actual = GITraceSceneSegment(origin, direction, GIEnvironmentAndBias.z,
                                          seed, RVX_SCENE_SHADE, RT_INVALID_INDEX);
    samples.screenResult = SCREEN_FALLBACK;
    if (usable)
        samples.screenResult = RVXCompareScreenHit(proposal, candidate, actual);
    return actual;
}

void RVXScreenCounts(uint result)
{
    const uint attempted = WaveActiveCountBits(result != 0u);
    const uint proposals = WaveActiveCountBits(result >= SCREEN_REUSE);
    const uint reuse = WaveActiveCountBits(result == SCREEN_REUSE);
    const uint hardware = WaveActiveCountBits(result != 0u && result != SCREEN_REUSE);
    const uint matched = WaveActiveCountBits(result == SCREEN_MATCH);
    const uint material = WaveActiveCountBits(result == SCREEN_MATERIAL);
    const uint position = WaveActiveCountBits(result == SCREEN_POSITION);
    const uint normal = WaveActiveCountBits(result == SCREEN_NORMAL);
    const uint transport = WaveActiveCountBits(result == SCREEN_TRANSPORT);
    if (WaveIsFirstLane())
    {
        GIDiagnostics.InterlockedAdd(132u, attempted);
        GIDiagnostics.InterlockedAdd(136u, proposals);
        GIDiagnostics.InterlockedAdd(140u, reuse);
        GIDiagnostics.InterlockedAdd(144u, hardware);
        GIDiagnostics.InterlockedAdd(148u, matched);
        GIDiagnostics.InterlockedAdd(152u, material);
        GIDiagnostics.InterlockedAdd(156u, position);
        GIDiagnostics.InterlockedAdd(160u, normal);
        GIDiagnostics.InterlockedAdd(164u, transport);
    }
}

#endif
