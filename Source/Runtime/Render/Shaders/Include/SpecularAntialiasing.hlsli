#ifndef RVX_SPECULAR_ANTIALIASING_HLSLI
#define RVX_SPECULAR_ANTIALIASING_HLSLI

static const float RVX_SPECULAR_AA_MAX_VARIANCE = 0.0625f;

float EstimateNormalVariance(float3 normalDx, float3 normalDy)
{
    // Use an isotropic screen-space normal variance. The cap bounds the
    // response at silhouettes, UV seams, and unrelated quad lanes.
    return min(0.5f * (dot(normalDx, normalDx) + dot(normalDy, normalDy)),
               RVX_SPECULAR_AA_MAX_VARIANCE);
}

float FilterSpecularRoughness(float perceptualRoughness, float normalVariance)
{
    const float roughness = saturate(perceptualRoughness);
    const float alpha = roughness * roughness;
    // Filter in squared GGX alpha, then return to perceptual roughness.
    return sqrt(sqrt(saturate(alpha * alpha + normalVariance)));
}

float PackDeferredShadowReceiver(float shadowReceiverBit, float coatVariance)
{
    // The half-float alpha lane already stores the shadow receiver bit.
    // Variance never crosses its 0.5 threshold, and legacy values stay 0/1.
    return shadowReceiverBit + clamp(coatVariance, 0.0f, RVX_SPECULAR_AA_MAX_VARIANCE);
}

float DecodeDeferredCoatVariance(float receiverAndVariance)
{
    return clamp(receiverAndVariance - (receiverAndVariance > 0.5f ? 1.0f : 0.0f),
                 0.0f, RVX_SPECULAR_AA_MAX_VARIANCE);
}

#endif
