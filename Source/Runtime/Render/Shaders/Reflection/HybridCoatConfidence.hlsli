#ifndef RVX_HYBRID_COAT_CONFIDENCE_HLSLI
#define RVX_HYBRID_COAT_CONFIDENCE_HLSLI

#include "HybridCoatRoute.hlsli"

// A single screen ray is an increasingly poor estimate of the whole lobe
// near a moving edge. Shape the reconstructed confidence before BOTH the
// radiance blend and the residual route are evaluated. This is a heuristic
// for a paired GGX fallback, never an intensity multiplier or an exposure.
float RVX_CoatScreenConfidence(float confidence, float lobe, float tag,
                               bool hasLocalProbe, bool qualification)
{
    if (qualification || hasLocalProbe || !RVX_IsSelectedCoat(lobe, tag))
        return confidence;
    return confidence * confidence;
}

#endif
