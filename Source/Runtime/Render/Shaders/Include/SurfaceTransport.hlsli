#ifndef RVX_SURFACE_TRANSPORT_HLSLI
#define RVX_SURFACE_TRANSPORT_HLSLI

#ifndef BRDF_HLSLI
#include "BRDF.hlsli"
#endif

// Unit directions point away from the surface. All colors and coefficients
// are linear. The caller supplies radiance, visibility and exposure once.
static const uint RVX_MATERIAL_TRANSPORT_ANISOTROPY = 1u;
static const uint RVX_MATERIAL_TRANSPORT_SHEEN = 2u;
static const uint RVX_MATERIAL_TRANSPORT_LEAF = 4u;
static const uint RVX_MATERIAL_TRANSPORT_SOLID = 8u;
static const uint RVX_MATERIAL_TRANSPORT_SUBSURFACE = 16u;
static const uint RVX_MATERIAL_TRANSPORT_FIBER = 32u;

struct RVXTransportParameters
{
    uint4 header;       // version 1, flags, 0, 0
    float4 grain;       // strength, radians, longitudinal/azimuthal roughness
    float4 sheen;       // reflectance RGB, roughness
    float4 leaf;        // diffuse transmission RGB, coverage
    float4 subsurface;  // mean free paths in metres, coverage
    float4 fiber;       // absorption coefficients in inverse metres, 0
};

struct RVXTransportSurface
{
    float3 normal;
    float3 coatNormal;
    float3 tangent;
    float tangentSign;
    float3 baseColor;
    float metallic;
    float roughness;
    float ior;
    float specular;
    float3 specularColor;
    float coat;
    float coatRoughness;
    float transmission;
    float thickness;
    float3 attenuationColor;
    float attenuationDistance;
    RVXTransportParameters parameters;
};

struct RVXDirectTransport
{
    float3 diffuse;
    float3 specular;
    float3 clearcoat;
    float3 sheen;
    float3 through;
};

float3 RVXDirectSum(RVXDirectTransport lobes)
{
    return lobes.diffuse + lobes.specular + lobes.clearcoat + lobes.sheen + lobes.through;
}

float3 RVXVolumeTransmittance(float3 attenuationColor, float attenuationDistance, float pathLengthMeters)
{
    // Zero distance is the asset convention for no absorption. A zero
    // channel at positive depth is completely absorbing, including at a
    // fraction of the reference distance. Do not evaluate log(0) or 0^0.
    // Classify the source bits before either identity case. Non-finite
    // values must not turn malformed segments into unobstructed rays.
    if (any((asuint(attenuationColor) & 0x7fffffffu) >= 0x7f800000u) ||
        (asuint(attenuationDistance) & 0x7fffffffu) >= 0x7f800000u ||
        (asuint(pathLengthMeters) & 0x7fffffffu) >= 0x7f800000u ||
        attenuationDistance < 0.0 || pathLengthMeters < 0.0)
        return float3(0.0, 0.0, 0.0);
    if (attenuationDistance == 0.0 || pathLengthMeters == 0.0)
        return float3(1.0, 1.0, 1.0);
    float3 c = saturate(attenuationColor);
    float ratio = min(pathLengthMeters / max(attenuationDistance, 1.0e-30), 1.0e30);
    float3 value = exp2(log2(max(c, 1.0e-30)) * ratio);
    return float3(c.x > 0.0 ? value.x : 0.0,
                  c.y > 0.0 ? value.y : 0.0,
                  c.z > 0.0 ? value.z : 0.0);
}

float3 RVXTransportUnit(float3 v)
{
    float len2 = dot(v, v);
    if (!isfinite(len2) || len2 <= 1.0e-12)
        return float3(0.0, 0.0, 0.0);
    return v * rsqrt(max(len2, 1.0e-12));
}

// A direction retains its meaning after inverse-transpose scaling. Opposing
// authored normals can leave a very small but finite interpolation; squaring
// before scaling would classify it differently at different object scales.
// The zero vector and all nonfinite inputs remain invalid.
float3 RVXNormalizeShadingNormal(float3 n)
{
    if (any((asuint(n) & 0x7fffffffu) >= 0x7f800000u))
        return 0.0;
    const float3 magnitude = abs(n);
    const float scale = max(magnitude.x, max(magnitude.y, magnitude.z));
    if (!(scale > 0.0))
        return 0.0;
    const float3 unitScale = n / scale;
    return unitScale * rsqrt(dot(unitScale, unitScale));
}

// Vertices carry handedness +/-1. Adjacent vertices with opposite
// signs can legitimately interpolate to zero. Match the raster convention
// at the tie, after applying the transform and front-face signs.
float RVXInterpolatedHandedness(float signedWeight)
{
    return signedWeight < 0.0 ? -1.0 : 1.0;
}

bool RVXTransportInputsValid(RVXTransportSurface s)
{
    uint4 h = s.parameters.header;
    if ((h.y & (RVX_MATERIAL_TRANSPORT_FIBER | RVX_MATERIAL_TRANSPORT_ANISOTROPY)) != 0u)
    {
        float3 projected = cross(RVXTransportUnit(s.normal), s.tangent);
        float lengthSquared = dot(projected, projected);
        if (!isfinite(lengthSquared) || lengthSquared <= 1.0e-12 ||
            !isfinite(s.tangentSign) || abs(s.tangentSign) < EPSILON)
            return false;
    }
    return h.x == 1u && (h.y & ~63u) == 0u && h.z == 0u && h.w == 0u &&
        all(isfinite(float4(s.baseColor, s.metallic))) &&
        all(isfinite(float4(s.specularColor, s.specular))) &&
        all(isfinite(float4(s.roughness, s.ior, s.coat, s.coatRoughness))) &&
        isfinite(s.transmission) && isfinite(s.thickness) &&
        all(isfinite(s.parameters.grain)) && all(isfinite(s.parameters.sheen)) &&
        all(isfinite(s.parameters.leaf)) && all(isfinite(s.parameters.subsurface)) &&
        all(isfinite(s.parameters.fiber));
}

float RVXTransportPeak(float3 v)
{
    return max(v.x, max(v.y, v.z));
}

float3 RVXTransportFresnel(RVXTransportSurface s, float cosine)
{
    float3 f0 = ComputeF0WithSpecular(saturate(s.baseColor), saturate(s.metallic),
                                      max(s.ior, 1.0), s.specular, s.specularColor);
    return saturate(F_SchlickWithF90(cosine, f0, ComputeSpecularF90(s.metallic, s.specular)));
}

float RVXTransportCoatFresnel(float factor, float cosine)
{
    return saturate(factor) * (0.04 + 0.96 * RVX_SchlickWeight(abs(cosine)));
}

// Perceptual roughness maps to the GGX slope scale on each axis.
// Use the slope form of Trowbridge-Reitz: at H=N the denominator stays
// well conditioned even on polished surfaces. G includes 1/(4 NoV NoL).
float RVXTransportIsotropicGGX(float3 N, float3 H, float nv, float nl, float roughness)
{
    float a = PerceptualRoughnessToAlpha(clamp(roughness, 0.04, 1.0));
    float3 slope = cross(N, H);
    float nh = saturate(dot(N, H));
    float q = dot(slope, slope) + a * a * nh * nh;
    float d = a * a / max(PI * q * q, 1.0e-15);
    return d * G_SmithGGXCorrelated(nv, nl, a) * nl;
}

float RVXTransportBaseGGX(RVXTransportSurface s, float3 N, float3 H,
                          float3 V, float3 L, float nv, float nl)
{
    uint flags = s.parameters.header.y;
    bool fiberMode = (flags & RVX_MATERIAL_TRANSPORT_FIBER) != 0u;
    float strength = (flags & RVX_MATERIAL_TRANSPORT_ANISOTROPY) != 0u
        ? saturate(s.parameters.grain.x) : 0.0;
    if (!fiberMode && strength == 0.0)
        return RVXTransportIsotropicGGX(N, H, nv, nl, s.roughness);

    // Double cross projects the authored tangent without cancelling a
    // nearly parallel normal component in the final normalization.
    float3 T = RVXTransportUnit(cross(cross(N, s.tangent), N));
    if (dot(T, T) < 0.5 || !isfinite(s.tangentSign) || abs(s.tangentSign) < EPSILON)
    {
        // The public entry points reject a missing authored frame as a whole.
        return 0.0;
    }
    float handedness = s.tangentSign < 0.0 ? -1.0 : 1.0;
    float sine, cosine;
    sincos(s.parameters.grain.y, sine, cosine);
    T = cosine * T + sine * handedness * cross(N, T);
    float3 B = handedness * cross(N, T);
    float a = PerceptualRoughnessToAlpha(clamp(s.roughness, 0.04, 1.0));
    float2 widths = float2(lerp(a, 1.0, strength * strength), a);
    if (fiberMode)
    {
        // A single elongated surface lobe replaces the base specular lobe.
        // The authored strand is the longitudinal axis. No extra scattering.
        float2 r = clamp(s.parameters.grain.zw, 0.04, 1.0);
        widths = r * r;
    }
    float2 h = float2(dot(H, T), dot(H, B)) / widths;
    float nh = saturate(dot(N, H));
    float q = dot(h, h) + nh * nh;
    float d = 1.0 / max(PI * widths.x * widths.y * q * q, 1.0e-15);
    float2 v = widths * float2(dot(V, T), dot(V, B));
    float2 l = widths * float2(dot(L, T), dot(L, B));
    float smith = nl * sqrt(nv * nv + dot(v, v)) + nv * sqrt(nl * nl + dot(l, l));
    return d * (0.5 / max(smith, EPSILON)) * nl;
}

// A bounded velvet approximation. The two angular factors multiply in
// reflection, while the larger factor reserves the underlying layer's share.
float RVXTransportVelvet(float cosine, float roughness)
{
    float r = saturate(roughness);
    float grazing = 1.0 - saturate(cosine);
    return lerp(0.25 * r, 1.0, lerp(RVX_SchlickWeight(cosine), grazing, r));
}

float3 RVXTransportFiberAttenuation(RVXTransportParameters p)
{
    // Fixed representative 80 micrometre optical path for the strand fixture.
    // StandardLit has no measured volume thickness. This is single scattering.
    return (p.header.y & RVX_MATERIAL_TRANSPORT_FIBER) != 0u
        ? exp(-max(p.fiber.rgb, 0.0) * 0.00008) : float3(1.0, 1.0, 1.0);
}

// A local two-flux slab split, not spatial diffusion. Use the mean of the
// entry/exit slant distances and a 1 mm reference slab when thickness is absent.
// Front scatter and reverse transmission draw from the same diffuse budget.
float3 RVXTransportSlab(RVXTransportSurface s, float nv, float nl)
{
    float depth = s.thickness > 0.0 ? s.thickness : 0.001;
    float path = depth * (0.5 / max(nv, 0.01) + 0.5 / max(nl, 0.01));
    return exp(-path / max(s.parameters.subsurface.rgb, 1.0e-8));
}

float3 RVXTransportDiffuseShare(RVXTransportSurface s, float nv, float nl, bool reverseSide)
{
    RVXTransportParameters p = s.parameters;
    float leafWeight = (p.header.y & RVX_MATERIAL_TRANSPORT_LEAF) != 0u
        ? saturate(p.leaf.w) : 0.0;
    float3 base = saturate(s.baseColor) * (1.0 - leafWeight);
    float3 slab = float3(0.0, 0.0, 0.0);
    if ((p.header.y & RVX_MATERIAL_TRANSPORT_SUBSURFACE) != 0u)
        slab = saturate(p.subsurface.w) * RVXTransportSlab(s, nv, nl);
    return reverseSide ? leafWeight * saturate(p.leaf.rgb) + base * slab
                       : base * (1.0 - slab);
}

float3 RVXTransportSheenColor(RVXTransportParameters p)
{
    return (p.header.y & RVX_MATERIAL_TRANSPORT_SHEEN) != 0u
        ? saturate(p.sheen.rgb) : float3(0.0, 0.0, 0.0);
}

RVXDirectTransport RVXEvaluateTransport(RVXTransportSurface surface, float3 V, float3 L)
{
    RVXDirectTransport result = (RVXDirectTransport)0;
    if (!RVXTransportInputsValid(surface))
        return result;
    V = RVXTransportUnit(V);
    L = RVXTransportUnit(L);
    float3 N = RVXTransportUnit(surface.normal);
    float3 C = RVXTransportUnit(surface.coatNormal);
    if (dot(V, V) < 0.5 || dot(L, L) < 0.5 || dot(N, N) < 0.5)
        return result;
    if (dot(C, C) < 0.5)
        C = N;
    float nv = saturate(dot(N, V));
    float signedL = dot(N, L);
    float nl = saturate(abs(signedL));
    float cv = dot(C, V);
    float cl = dot(C, L);
    float3 H = RVXTransportUnit(V + L);
    bool validHalf = dot(H, H) > 0.5;
    float vh = saturate(dot(V, H));
    if (cv > 0.0 && cl > 0.0 && validHalf)
    {
        float coat = RVXTransportCoatFresnel(surface.coat, vh);
        result.clearcoat = coat * RVXTransportIsotropicGGX(
            C, H, saturate(cv), saturate(cl), surface.coatRoughness);
    }
    if (nv <= 0.0 || nl <= 0.0)
        return result;

    float cover = (1.0 - RVXTransportCoatFresnel(surface.coat, cv)) *
                  (1.0 - RVXTransportCoatFresnel(surface.coat, cl));
    float3 cloth = RVXTransportSheenColor(surface.parameters);
    float sv = RVXTransportVelvet(nv, surface.parameters.sheen.w);
    float sl = RVXTransportVelvet(nl, surface.parameters.sheen.w);
    float3 under = cover * (1.0 - cloth * max(sv, sl)) *
                   RVXTransportFiberAttenuation(surface.parameters);
    // Reserve the stronger endpoint Fresnel at grazing angles. In particular
    // V=-L has no half vector but can still transmit through a leaf or slab.
    float3 fresnel = RVXTransportFresnel(surface, min(nv, nl));
    if (signedL > 0.0 && validHalf)
    {
        float3 reflected = RVXTransportFresnel(surface, vh);
        fresnel = max(fresnel, reflected);
        result.specular = under * reflected *
            RVXTransportBaseGGX(surface, N, H, V, L, nv, nl);
        result.sheen = cover * cloth * (sv * sl * INV_PI * nl);
    }
    float diffuseWeight = (1.0 - RVXTransportPeak(fresnel)) *
        (1.0 - saturate(surface.metallic)) * (1.0 - saturate(surface.transmission));
    float3 diffuse = under * diffuseWeight * (nl * INV_PI) *
        RVXTransportDiffuseShare(surface, nv, nl, signedL < 0.0);
    if (signedL > 0.0)
        result.diffuse = diffuse;
    else
        result.through = diffuse;
    return result;
}

// A cosine-integrated receiver only knows the outgoing angle. Evaluate the
// coat and cloth on that side once. No AO, irradiance, PI or exposure here.
float3 RVXTransportReceiver(RVXTransportSurface s, float3 V, bool transmitted, float pathLengthMeters)
{
    if (!RVXTransportInputsValid(s))
        return float3(0.0, 0.0, 0.0);
    float3 N = RVXTransportUnit(s.normal);
    float3 C = RVXTransportUnit(s.coatNormal);
    if (dot(C, C) < 0.5)
        C = N;
    V = RVXTransportUnit(V);
    float nv = saturate(dot(N, V));
    if (nv <= 0.0)
        return float3(0.0, 0.0, 0.0);
    float3 fresnel = RVXTransportFresnel(s, nv);
    float3 under = (1.0 - RVXTransportCoatFresnel(s.coat, dot(C, V))) *
        (1.0 - RVXTransportSheenColor(s.parameters) * RVXTransportVelvet(nv, s.parameters.sheen.w)) *
        RVXTransportFiberAttenuation(s.parameters) * (1.0 - saturate(s.metallic));
    if (transmitted)
    {
        // A solid needs a measured exit segment. This function only weights a
        // path, it does not bend rays, find exits or handle internal reflection.
        if (!isfinite(pathLengthMeters) || pathLengthMeters < 0.0 ||
            ((s.parameters.header.y & RVX_MATERIAL_TRANSPORT_SOLID) != 0u && pathLengthMeters == 0.0))
            return float3(0.0, 0.0, 0.0);
        return under * (1.0 - fresnel) * saturate(s.transmission) *
            RVXVolumeTransmittance(s.attenuationColor, s.attenuationDistance, pathLengthMeters);
    }
    return under * (1.0 - RVXTransportPeak(fresnel)) * (1.0 - saturate(s.transmission)) *
        RVXTransportDiffuseShare(s, nv, nv, false);
}

float3 RVXTransportDiffuseResponse(RVXTransportSurface surface, float3 V)
{
    return RVXTransportReceiver(surface, V, false, 0.0);
}

float3 RVXTransportTransmission(RVXTransportSurface surface, float3 V, float pathLengthMeters)
{
    return RVXTransportReceiver(surface, V, true, pathLengthMeters);
}

#endif
