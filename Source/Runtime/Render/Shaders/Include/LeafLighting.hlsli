#ifndef RVX_LEAF_LIGHTING_HLSLI
#define RVX_LEAF_LIGHTING_HLSLI

// An extra quarter in the half-float GBuffer receiver lane identifies thin
// leaves. The reserved coat variance is at most 1/16, and both ranges stay
// on their original side of the 0.5 shadow-receiver threshold.
static const float RVX_LEAF_RECEIVER_TAG = 0.25;

bool RVXDecodeLeafReceiver(float receiver)
{
    return frac(receiver) >= 0.1875;
}

float3 RVXLeafTransmittance(float3 albedo, float3 n, float3 v, float3 l, float3 sun, float visibility)
{
    // Only the reverse hemisphere transmits sunlight through the sheet.
    // Chlorophyll transmits more green than blue. Use incident light and
    // visibility directly so a fully shadowed or unlit leaf adds no energy.
    const float back = saturate(-dot(n, l));
    const float forward = saturate(dot(-v, l));
    const float wrap = 0.26 + 0.40 * pow(forward, 4.0);
    const float3 transmission = sqrt(saturate(albedo)) * float3(0.56, 0.82, 0.32);
    return sun * visibility * transmission * (back * wrap / 3.14159265);
}

#endif
