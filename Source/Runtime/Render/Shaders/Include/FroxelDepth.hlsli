#ifndef RVX_FROXEL_DEPTH_HLSLI
#define RVX_FROXEL_DEPTH_HLSLI

float RVXFroxelViewDepth(float deviceDepth, float4x4 inverseProjection)
{
    const float4 viewPosition = mul(inverseProjection, float4(0, 0, deviceDepth, 1));
    return abs(viewPosition.w) > 1.0e-8f ? abs(viewPosition.z / viewPosition.w) : 1.0e20f;
}

// A texel at slice i stores the integrated medium up to the far boundary
// of that slice. Place that boundary at the texel centre when interpolating.
float RVXFroxelLogSlice(float viewDepth, float2 nearFar, uint sliceCount)
{
    const float depth = clamp(viewDepth, nearFar.x, nearFar.y);
    return saturate(log(depth / nearFar.x) / log(nearFar.y / nearFar.x) -
                    0.5f / float(max(sliceCount, 1u)));
}

#endif
