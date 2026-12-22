#ifndef RVX_NORMAL_MAP_ENCODING_HLSLI
#define RVX_NORMAL_MAP_ENCODING_HLSLI

// Matches MaterialNormalMapEncoding. Zero preserves full RGB normal maps.
static const uint RVX_NORMAL_MAP_RGB_UNORM = 0u;
static const uint RVX_NORMAL_MAP_XY_UNORM = 1u;
static const uint RVX_NORMAL_MAP_XY_SNORM = 2u;

float3 RVXDecodeTangentNormal(float3 texel, uint encoding, float normalScale)
{
    float3 normal = texel * 2.0f - 1.0f;
    if (encoding == RVX_NORMAL_MAP_XY_UNORM ||
        encoding == RVX_NORMAL_MAP_XY_SNORM)
    {
        if (normalScale == 0.0f)
            return float3(0.0f, 0.0f, 1.0f);
        if (encoding == RVX_NORMAL_MAP_XY_SNORM)
        {
            normal.xy = texel.xy;
        }
        // BC5 stores only XY. Reconstruct the positive Z hemisphere from
        // the filtered texel before applying the authored normal strength.
        normal.z = sqrt(saturate(1.0f - dot(normal.xy, normal.xy)));
    }
    normal.xy *= normalScale;
    return normal;
}

#endif
