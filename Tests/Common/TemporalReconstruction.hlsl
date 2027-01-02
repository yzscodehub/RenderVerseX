// Compiled only by TemporalReconstructionNative.h, appended to the live
// TAA.hlsl source. It supplies VSOutput, the original neighborhood and
// color helpers, and the production binding layout. Neither entry is cooked.

// The private fixture uses DepthProjection.xy/zw for output extent / inverse
// extent. All depth samples are positive linear distances. The generator
// uses ResolvePolicy = (current left, prior left, zero-based frame, P).
struct Generated
{
    float4 color : SV_TARGET0;
    float depth : SV_TARGET1;
    float2 velocity : SV_TARGET2;
    float reactive : SV_TARGET3;
};

Generated PSGenerate(VSOutput input)
{
    float2 offset = float2(-JitterPixels.x, JitterPixels.y);
    float2 prior = float2(-JitterPixels.z, JitterPixels.w);
    float2 p = (input.TexCoord - offset * RenderSize.zw) * DepthProjection.xy - float2(1152, 656);
    float left = ResolvePolicy.x;
    uint frame = (uint)ResolvePolicy.z;
    bool cut = frame >= 12u;
    bool blocker = p.x >= left && p.x < left + 48.0 && p.y >= 24.0 && p.y < 64.0;
    bool pane = p.x >= 112.0 && p.x < 224.0 && p.y >= 80.0 && p.y < 116.0;
    bool lines = p.x >= 138.0 && p.x < 228.0 && p.y >= 15.0 && p.y < 68.0;
    float3 color = cut ? float3(0.75, 0.25, 0.125) : float3(0.25, 0.375, 0.5);
    if (blocker)
        color = float3(1.5, 0.25, 0.125);
    if (lines)
        color = frac((p.x + p.y * 0.3125) / 5.5) < 0.375 ?
            float3(0.875, 0.25, 0.5) : float3(0.125, 0.0625, 0.25);
    if (pane)
    {
        // A bright contribution disappears without a depth change. Fine
        // detail keeps a stale bright sample inside the neighborhood clamp.
        float red = frame < 4u || frac((p.x + p.y * 0.18) / 3.5) < 0.45 ? 1.0 : 0.125;
        color = float3(red, red * 0.5, red * 0.25);
    }
    float2 stableMotion = float2(blocker ? left - ResolvePolicy.y : 0.0, 0.0) * DepthProjection.zw;
    float2 motion = stableMotion + (offset - prior) * RenderSize.zw;
    Generated output;
    output.color = float4(color * ResolvePolicy.w, 1.0);
    output.depth = blocker ? 2.0 : 12.0;
    output.velocity = motion * float2(2.0, -2.0);
    output.reactive = pane && (frame == 4u || frame == 5u) ? 1.0 : 0.0;
    return output;
}

struct Reconstruction
{
    float4 color : SV_TARGET0;
    float4 candidate : SV_TARGET1;
    float depth : SV_TARGET2;
    // Effective weight, first rejection, exact old red and old depth at this
    // output texel. The last two channels independently witness the handoff.
    float4 decision : SV_TARGET3;
};

Reconstruction PSReconstruct(VSOutput input)
{
    uint2 size = uint2(RenderSize.xy);
    uint2 dst = uint2(input.Position.xy);
    float2 uv = input.TexCoord;
    float2 offset = float2(-JitterPixels.x, JitterPixels.y);
    float2 prior = float2(-JitterPixels.z, JitterPixels.w);
    bool nativeGrid = all(RenderSize.xy == DepthProjection.xy);
    float2 source = input.Position.xy * RenderSize.xy * DepthProjection.zw;
    uint2 pixel = nativeGrid ? dst : min(uint2(source), size - 1u);
    float2 phase = nativeGrid ? offset : source - (float2(pixel) + 0.5) + offset;
    CurrentColorNeighborhood n = SampleCurrentColorNeighborhood(pixel, size, phase);
    float3 current = SanitizeColor(n.center.rgb);
    FollowedSurface surface = FollowSurface(int2(pixel), int2(size));
    float depth = surface.depth;
    float reactive = saturate(n.reactiveMaximum * max(ResolveParams.y, 0.0));
    float3 result = current;
    float count = 1.0;
    float4 decision = float4(0.0, 1.0, -1.0, -1.0); // reset or spatial control
    if (ResolveParams.w > 0.5)
    {
        // No resolution change is permitted within one history epoch. Pixel
        // jitter belongs to the source grid. Motion and history sampling use UV.
        float2 motionNdc = surface.velocity;
        float2 motion = float2(0.5 * motionNdc.x, -0.5 * motionNdc.y) - (offset - prior) * RenderSize.zw;
        float2 prevUV = uv - motion * FeedbackParams.z;
        bool inside = all(prevUV >= 0.0) && all(prevUV <= 1.0);
        float4 previousDepths = LoadHistoryDepths(saturate(prevUV), int2(DepthProjection.xy));
        bool matched = ContainsDepth(previousDepths, depth) ||
            NeighborhoodMatches(int2(pixel), int2(size), surface.velocity, previousDepths);
        RVXExposureState exposure = ExposureState[0];
        float rescale = RVXExposureStateIsValid(exposure)
            ? RVXExposurePreExposure(exposure) / RVXExposurePreviousPreExposure(exposure) : 1.0;
        float4 oldSample = HistoryColor.SampleLevel(LinearClampSampler, saturate(prevUV), 0.0);
        float3 old = SanitizeColor(oldSample.rgb);
        float3 history = SanitizeColor(YCoCgToRGB(clamp(RGBToYCoCg(old * rescale),
                                                       n.minimumYCoCg, n.maximumYCoCg)));
        float rejection = saturate(length(motion) * max(FeedbackParams.w, 0.0));
        float weight = lerp(saturate(FeedbackParams.y), saturate(FeedbackParams.x), rejection);
        weight *= 1.0 - reactive;
        weight *= (inside && matched && IsFiniteColor(history)) ? 1.0 : 0.0;
        if (weight > 0.0)
        {
            count = clamp(oldSample.a, 1.0, 255.0) + 1.0;
            weight = min(weight, 1.0 - 1.0 / count);
        }
        result = lerp(current, history, weight);
        float reason = !inside ? 2.0 : !matched ? 3.0 : reactive >= 1.0 ? 4.0 : 0.0;
        decision = float4(weight, reason, HistoryColor.Load(int3(dst, 0)).r, HistoryDepth.Load(int3(dst, 0)));
    }
    float3 candidate = SanitizeColor(result);
    float3 detail = (candidate - n.axialAverageRGB) * (saturate(ResolveParams.z) * (1.0 - reactive));
    float3 limit = candidate * 0.125;
    float3 lower = max(-limit, min(n.minimumRGB - candidate, 0.0));
    float3 upper = min( limit, max(n.maximumRGB - candidate, 0.0));
    Reconstruction output;
    output.color = float4(SanitizeColor(candidate + clamp(detail, lower, upper)), n.center.a);
    output.candidate = float4(candidate, count);
    output.depth = depth;
    output.decision = decision;
    return output;
}
