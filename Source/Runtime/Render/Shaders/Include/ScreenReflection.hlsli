#ifndef RVX_SCREEN_REFLECTION_HLSLI
#define RVX_SCREEN_REFLECTION_HLSLI

// Reflections on a liquid surface: what is on the screen, and the sky where nothing is.

struct RVXReflectionView
{
    float4x4 viewProjection;         // as uploaded for rasterization
    float4x4 inverseViewProjection;  // from semantic clip space, +y is up
    float4x4 inverseProjection;
    float2 inverseExtent;
    float2 rasterToColorUV;
    float uvScaleY;  // -0.5, or 0.5 where clip space points down
    bool reverseZ;
};

float RVXReflectionLinearDepth(RVXReflectionView view, float deviceDepth)
{
    const float4 position = mul(view.inverseProjection, float4(0.0f, 0.0f, deviceDepth, 1.0f));
    return abs(position.z) / max(abs(position.w), 1.0e-6f);
}

bool RVXReflectionProject(RVXReflectionView view, float3 position, out float2 uv, out float deviceDepth)
{
    const float4 clip = mul(view.viewProjection, float4(position, 1.0f));
    const float3 ndc = clip.xyz / max(clip.w, 1.0e-5f);
    uv = ndc.xy * float2(0.5f, view.uvScaleY) + 0.5f;
    deviceDepth = ndc.z;
    const float2 border = view.inverseExtent * 0.5f;
    return clip.w > 0.0f && ndc.z > 0.0f && ndc.z < 1.0f && all(uv > border) && all(uv < 1.0f - border);
}

// Walks along the ray until it goes behind something. Returns how much the hit can be trusted.
float RVXTraceReflection(RVXReflectionView view, Texture2D depthTexture, float3 origin, float3 direction,
                         float3 surfaceNormal, float maxDistance, out float3 hit)
{
    hit = 0.0f;
    const int StepCount = 32;
    const float3 start = origin + surfaceNormal * 0.02f;
    float front = 0.0f;
    bool wasInFront = false;
    [loop]
    for (int i = 1; i <= StepCount; ++i)
    {
        // Short steps near the surface, where small gaps are visible.
        const float fraction = float(i) / float(StepCount);
        const float distance = maxDistance * fraction * fraction;
        float2 uv;
        float rayDepth;
        if (!RVXReflectionProject(view, start + distance * direction, uv, rayDepth))
        {
            return 0.0f;
        }
        const float sceneDepth = depthTexture.Load(int3(uv / view.inverseExtent, 0)).r;
        const bool isSky = view.reverseZ ? sceneDepth <= 1.0e-6f : sceneDepth >= 1.0f - 1.0e-6f;
        if (isSky ||
            RVXReflectionLinearDepth(view, rayDepth) < RVXReflectionLinearDepth(view, sceneDepth))
        {
            front = distance;
            wasInFront = true;
            continue;
        }
        // The ray started behind something that covers the surface.
        if (!wasInFront)
        {
            return 0.0f;
        }

        float back = distance;
        [unroll]
        for (int refine = 0; refine < 5; ++refine)
        {
            const float middle = (front + back) * 0.5f;
            float2 middleUV;
            float middleDepth;
            RVXReflectionProject(view, start + middle * direction, middleUV, middleDepth);
            const float behind = depthTexture.Load(int3(middleUV / view.inverseExtent, 0)).r;
            if (RVXReflectionLinearDepth(view, middleDepth) >= RVXReflectionLinearDepth(view, behind))
            {
                back = middle;
                uv = middleUV;
                rayDepth = middleDepth;
            }
            else
            {
                front = middle;
            }
        }

        // The ray may also have passed far behind a thin object, or hit the ground below the surface.
        const float hitDepth = depthTexture.Load(int3(uv / view.inverseExtent, 0)).r;
        const float gap = RVXReflectionLinearDepth(view, rayDepth) - RVXReflectionLinearDepth(view, hitDepth);
        const float tolerance = 0.1f + back * 0.03f;
        const float4 position = mul(view.inverseViewProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, hitDepth, 1.0f));
        const float height = dot(position.xyz / position.w - origin, float3(0.0f, 1.0f, 0.0f));
        const float edge = min(min(uv.x, uv.y), min(1.0f - uv.x, 1.0f - uv.y));
        hit = float3(uv, back);
        return saturate(1.0f - gap / tolerance) * smoothstep(0.0f, 0.08f, edge) * smoothstep(0.0f, 0.06f, height) *
               (1.0f - smoothstep(0.8f, 1.0f, back / maxDistance));
    }
    return 0.0f;
}

#endif // RVX_SCREEN_REFLECTION_HLSLI
