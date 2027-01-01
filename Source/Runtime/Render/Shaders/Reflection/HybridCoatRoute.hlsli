#ifndef RVX_HYBRID_COAT_ROUTE_HLSLI
#define RVX_HYBRID_COAT_ROUTE_HLSLI

// R8_UNORM is shared only by the paired, non-qualification passes.
// Skip every existing route byte (including 0, 17, 32, 85, 170 and 255).
// The endpoints are exact. Intermediate weights err by at most 0.5 / 219.
float RVX_EncodeCoatFallback(float globalWeight)
{
    uint code = 33u + uint(round(saturate(globalWeight) * 219.0));
    if (code >= 85u) ++code;
    if (code >= 170u) ++code;
    return float(code) / 255.0;
}

bool RVX_DecodeCoatFallback(float route, out float globalWeight)
{
    globalWeight = 0.0;
    if (!isfinite(route) || route < 0.0 || route > 1.0)
        return false;
    uint code = uint(round(route * 255.0));
    if (code < 33u || code == 85u || code == 170u || code == 255u)
        return false;
    if (code > 170u) --code;
    if (code > 85u) --code;
    // A reciprocal multiply on DXIL can round 219/219 down by one ULP.
    if (code == 33u) return true;
    globalWeight = code == 252u ? 1.0 : float(code - 33u) / 219.0;
    return true;
}

bool RVX_IsSelectedCoat(float lobe, float tag)
{
    return lobe == 2.0 && isfinite(tag) && tag >= -1.0 && tag < 0.0;
}

#endif
