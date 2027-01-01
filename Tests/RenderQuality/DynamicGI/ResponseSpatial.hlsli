// Included only in the privately cooked response experiment. This entry keeps
// the stock resource bindings and preserves its materialized-radiance path.
#ifndef RVX_RESPONSE_VARIANT
#error RVX_RESPONSE_VARIANT must be selected by the experiment
#endif

[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= ExtentAndStep.xy))
        return;

    float4 center = Irradiance.Load(int3(id.xy, 0));
    if (center.a < 0.5 || !all(isfinite(center)))
    {
        Output[id.xy] = center;
        return;
    }

#if RVX_RESPONSE_VARIANT == 2
    if (ExtentAndStep.z != 1)
    {
        RVXReferenceSpatial(id);
        return;
    }
#endif

    float depth = LinearDepth(id.xy);
    float3 normal = DecodeNormal(Normal.Load(int3(id.xy, 0)).xy);
    if (ExtentAndStep.w != 0 || !isfinite(depth) || depth <= 0.0 || !all(isfinite(normal)))
    {
        RVXReferenceSpatial(id);
        return;
    }

    uint material = MaterialIdentity.Load(int3(id.xy, 0));
    float depthScale = max(0.002, depth * 0.01);
    float3 broadSum = 0.0;
    float broadWeight = 0.0;
#if RVX_RESPONSE_VARIANT == 2
    uint less = 0;
    uint greater = 0;
    uint support = 0;
    float centerLuma = dot(center.rgb, float3(0.2126, 0.7152, 0.0722));
#endif

    for (int y = -2; y <= 2; ++y)
        for (int x = -2; x <= 2; ++x)
        {
            int2 p = int2(id.xy) + int2(x, y) * int(ExtentAndStep.z);
            if (any(p < 0) || any(p >= int2(ExtentAndStep.xy)))
                continue;

            float4 sampleValue = Irradiance.Load(int3(p, 0));
            if (sampleValue.a < 0.5 || !all(isfinite(sampleValue)) ||
                MaterialIdentity.Load(int3(p, 0)) != material)
                continue;

            float sampleDepth = LinearDepth(p);
            float depthDelta = abs(depth - sampleDepth);
            float agreement = dot(normal, DecodeNormal(Normal.Load(int3(p, 0)).xy));
            if (!isfinite(sampleDepth) || sampleDepth <= 0.0 ||
                !isfinite(agreement) || agreement < 0.9 || depthDelta > depthScale)
                continue;

            // The broader kernel increases effective sampling support
            // without widening the geometry acceptance domain.
            float geometryWeight = pow(saturate(agreement), 32.0) * exp(-depthDelta / depthScale);
            float distance2 = float(x*x + y*y);
            float broad = exp(-distance2 / 12.0) * geometryWeight;
            broadSum += sampleValue.rgb * broad;
            broadWeight += broad;

#if RVX_RESPONSE_VARIANT == 2
            if (x != 0 || y != 0)
            {
                float sampleLuma = dot(sampleValue.rgb, float3(0.2126, 0.7152, 0.0722));
                float threshold = max(0.002, 0.12 * max(centerLuma, sampleLuma));
                less += sampleLuma < centerLuma - threshold ? 1 : 0;
                greater += sampleLuma > centerLuma + threshold ? 1 : 0;
                ++support;
            }
#endif
        }

#if RVX_RESPONSE_VARIANT == 2
    // The spatial pass cannot see temporal age. At the first step only,
    // treat a center outlier supported on at least two thirds of the valid
    // neighbors as low confidence. Use the ordinary weights elsewhere.
    if (support < 8 || 3 * max(less, greater) < 2 * support)
    {
        RVXReferenceSpatial(id);
        return;
    }
#endif
    Output[id.xy] = float4(broadWeight > 1.e-8 ? broadSum / broadWeight : center.rgb, center.a);
}
