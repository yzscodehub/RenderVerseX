#ifndef RVX_SCENE_GI_STORAGE_HLSLI
#define RVX_SCENE_GI_STORAGE_HLSLI

// Four-stop headroom for linear hit lighting. A fixed power of two keeps
// spatial filtering, temporal interpolation and relative exposure in one
// domain. Do not apply this scale to the producer's scene-color residual.
static const float RVX_SCENE_GI_STORAGE_SCALE = 0.0625;
static const float RVX_SCENE_GI_DECODE_SCALE = 1.0 / RVX_SCENE_GI_STORAGE_SCALE;

// Input has already passed the finite, non-negative and 65504 range
// checks. Convert to an exact binary16 lattice point before the typed UAV
// store, which can truncate an unrounded float on the native device.
// Round across exponent changes as well as the subnormal/normal boundary.
float3 RVXRoundSceneGIStorage(float3 scaled)
{
    const uint3 bits = asuint(scaled);
    const uint3 even = (bits >> 13u) & 1u;
    const float3 normal = asfloat((bits + 0xfffu + even) & 0xffffe000u);
    const float3 subnormal = round(min(scaled, 0.00006103515625) * 16777216.0) * (1.0 / 16777216.0);
    return float3(scaled.x < 0.00006103515625 ? subnormal.x : normal.x,
                  scaled.y < 0.00006103515625 ? subnormal.y : normal.y,
                  scaled.z < 0.00006103515625 ? subnormal.z : normal.z);
}

#endif
