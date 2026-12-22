#ifndef RVX_NATURE_WIND_HLSLI
#define RVX_NATURE_WIND_HLSLI

// Mirrors ViewData and FrameBindingResources. A marker is meaningful only
// with a published channel. Bit 0 represents actual current-frame movement.
bool RVXWindActive(float4 wind)
{
    return ((uint)wind.w & 1u) != 0u;
}

bool RVXHasLandscapeSurface(float2 attributes, float4 wind)
{
    return ((uint)wind.w & 2u) != 0u && abs(attributes.x + 16384.0f) < .125f;
}

bool RVXHasFoliageSurface(float2 attributes, float4 wind)
{
    return ((uint)wind.w & 4u) != 0u && abs(attributes.x + 32768.0f) < .125f;
}

// Foliage stores a bend weight in the second component. Material texture
// sampling continues to use authored UV0.
bool RVXUsesVegetationWind(float2 windUV)
{
    return windUV.x == -32768.0f;
}

float3 RVXVegetationWindOffset(float3 localPosition, float2 windUV, float4 wind)
{
    if (!RVXWindActive(wind) || !RVXUsesVegetationWind(windUV))
        return 0.0f;

    const float weight = saturate(windUV.y);
    const float phase = wind.z + dot(localPosition.xz, float2(0.37f, 0.23f));
    const float swing = sin(phase) * weight * weight;
    return float3(wind.x * swing, 0.0f, wind.y * swing);
}

#endif
