#ifndef RVX_SCREEN_REFRACTION_HLSLI
#define RVX_SCREEN_REFRACTION_HLSLI

// What lies behind a liquid surface is looked up at a bent position on the screen. That position may
// belong to something in front of the surface, such as the top of a stone that sticks out of the water.
// Returns the position that is bent as far as possible without that. The result has no jumps, while
// giving up on the bend would print the outline of the stone onto the water behind it.
float2 RVXLimitRefraction(Texture2D depthTexture, float4x4 inverseProjection, float2 inverseExtent, float2 uv,
                          float2 bentUV, float surfaceDepth)
{
    const float2 border = inverseExtent * 0.5f;
    bentUV = clamp(bentUV, border, 1.0f - border);
    float visible = 0.0f;
    float hidden = 2.0f;  // the first try is the whole bend
    [unroll]
    for (int i = 0; i < 6; ++i)
    {
        const float middle = (visible + hidden) * 0.5f;
        const float deviceDepth = depthTexture.Load(int3(lerp(uv, bentUV, middle) / inverseExtent, 0)).r;
        const float4 position = mul(inverseProjection, float4(0.0f, 0.0f, deviceDepth, 1.0f));
        if (abs(position.z) / max(abs(position.w), 1.0e-6f) > surfaceDepth)
        {
            visible = middle;
            if (i == 0)
            {
                break;
            }
        }
        else
        {
            hidden = middle;
        }
    }
    return lerp(uv, bentUV, visible);
}

#endif // RVX_SCREEN_REFRACTION_HLSLI
