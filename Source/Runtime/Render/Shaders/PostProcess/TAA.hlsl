// =============================================================================
// TAA.hlsl - Temporal resolve with fused history candidates
// =============================================================================
//
// The resolve consumes current HDR color, committed history, current/previous
// linear depth, velocity and the renderer reactive mask. The same draw emits
// post-process output plus immutable color/depth history candidates through
// MRT; presentation code promotes those candidates only after exact Present.
// =============================================================================

#include "../Include/FullscreenTriangle.hlsli"
#include "../Include/Exposure.hlsli"

cbuffer TAAConstants : register(b0, space0)
{
    float4 RenderSize;       // xy = extent, zw = inverse extent
    float4 FeedbackParams;   // min, max, motion scale, velocity rejection
    float4 ResolveParams;    // depth reject scale, reactive scale, sharpness, history valid
    float4 JitterPixels;     // current xy / previous xy projection perturbation
    float4 ResolvePolicy;    // x: producer exposure, y: device depth, z: GI, w: GI mode or 3 for static presentation
    float4 DepthProjection;  // P22/P32/P23/P33
    float4x4 CurrentClipToPreviousClip;
    float4 PreviousDepthProjection;
};

Texture2D<float4> CurrentColor : register(t1, space0);
Texture2D<float4> HistoryColor : register(t2, space0);
Texture2D<float> CurrentDepth : register(t3, space0);
Texture2D<float> HistoryDepth : register(t4, space0);
Texture2D<float2> Velocity : register(t5, space0);
Texture2D<float> ReactiveMask : register(t6, space0);
SamplerState LinearClampSampler : register(s7, space0);
StructuredBuffer<RVXExposureState> ExposureState : register(t8, space0);

struct VSOutput
{
    float4 Position : SV_POSITION;
    float2 TexCoord : TEXCOORD0;
};

VSOutput VSMain(uint vertexId : SV_VertexID)
{
    VSOutput output;
    output.TexCoord = RVX_GetFullscreenTriangleTexCoord(vertexId);
    output.Position = RVX_GetFullscreenTrianglePosition(output.TexCoord);
    return output;
}

float3 RGBToYCoCg(float3 color)
{
    const float y = dot(color, float3(0.25, 0.5, 0.25));
    const float co = color.r - color.b;
    const float cg = color.g - 0.5 * (color.r + color.b);
    return float3(y, co, cg);
}

float3 YCoCgToRGB(float3 color)
{
    const float r = color.x + 0.5 * color.y - 0.5 * color.z;
    const float g = color.x + 0.5 * color.z;
    const float b = color.x - 0.5 * color.y - 0.5 * color.z;
    return float3(r, g, b);
}

bool IsFiniteColor(float3 color)
{
    // The equality test rejects NaN and the magnitude bound rejects infinities
    // without relying on backend-specific intrinsic availability.
    return all(color == color) && all(abs(color) < 1.0e20);
}

float3 SanitizeColor(float3 color)
{
    return IsFiniteColor(color) ? max(color, 0.0) : float3(0.0, 0.0, 0.0);
}

float SanitizeScalar(float value)
{
    return (value == value && abs(value) < 1.0e20) ? value : 0.0;
}

// This branch samples only camera motion over the same world-space geometry.
// Use the projected receiver's prior view depth rather than its current
// depth, which changes as the camera approaches or rotates past the surface.
bool TryReprojectDiffuseReceiver(float2 uv,
                                float rawDepth,
                                float2 velocityUV,
                                float2 previousRasterOffsetPixels,
                                out float4 historySample)
{
    historySample = 0.0;
    const float4 previousClip = mul(CurrentClipToPreviousClip,
        float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, rawDepth, 1.0));
    if (!all(isfinite(previousClip)) || previousClip.w <= 1.0e-8)
        return false;

    const float3 previousNDC = previousClip.xyz / previousClip.w;
    const float2 rasterUV = float2(previousNDC.x * 0.5 + 0.5, 0.5 - previousNDC.y * 0.5);
    const float2 previousUV = rasterUV - previousRasterOffsetPixels * RenderSize.zw;
    const float2 guard = RenderSize.zw * 0.5;
    if (previousNDC.z < 0.0 || previousNDC.z > 1.0 ||
        any(previousUV < guard) || any(previousUV > 1.0 - guard) ||
        length((previousUV - uv) * RenderSize.xy) > 4.0 ||
        length((previousUV - velocityUV) * RenderSize.xy) > 1.0)
        return false;

    const float denominator =
        previousNDC.z * PreviousDepthProjection.z - PreviousDepthProjection.x;
    if (abs(denominator) <= 1.0e-8)
        return false;
    const float expectedDepth =
        abs((PreviousDepthProjection.y - previousNDC.z * PreviousDepthProjection.w) /
            denominator);
    if (!isfinite(expectedDepth) || expectedDepth <= 0.0)
        return false;

    // Reject a footprint that overlaps a nearer or farther receiver instead
    // of blending light across an emerging silhouette.
    const float2 samplePosition = previousUV * RenderSize.xy - 0.5;
    const int2 first = int2(floor(samplePosition));
    const float2 phase = frac(samplePosition);
    const int2 last = int2(RenderSize.xy) - 1;
    const float tolerance = max(0.0005, expectedDepth * ResolveParams.x);
    float3 color = 0.0;
    float historyCount = 8.0;
    [unroll]
    for (int y = 0; y < 2; ++y)
    {
        [unroll]
        for (int x = 0; x < 2; ++x)
        {
            const float weight = (x == 0 ? 1.0 - phase.x : phase.x) *
                                 (y == 0 ? 1.0 - phase.y : phase.y);
            if (weight > 0.0)
            {
                const int2 samplePixel = clamp(first + int2(x, y), int2(0, 0), last);
                const float depth = HistoryDepth.Load(int3(samplePixel, 0));
                const float4 sampleColor = HistoryColor.Load(int3(samplePixel, 0));
                if (!isfinite(depth) || depth <= 0.0 ||
                    abs(depth - expectedDepth) > tolerance ||
                    !IsFiniteColor(sampleColor.rgb) ||
                    !isfinite(sampleColor.a) || sampleColor.a < 1.0)
                    return false;
                color += sampleColor.rgb * weight;
                historyCount = min(historyCount, sampleColor.a);
            }
        }
    }
    historySample = float4(color, historyCount);
    return true;
}

float LoadLinearDepth(int2 pixel)
{
    const float raw = CurrentDepth.Load(int3(pixel, 0));
    if (ResolvePolicy.y <= 0.5)
        return raw;
    const float denominator = raw * DepthProjection.z - DepthProjection.x;
    return abs(denominator) > 1.0e-8
        ? abs((DepthProjection.y - raw * DepthProjection.w) / denominator)
        : 0.0;
}

// Velocity covers the extent with two units, so this is half a pixel per frame.
bool MovesAlike(float2 first, float2 second)
{
    return length((first - second) * RenderSize.xy) <= 1.0;
}

// The surface whose motion a pixel follows. Its depth goes into the history.
struct FollowedSurface
{
    float depth;
    float2 velocity;
};

// A pixel beside something nearer that moves differently shows a part of it, because
// of the jitter and the filter. It follows the nearer surface, so that the edge keeps
// its history. Once that surface has left, its depth no longer matches, and its color
// does not stay behind.
FollowedSurface FollowSurface(int2 pixel, int2 extent)
{
    FollowedSurface surface;
    surface.depth = LoadLinearDepth(pixel);
    surface.velocity = Velocity.Load(int3(pixel, 0));
    int2 nearest = pixel;
    float nearestDepth = surface.depth;
    [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x)
    {
        const int2 p = clamp(pixel + int2(x, y), int2(0, 0), extent - 1);
        const float depth = LoadLinearDepth(p);
        if (depth > 0.0 && depth < nearestDepth)
        {
            nearest = p;
            nearestDepth = depth;
        }
    }
    if (nearestDepth < surface.depth * (1.0 - max(ResolveParams.x, 0.0)))
    {
        const float2 velocity = Velocity.Load(int3(nearest, 0));
        if (!MovesAlike(velocity, surface.velocity))
        {
            surface.depth = nearestDepth;
            surface.velocity = velocity;
        }
    }
    return surface;
}

struct CurrentColorNeighborhood
{
    float4 center;
    float3 minimumYCoCg;
    float3 maximumYCoCg;
    float3 minimumRGB;
    float3 maximumRGB;
    float3 axialAverageRGB;
    float reactiveMaximum;
};

CurrentColorNeighborhood SampleCurrentColorNeighborhood(uint2 centerPixel,
                                                        uint2 extent,
                                                        float2 rasterOffsetPixels)
{
    CurrentColorNeighborhood neighborhood;
    neighborhood.center = float4(0.0, 0.0, 0.0, 0.0);
    neighborhood.minimumYCoCg = float3(1.0e20, 1.0e20, 1.0e20);
    neighborhood.maximumYCoCg = float3(-1.0e20, -1.0e20, -1.0e20);
    neighborhood.minimumRGB = 1.0e20;
    neighborhood.maximumRGB = 0.0;
    float3 axialSumRGB = float3(0.0, 0.0, 0.0);
    float4 reconstructed = float4(0.0, 0.0, 0.0, 0.0);
    float3 rawCenter = float3(0.0, 0.0, 0.0);
    neighborhood.reactiveMaximum = 0.0;

    // Keep the traversal row-major so all resolve consumers share exactly one
    // deterministic 3x3 current-color window.
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            const int2 samplePixel = clamp(
                int2(centerPixel) + int2(x, y),
                int2(0, 0), int2(extent) - int2(1, 1));
            const float4 rawSample = CurrentColor.Load(
                int3(samplePixel, 0));
            const float3 sampleRGB = SanitizeColor(rawSample.rgb);
            const float3 sampleYCoCg = RGBToYCoCg(sampleRGB);
            // Reconstruct the stable grid even if a reactive pixel rejects
            // history. Reuse the same nine current-color texels.
            const float2 weightXY = max(
                1.0 - abs(float2(x, y) - rasterOffsetPixels), 0.0);
            const float weight = weightXY.x * weightXY.y;
            reconstructed += float4(sampleRGB, SanitizeScalar(rawSample.a)) * weight;
            if (weight > 0.0)
            {
                const float mask = ReactiveMask.Load(int3(samplePixel, 0));
                neighborhood.reactiveMaximum = max(neighborhood.reactiveMaximum,
                    (mask == mask && abs(mask) < 1.0e20) ? saturate(mask) : 1.0);
            }
            neighborhood.minimumYCoCg = min(
                neighborhood.minimumYCoCg, sampleYCoCg);
            neighborhood.maximumYCoCg = max(
                neighborhood.maximumYCoCg, sampleYCoCg);
            neighborhood.minimumRGB = min(neighborhood.minimumRGB, sampleRGB);
            neighborhood.maximumRGB = max(neighborhood.maximumRGB, sampleRGB);

            if (x == 0 && y == 0)
            {
                rawCenter = sampleRGB;
            }
            if (abs(x) + abs(y) == 1)
            {
                axialSumRGB += sampleRGB;
            }
        }
    }

    neighborhood.center = reconstructed;
    neighborhood.axialAverageRGB = axialSumRGB * 0.25 +
        reconstructed.rgb - rawCenter;
    return neighborhood;
}

// The depths of the texels that the history color is filtered from. They must not
// be filtered themselves: between two surfaces that yields a depth of neither.
float4 LoadHistoryDepths(float2 previousUV, int2 extent)
{
    const float2 position = previousUV * float2(extent) - 0.5;
    const int2 first = int2(floor(position));
    const float2 phase = position - floor(position);
    const float4 weights = float4((1.0 - phase.x) * (1.0 - phase.y), phase.x * (1.0 - phase.y),
                                  (1.0 - phase.x) * phase.y, phase.x * phase.y);
    float4 depths;
    [unroll] for (int i = 0; i < 4; ++i)
        depths[i] = HistoryDepth.Load(int3(clamp(first + int2(i & 1, i >> 1), int2(0, 0), extent - 1), 0));
    // Rounding can select a texel next to the exact one. It has no part in the color.
    return depths * float4(weights >= 0.05);
}

bool ContainsDepth(float4 depths, float depth)
{
    const float4 tolerances = max(0.0005, max(depths, depth) * max(ResolveParams.x, 0.0));
    return any(float4(depths > 0.0) * float4(abs(depths - depth) <= tolerances) > 0.0);
}

// Jitter moves edges between neighboring texels, so the history may belong to the
// surface next to this texel. Require one matching sample that moves alike, not an
// interval of depths that spans a gap.
bool NeighborhoodMatches(int2 pixel, int2 extent, float2 velocity, float4 historyDepths)
{
    [unroll] for (int y = -1; y <= 1; ++y)
    [unroll] for (int x = -1; x <= 1; ++x)
    {
        const int2 p = clamp(pixel + int2(x, y), int2(0, 0), extent - 1);
        if (ContainsDepth(historyDepths, LoadLinearDepth(p)) && MovesAlike(Velocity.Load(int3(p, 0)), velocity))
            return true;
    }
    return false;
}

struct TAAResolveOutput
{
    float4 ResolvedColor : SV_TARGET0;
    float4 HistoryColorCandidate : SV_TARGET1;
    float HistoryDepthCandidate : SV_TARGET2;
};

TAAResolveOutput PSResolve(VSOutput input)
{
    const uint2 extent = max(uint2(RenderSize.xy), uint2(1u, 1u));
    const uint2 pixel = min(uint2(input.Position.xy), extent - 1u);
    const float2 uv = input.TexCoord;
    // Projection column-2 jitter moves raster NDC by -jitter (clip.w=-z).
    // Top-left UV reverses NDC Y. The output/history grid itself is unjittered.
    const float2 rasterOffsetPixels = float2(-JitterPixels.x, JitterPixels.y);
    const float2 previousRasterOffsetPixels = float2(-JitterPixels.z, JitterPixels.w);
    const bool opaqueRefraction = ResolvePolicy.x > 0.5;
    const CurrentColorNeighborhood neighborhood =
        SampleCurrentColorNeighborhood(pixel, extent, rasterOffsetPixels);
    const float4 currentSample = neighborhood.center;
    const float3 current = SanitizeColor(currentSample.rgb);
    const float rawDepth = CurrentDepth.Load(int3(pixel, 0));
    FollowedSurface surface;
    if (ResolvePolicy.z > 0.5)
    {
        surface.depth = LoadLinearDepth(int2(pixel));
        surface.velocity = Velocity.Load(int3(pixel, 0));
    }
    else
        surface = FollowSurface(int2(pixel), int2(extent));
    const float currentDepth = surface.depth;
    const float reactive = saturate(
        neighborhood.reactiveMaximum * max(ResolveParams.y, 0.0));
    float3 resolved = current;
    // Frames that the history holds. It is stored in the alpha channel.
    float historyCount = 1.0;
    if (ResolveParams.w > 0.5)
    {
        // Engine velocity is current-NDC minus previous-NDC. Convert it to
        // top-left UV delta once: x maps directly, while UV y opposes NDC y.
        // Velocity includes raster jitter; stored candidates now use the
        // stable grid. Remove only jitter before applying genuine view motion.
        const float2 velocityNDC = surface.velocity;
        const float2 velocityUV = float2(velocityNDC.x * 0.5, -velocityNDC.y * 0.5);
        float2 sceneVelocityUV = velocityUV -
            (rasterOffsetPixels - previousRasterOffsetPixels) * RenderSize.zw;
        // A scene+camera revision proof makes the stable receiver grid an
        // identity map. Do not reproject its Monte Carlo history through
        // residual raster/object velocity; genuine motion lacks this proof.
        const bool diffuseGI = ResolvePolicy.z > 0.5;
        const bool staticGI = diffuseGI && ResolvePolicy.w == 1.0;
        const bool movingGI = diffuseGI && ResolvePolicy.w == 2.0;
        const bool stationaryCoverage = !diffuseGI && !opaqueRefraction &&
            ResolvePolicy.w == 3.0 && length(sceneVelocityUV * RenderSize.xy) < 0.125 &&
            isfinite(currentDepth) && currentDepth > 0.0;
        if (staticGI || stationaryCoverage) sceneVelocityUV = 0.0;
        const float2 previousUV = uv - sceneVelocityUV * FeedbackParams.z;
        const bool previousUVInBounds =
            all(previousUV >= 0.0) && all(previousUV <= 1.0);

        bool depthMatches = false;
        [branch] if (!diffuseGI)
        {
            const float4 historyDepths = LoadHistoryDepths(saturate(previousUV), int2(extent));
            depthMatches = ContainsDepth(historyDepths, currentDepth) ||
                NeighborhoodMatches(int2(pixel), int2(extent), surface.velocity, historyDepths);
        }
        else if (!movingGI)
        {
            const float previousDepth = HistoryDepth.SampleLevel(
                LinearClampSampler, saturate(previousUV), 0.0);
            depthMatches = abs(currentDepth - previousDepth) <=
                max(0.0005, max(abs(currentDepth), abs(previousDepth)) * max(ResolveParams.x, 0.0));
        }

        const RVXExposureState exposureState = ExposureState[0];
        const float historyRescale = RVXExposureStateIsValid(exposureState)
            ? (opaqueRefraction
                ? RVXExposureProducerScale(exposureState) / RVXExposurePreExposure(exposureState)
                : RVXExposurePreExposure(exposureState) / RVXExposurePreviousPreExposure(exposureState))
            : 1.0;
        float4 historySample;
        bool movingFootprintMatches = false;
        if (movingGI)
        {
            movingFootprintMatches = currentSample.a >= 0.999 && reactive < 0.001 &&
                TryReprojectDiffuseReceiver(uv, rawDepth, previousUV, previousRasterOffsetPixels,
                                            historySample);
            if (!movingFootprintMatches)
                historySample = 0.0;
        }
        else
        {
            historySample = HistoryColor.SampleLevel(
                LinearClampSampler, saturate(previousUV), 0.0);
        }
        const float3 historyPreExposed = SanitizeColor(historySample.rgb) *
            historyRescale;
        float3 historyYCoCg = RGBToYCoCg(historyPreExposed);
        // A dark Monte Carlo neighborhood is not evidence that previously
        // sampled illumination disappeared. Clipping it biases GI downward.
        // GI still uses depth/bounds/reactive rejection and bounded feedback;
        // deterministic scene-color and refraction retain their usual clamp.
        if (ResolvePolicy.z < 0.5)
            historyYCoCg = clamp(historyYCoCg,
                neighborhood.minimumYCoCg, neighborhood.maximumYCoCg);
        const float3 history = SanitizeColor(YCoCgToRGB(historyYCoCg));

        const float velocityRejection = saturate(
            length(sceneVelocityUV) * max(FeedbackParams.w, 0.0));
        float historyWeight = lerp(
            saturate(FeedbackParams.y),
            saturate(FeedbackParams.x),
            velocityRejection);
        // For a proven stationary receiver a glass edge changes coverage
        // across jitter phases. Use a bounded history there. Motion, cuts and
        // dynamic effects continue to reject reactive history completely.
        historyWeight = stationaryCoverage
            ? lerp(historyWeight, min(historyWeight, 0.875), reactive)
            : historyWeight * (1.0 - reactive);
        historyWeight *=
            (previousUVInBounds && depthMatches && IsFiniteColor(history))
                ? 1.0
                : 0.0;
        if (diffuseGI)
        {
            // Preserve the long static accumulation. Camera reprojection has
            // a short history to limit visibility errors at depth edges.
            // An explicitly valid legacy history with no camera transform
            // still has a velocity test. Only the frozen-grid proof above
            // may ignore residual motion. Disabled history skips this block.
            const bool velocityOnlyGI = ResolvePolicy.w == 0.0;
            const bool stationaryReceiverMatches = (staticGI || velocityOnlyGI) &&
                previousUVInBounds && depthMatches &&
                IsFiniteColor(history) && isfinite(historySample.a) &&
                historySample.a >= 1.0 && reactive < 0.001 &&
                length(sceneVelocityUV * RenderSize.xy) < 0.05;
            const bool accepted = stationaryReceiverMatches || movingFootprintMatches;
            historyCount = accepted ? min(historySample.a + 1.0, movingGI ? 8.0 : 256.0) : 1.0;
            historyWeight = 1.0 - 1.0 / historyCount;
        }
        else if (historyWeight > 0.0)
        {
            // A young history is an average. With the full weight, the first frame
            // after a reset would stay visible for dozens of frames.
            historyCount = clamp(historySample.a, 1.0, 255.0) + 1.0;
            historyWeight = min(historyWeight, 1.0 - 1.0 / historyCount);
        }
        resolved = lerp(current, history, historyWeight);
    }
    // History represents reconstructed radiance. Sharpening it again on every
    // presentation feeds the same high frequencies back into the next frame.
    const float3 historyCandidate = SanitizeColor(resolved);
    const float sharpenStrength = saturate(ResolveParams.z) * (1.0 - reactive);
    const float3 detail = (historyCandidate - neighborhood.axialAverageRGB) * sharpenStrength;
    // Bound detail by the original samples and by the receiver's radiance.
    // Neither a bright sky nor an emissive neighbour may blacken a thin edge.
    // Include the temporal estimate itself so valid GI history never clips.
    const float3 limit = historyCandidate * 0.125;
    const float3 lower = max(-limit, min(neighborhood.minimumRGB - historyCandidate, 0.0));
    const float3 upper = min( limit, max(neighborhood.maximumRGB - historyCandidate, 0.0));
    resolved = historyCandidate + clamp(detail, lower, upper);
    TAAResolveOutput output;
    output.ResolvedColor = float4(
        SanitizeColor(resolved),
        SanitizeScalar(currentSample.a));
    output.HistoryColorCandidate = float4(historyCandidate, historyCount);
    output.HistoryDepthCandidate =
        (currentDepth == currentDepth && abs(currentDepth) < 1.0e20)
            ? currentDepth
            : 0.0;
    return output;
}
