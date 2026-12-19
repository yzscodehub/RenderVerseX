#ifndef RVX_LAYERED_INDIRECT_SPECULAR_HLSLI
#define RVX_LAYERED_INDIRECT_SPECULAR_HLSLI

// FXC's standard include handler resolves nested paths against the root
// shader. Raster entry points already include these contracts explicitly;
// avoid asking FXC to reopen them from this sibling directory. Standalone
// DXC consumers (including the native numerical fixture) remain self-contained.
#ifndef RVX_AMBIENT_OCCLUSION_HLSLI
#include "AmbientOcclusion.hlsli"
#endif
#ifndef BRDF_HLSLI
#include "BRDF.hlsli"
#endif

// Both lobes contribute to HDR, but the current SSR estimator traces only one.
// Never combine their responses: they may use different directions and mips.
struct RVXLayeredIndirectSpecular
{
    float3 baseResponse;
    float3 clearcoatResponse;
    float3 baseContribution;
    float3 clearcoatContribution;
    float3 total;
    float3 selectedBaseline;
    float3 selectedResponse;
    float3 selectedNormal;
    float selectedRoughness;
    uint selectedLobe; // 0 = none, 1 = base, 2 = clearcoat.
};

RVXLayeredIndirectSpecular RVX_EvaluateLayeredIndirectSpecular(
    float3 normal, float3 clearcoatNormal, float3 viewDir,
    float3 f0, float3 specularF90, float roughness,
    float clearcoatFactor, float clearcoatRoughness,
    float materialOcclusion, float screenAmbientOcclusion,
    bool textureIBL, float2 baseBrdf, float2 clearcoatBrdf,
    float3 baseRadiance, float3 clearcoatRadiance)
{
    RVXLayeredIndirectSpecular result = (RVXLayeredIndirectSpecular)0;
    // Reject malformed inputs before pow/normalization or lobe selection can
    // propagate a NaN into HDR, the guide, or a materialized replacement.
    if (!all(isfinite(normal)) || !all(isfinite(clearcoatNormal)) ||
        !all(isfinite(viewDir)) || !all(isfinite(f0)) ||
        !all(isfinite(specularF90)) || !isfinite(roughness) ||
        !isfinite(clearcoatFactor) || !isfinite(clearcoatRoughness) ||
        !isfinite(materialOcclusion) || !isfinite(screenAmbientOcclusion) ||
        !all(isfinite(baseBrdf)) || !all(isfinite(clearcoatBrdf)) ||
        !all(isfinite(baseRadiance)) || !all(isfinite(clearcoatRadiance)) ||
        !isfinite(dot(normal, normal)) ||
        !isfinite(dot(clearcoatNormal, clearcoatNormal)) ||
        !isfinite(dot(viewDir, viewDir)) ||
        dot(normal, normal) < EPSILON ||
        dot(clearcoatNormal, clearcoatNormal) < EPSILON ||
        dot(viewDir, viewDir) < EPSILON)
    {
        return result;
    }
    normal = normalize(normal);
    clearcoatNormal = normalize(clearcoatNormal);
    viewDir = normalize(viewDir);
    roughness = clamp(roughness, 0.04, 1.0);
    clearcoatRoughness = clamp(clearcoatRoughness, 0.04, 1.0);
    clearcoatFactor = saturate(clearcoatFactor);
    materialOcclusion = saturate(materialOcclusion);
    const float nDotV = max(dot(normal, viewDir), 0.001);
    const float coatNdotV = max(dot(clearcoatNormal, viewDir), 0.001);
    const float3 coatFresnel = EvaluateClearcoatFresnel(
        clearcoatNormal, viewDir, clearcoatFactor);
    const float3 baseTransmission = 1.0 - coatFresnel;
    const float3 baseResponse = textureIBL
        // The cooked LUT already integrates Schlick's angular factor.
        // Its coefficients multiply normal-incidence F0 and grazing F90.
        ? (f0 * baseBrdf.x + specularF90 * baseBrdf.y)
        : f0 * (1.0 - roughness);
    const float3 coatResponse = textureIBL
        ? clearcoatFactor * (0.04 * clearcoatBrdf.x + clearcoatBrdf.y)
        : coatFresnel * (1.0 - clearcoatRoughness);
    result.baseResponse = max(RVX_ApplyIndirectSpecularAmbientOcclusion(
        baseResponse * baseTransmission * materialOcclusion,
        screenAmbientOcclusion, roughness, nDotV), 0.0);
    result.clearcoatResponse = max(RVX_ApplyIndirectSpecularAmbientOcclusion(
        coatResponse * materialOcclusion,
        screenAmbientOcclusion, clearcoatRoughness, coatNdotV), 0.0);
    result.baseContribution = max(baseRadiance, 0.0) * result.baseResponse;
    result.clearcoatContribution = max(clearcoatRadiance, 0.0) *
        result.clearcoatResponse;
    result.total = result.baseContribution + result.clearcoatContribution;
    if (!all(isfinite(result.baseResponse)) ||
        !all(isfinite(result.clearcoatResponse)) || !all(isfinite(result.total)))
    {
        return (RVXLayeredIndirectSpecular)0;
    }

    // Choose by response energy, not by environment texel brightness: changing
    // the source to an SSR hit must not change which physical lobe was traced.
    // A tie always chooses the base layer for deterministic routing.
    const float3 luminanceWeights = float3(0.2126, 0.7152, 0.0722);
    const float baseEnergy = dot(result.baseResponse, luminanceWeights);
    const float coatEnergy = dot(result.clearcoatResponse, luminanceWeights);
    if (max(baseEnergy, coatEnergy) <= 1.0e-5)
    {
        return result;
    }
    const bool selectCoat = coatEnergy > baseEnergy;
    result.selectedBaseline = selectCoat
        ? result.clearcoatContribution : result.baseContribution;
    result.selectedResponse = selectCoat
        ? result.clearcoatResponse : result.baseResponse;
    result.selectedNormal = selectCoat ? clearcoatNormal : normal;
    result.selectedRoughness = selectCoat ? clearcoatRoughness : roughness;
    result.selectedLobe = selectCoat ? 2u : 1u;
    return result;
}

#endif // RVX_LAYERED_INDIRECT_SPECULAR_HLSLI
