#ifndef RVX_DIFFUSE_GI_COMPOSITE_HLSLI
#define RVX_DIFFUSE_GI_COMPOSITE_HLSLI

#include "DiffuseGITransport.hlsli"

// The raster producer must export its exact pre-exposed indirect diffuse
// contribution separately. Never subtract specular/emission or multiply traced
// visibility by screen-space AO again. Reflectance is the producer's resolved
// diffuse energy response (including material layer attenuation), without AO.
bool RVX_TryReplaceIndirectDiffuse(float3 scenePreExposed,
    float3 baselineDiffusePreExposed, float3 diffuseReflectance,
    float3 tracedIrradiance, float preExposure, out float3 result)
{
    result = 0.0;
    if (!RVX_IsDiffuseGIRadiance(scenePreExposed) ||
        !RVX_IsDiffuseGIRadiance(baselineDiffusePreExposed) ||
        !RVX_IsDiffuseGIReflectance(diffuseReflectance) ||
        !RVX_IsDiffuseGIRadiance(tracedIrradiance) ||
        !isfinite(preExposure) || preExposure <= 0.0 ||
        any(baselineDiffusePreExposed > scenePreExposed))
        return false;
    const float3 composed = scenePreExposed - baselineDiffusePreExposed +
        tracedIrradiance * (diffuseReflectance / RVX_DIFFUSE_GI_PI) * preExposure;
    if (!RVX_IsDiffuseGIRadiance(composed)) return false;
    result = composed;
    return true;
}

bool RVX_TryReplaceMaterializedIndirect(float3 scene, float3 diffuseBaseline,
    float3 selectedSpecularBaseline, float3 indirect, out float3 result)
{
    result=0;
    if (!RVX_IsDiffuseGIRadiance(scene) || !RVX_IsDiffuseGIRadiance(diffuseBaseline) ||
        !RVX_IsDiffuseGIRadiance(selectedSpecularBaseline) || !RVX_IsDiffuseGIRadiance(indirect))
        return false;
    float3 baseline=diffuseBaseline+selectedSpecularBaseline;
    // Three independently rounded fp16 exports can differ by their summed
    // half-ULPs. Permit only this storage error, not excess baseline energy.
    float3 rounding=0.00048828125*(scene+baseline)+0.000000059604645;
    if (any(baseline>scene+rounding)) return false;
    result=max(scene-baseline,0.0)+indirect;
    return RVX_IsDiffuseGIRadiance(result);
}

#endif
