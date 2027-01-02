#ifndef RVX_WIND_HLSLI
#define RVX_WIND_HLSLI

// A mesh marks its parts in x of the second UV set. RenderResourceRegistry finds
// the marks when the mesh is uploaded, and only marked parts get that set bound.
// The names of the marks and what y means for them:
//   -32768  foliage, y is how far the vertex bends in the wind, from 0 to 1
//   -16384  ground, y is the height above the water
static const float RVX_FOLIAGE_MARK = -32768.0f;
static const float RVX_GROUND_MARK = -16384.0f;

// In the pixel shader the marks have been interpolated.
bool RVXHasFoliageSurface(float2 marks)
{
    return abs(marks.x - RVX_FOLIAGE_MARK) < .125f;
}

bool RVXHasGroundSurface(float2 marks)
{
    return abs(marks.x - RVX_GROUND_MARK) < .125f;
}

bool RVXBendsInWind(float2 marks)
{
    return marks.x == RVX_FOLIAGE_MARK;
}

// Mirrors EvaluateWind: displacement along x and z in meters, phase, and 1 if anything moves.
bool RVXWindActive(float4 wind)
{
    return wind.w > 0.0f;
}

// The phase comes from the place in the world, so that plants next to each other do not swing as one.
float3 RVXWindOffset(float3 worldPosition, float2 marks, float4 wind)
{
    if (!RVXWindActive(wind) || !RVXBendsInWind(marks))
        return 0.0f;

    const float weight = saturate(marks.y);
    const float phase = wind.z + dot(worldPosition.xz, float2(0.97f, 0.73f));
    // Plants lean with the wind and swing around that. The sum stays below 1.
    const float swing = (0.4f + 0.45f * sin(phase) + 0.15f * sin(phase * 3.0f + 1.7f)) * weight * weight;
    return float3(wind.x * swing, 0.0f, wind.y * swing);
}

#endif
