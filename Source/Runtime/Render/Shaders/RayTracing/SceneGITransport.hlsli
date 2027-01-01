#ifndef RVX_SCENE_GI_TRANSPORT_HLSLI
#define RVX_SCENE_GI_TRANSPORT_HLSLI

#include "RayTracingSceneMetadata.hlsli"

// SceneGI keeps one continuation and at most one next-event connection
// per direction. Sample the surface and transmitted lobes using the
// *same* probability for outgoing diffuse and direct light on the surface.
// Emission is outside this choice and must be counted exactly once.
struct RVXSceneTransportChoice
{
    bool transmit;
    float weight;
};

RVXSceneTransportChoice RVXSceneChooseTransport(float3 diffuse, float3 transmission,
                                                bool allowMixture, bool lightCandidate, uint random24)
{
    RVXSceneTransportChoice choice;
    choice.transmit = any(transmission > 0.0);
    choice.weight = 1.0;
    // A shadow ray measures the full thin-sheet visibility. A paired
    // dielectric exit must never draw an independent second lobe.
    if (!allowMixture || !choice.transmit || (!lightCandidate && !any(diffuse > 0.0)))
        return choice;

    // Derive both PDFs from an exact integer partition of the 24-bit
    // source. Even a fully transmitting surface can have a specular light
    // response. Reserve at least 1/16 for that branch when it is present.
    const uint scale = 1u << 24u;
    const float peak = max(transmission.x, max(transmission.y, transmission.z));
    const uint threshold = clamp((uint)ceil(peak * float(scale)), 1u, 15u << 20u);
    choice.transmit = random24 < threshold;
    choice.weight = float(scale) / float(choice.transmit ? threshold : scale - threshold);
    return choice;
}

// Keep a nonempty visibility interval for very close finite lights.
// After the normal offset, both ray endpoint margins together discard at
// most half of the actual segment. A directional light keeps its far plane.
float2 RVXSceneLocalShadowInterval(float distanceToLight, float minimumDistance)
{
    const float margin = min(minimumDistance, 0.25 * distanceToLight);
    return float2(margin, distanceToLight - margin);
}

bool RVXSceneRequiresShadow(uint materialFlags, bool castsShadow)
{
    return castsShadow && (materialFlags & RT_MATERIAL_DISABLE_SHADOW_RECEPTION) == 0u;
}

bool RVXSceneCanEvaluateLights(bool shadeMode, bool unlit, bool hasLights)
{
    return shadeMode && !unlit && hasLights;
}

#endif
