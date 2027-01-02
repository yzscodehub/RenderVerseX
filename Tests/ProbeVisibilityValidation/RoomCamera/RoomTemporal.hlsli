// Used only in the isolated RawDiffuse camera experiment. Composite
// encodes -(1 + 16 * unexposed lamp radiance). A valid black receiver
// has a tag of -1. Ordinary surfaces and G1 fallbacks are never tagged.
bool RoomMarked(float tag)
{
    return ResolvePolicy.x < 0.5 && ResolvePolicy.z < 0.5 && isfinite(tag) && tag <= -1.0;
}

bool RoomCompatible(float tag, float other)
{
    return RoomMarked(other) && abs(tag - other) <= 0.1 * abs(tag + 1.0);
}

float RoomLamp(float tag)
{
    return (-1.0 - tag) * (RVXExposurePreExposure(ExposureState[0]) / 16.0);
}

float RoomDepth(int2 pixel)
{
    const float raw = CurrentDepth.Load(int3(pixel, 0));
    if (ResolvePolicy.y <= 0.5)
        return raw;
    const float denominator = raw * DepthProjection.z - DepthProjection.x;
    return abs(denominator) > 1.0e-8 ?
        abs((DepthProjection.y - raw * DepthProjection.w) / denominator) : 0.0;
}

bool RoomDepthMatches(float anchor, float value, float tolerance)
{
    return isfinite(anchor) && anchor > 0 && isfinite(value) && value > 0 &&
           abs(value - anchor) <= tolerance;
}

struct RoomSupport
{
    float tag;
    float depth;
    float tolerance;
    bool compatible;
    float3 sum;
    float weight;
};

RoomSupport RoomBegin(uint2 pixel)
{
    RoomSupport s = (RoomSupport)0;
    s.tag = CurrentColor.Load(int3(pixel, 0)).a;
    if (RoomMarked(s.tag))
    {
        s.depth = RoomDepth(pixel);
        s.compatible = s.depth > 0 && isfinite(s.depth);
        s.tolerance = max(0.0005, s.depth * max(ResolveParams.x, 0.0));
    }
    return s;
}

// Classify each raw tap before reconstruction. An interpolated alpha
// alone cannot prove that no glass or missing probe crossed the footprint.
float RoomGather(inout RoomSupport s, int2 pixel, int2 offset, float4 sampleValue,
                 float3 rgb, float reconstructionWeight)
{
    const bool marked = RoomMarked(sampleValue.a);
    if (s.compatible)
    {
        const bool supported = RoomCompatible(s.tag, sampleValue.a) &&
            ReactiveMask.Load(int3(pixel, 0)) == 0.0 &&
            RoomDepthMatches(s.depth, RoomDepth(pixel), s.tolerance);
        if (supported)
        {
            const float w = (offset.x == 0 ? 2.0 : 1.0) * (offset.y == 0 ? 2.0 : 1.0);
            s.sum += w * max(rgb - RoomLamp(sampleValue.a), 0.0);
            s.weight += w;
        }
        else if (reconstructionWeight > 0)
            s.compatible = false;
    }
    return marked ? 1.0 : SanitizeScalar(sampleValue.a);
}

// The history tag describes the previous INPUT. Never subtract it from
// a blended history or assume the previous color used only one lamp.
void RoomResolve(RoomSupport s, uint2 pixel, uint2 extent, float2 previousUV, float2 motion,
                 float3 minimumYCoCg, float3 maximumYCoCg, float historyRescale,
                 float historyWeight, inout float3 resolved,
                 out float3 displayAverage, out float displayWeight)
{
    displayAverage = 0;
    displayWeight = 0;
    const float speed = length(motion * float2(extent));
    // A valid black sample contributes no lamp variance. Preserve stock
    // TAA and do not smooth the unrelated residual on the dark side.
    if (!s.compatible || s.tag >= -1.0 || s.weight <= 0 ||
        speed > 2.0 || !isfinite(speed) || historyWeight <= 0)
        return;
    const bool stationary = speed < 0.125;
    const float2 q = stationary ? float2(pixel) : previousUV * float2(extent) - 0.5;
    const int2 base = int2(floor(q));
    const float2 phase = frac(q);
    float3 previous = 0;
    [unroll] for (int y = 0; y <= 1; ++y)
    {
        [unroll] for (int x = 0; x <= 1; ++x)
        {
            const int2 p = base + int2(x, y);
            const float weight = (x ? phase.x : 1 - phase.x) * (y ? phase.y : 1 - phase.y);
            if (weight > 0)
            {
                if (any(p < 0) || any(p >= int2(extent))) return;
                const float4 h = HistoryColor.Load(int3(p, 0));
                if (!RoomCompatible(s.tag,h.a) || !IsFiniteColor(h.rgb) ||
                    !RoomDepthMatches(s.depth, HistoryDepth.Load(int3(p,0)), s.tolerance))
                    return;
                previous += h.rgb * weight;
            }
        }
    }

    const float lamp = RoomLamp(s.tag);
    // A deterministic lamp narrows the noisy sample envelope. Allow
    // one lamp level of headroom in luminance only. Preserve the
    // original chroma bounds, lower limit and rejection weights.
    const float3 hi = maximumYCoCg + float3(lamp, 0, 0);
    const float3 clipped = clamp(RGBToYCoCg(previous * historyRescale), minimumYCoCg, hi);
    resolved = lerp(s.sum / s.weight + lamp, SanitizeColor(YCoCgToRGB(clipped)), historyWeight);

    if (!stationary) return;
    // Smooth only the display. This average is never promoted into history.
    const int2 offsets[4] = {int2(-1,0), int2(1,0), int2(0,-1), int2(0,1)};
    float3 sum = 0;
    uint count = 0;
    [unroll] for (uint k = 0; k < 4; ++k)
    {
        const int2 p = int2(pixel) + offsets[k];
        if (all(p >= 0) && all(p < int2(extent)))
        {
            const float4 h = HistoryColor.Load(int3(p,0));
            if (RoomCompatible(s.tag, h.a) && IsFiniteColor(h.rgb) &&
                RoomDepthMatches(s.depth, HistoryDepth.Load(int3(p,0)), s.tolerance) &&
                RoomCompatible(s.tag, CurrentColor.Load(int3(p,0)).a) &&
                ReactiveMask.Load(int3(p,0)) == 0.0 &&
                RoomDepthMatches(s.depth, RoomDepth(p), s.tolerance))
            {
                sum += h.rgb * historyRescale;
                ++count;
            }
        }
    }
    if (count >= 2)
    {
        displayAverage = sum / count;
        displayWeight = 0.5 * historyWeight;
    }
}
