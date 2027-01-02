struct Reuse
{
    float4 prior;
    float2 previousPixel;
    float coverage;
    float previousHit;
    float weight;
    float sigma;
    uint reason;
    uint previousMaterial;
};

Reuse ReprojectCoat(uint2 pixel, float z, CoatTap tap, Estimate current, RVXExposureState state)
{
    Reuse result = (Reuse)0;
    result.reason = RVX_COLD;
    if (Grid.w == 0 || (Grid.z & 2u)==0) return result;
    if (tap.raw.w == -RVX_SKY)
    {
        result.reason = RVX_NO_RAY;
        return result;
    }

    // Current and history signals are on their own jittered raster grids.
    // For a flat reflector, reflect the hit about the receiver plane:
    // the virtual point lies t metres beyond the receiver on the eye ray.
    // Use the previous-camera projection of that point for the highlight,
    // but still validate the previous *receiver*, not the virtual depth.
    result.reason = RVX_OUTSIDE;
    const float2 size = float2(Grid.xy);
    const float2 uv = (float2(pixel)+0.5)/size;
    const float2 ndc = uv * float2(2,-2) + float2(-1,1);
    const float4 previous = mul(CurrentToPrevious,float4(ndc,z,1));
    if (!(previous.w > 1.e-6) || !all(isfinite(previous))) return result;
    const float3 oldNdc = previous.xyz/previous.w;
    if (oldNdc.z < 0 || oldNdc.z > 1 || any(abs(oldNdc.xy) > 1)) return result;
    const float receiverZ = CoatDepth(oldNdc.z,PreviousDepth);
    const float2 receiverUV = oldNdc.xy * float2(.5,-.5) + .5;
    const float movement = length((receiverUV-uv)*size);
    if (!(receiverZ > 0) || movement > 24.0) return result;
    float2 sampleUV = receiverUV;
    float parallax = 0.0;
    if (tap.raw.w > 0 && tap.raw.w < RVX_SKY)
    {
        const float clipW = abs(Depth.w - tap.depth*Depth.z);
        const float distance = tap.depth*length(float3(ndc*InverseFocal.xy,1));
        const float ratio = tap.raw.w/max(distance,1.e-4);
        const float4 projected = previous*(1.0+ratio) - PreviousEyeClip*(ratio/max(clipW,1.e-5));
        if (!(projected.w > 1.e-6)) return result;
        const float2 virtualUV = (projected.xy/projected.w)*float2(.5,-.5)+.5;
        sampleUV = lerp(receiverUV,virtualUV,1.0-smoothstep(.12,.65,tap.roughness));
        parallax = length((sampleUV-receiverUV)*size);
        if (parallax > 8.0) return result;
    }
    const float2 pos = sampleUV*size - .5;
    if (!all(isfinite(pos)) || any(pos < 0) || any(pos >= size-1)) return result;
    result.previousPixel = pos;
    const int2 first = int2(floor(pos));
    const float2 f = frac(pos);
    float age = 16.0;
    float sumSigma = 0;
    float3 sum = 0;
    float surfaceWeight = 0;
    float largest = 0;
    float normalWeight = 0;
    CoatTap expected = tap;
    expected.depth = receiverZ;

    [unroll] for (int j=0;j<2;++j)
    {
        [unroll] for (int i=0;i<2;++i)
        {
            const float wi = (i==0 ? 1-f.x : f.x) * (j==0 ? 1-f.y : f.y);
            if (wi <= .0001) continue;
            const int3 location = int3(first+int2(i,j),0);
            const uint4 packed = PriorSurface.Load(location);
            const float4 guide = CoatUnpackGuide(packed.z);
            CoatTap test = (CoatTap)0;
            test.material = packed.y;
            test.depth = CoatDepth(asfloat(packed.x),PreviousDepth);
            test.normal = CoatNormal(guide.xy);
            test.roughness = guide.z;
            test.strength = guide.w;
            test.raw.w = f16tof32(packed.w & 0xffffu);
            const float threshold = .002 + receiverZ*(.006 + .002*parallax);
            if (!SameCoat(expected,test,threshold)) continue;
            surfaceWeight += wi;
            if (!CompatibleHit(tap.raw.w,test.raw.w,tap.roughness)) continue;
            const float4 prior = PriorColor.Load(location);
            const float sigma = f16tof32(packed.w >> 16u);
            if (!all(isfinite(prior)) || any(prior.rgb < 0) || prior.a < 1 || prior.a > 16 ||
                !(sigma >= 0) || !isfinite(sigma)) continue;
            result.coverage += wi;
            sum += prior.rgb*wi;
            sumSigma += sigma*wi;
            normalWeight += saturate(dot(tap.normal,test.normal))*wi;
            age = min(age,prior.a);
            if (wi > largest)
            {
                largest = wi;
                result.previousHit = test.raw.w;
                result.previousMaterial = test.material;
            }
        }
    }
    result.reason = surfaceWeight < .94 ? RVX_RECEIVER : RVX_HIT;
    if (surfaceWeight < .94 || result.coverage < .60) return result;
    const float scale = RVXExposureProducerScale(state)/RVXExposurePreExposure(state);
    const float3 old = sum * (scale/result.coverage);
    const float oldSigma = sumSigma * (scale/result.coverage);
    if (!all(isfinite(old)) || !isfinite(oldSigma) || any(old>65504.0)) return result;
    result.prior = float4(old,age);

    // A radiance change can occur with identical receiver depth. Reject
    // large innovations and bound smaller ones using the local variance.
    const float mean = CoatY(current.color);
    const float noise = max(current.sigma, min(2.0*current.sigma,oldSigma));
    const float limit = max(.006*RVXExposureProducerScale(state)+.12*mean,2.25*noise);
    const float error = abs(CoatY(old)-mean);
    result.reason = RVX_CHANGE;
    if (error > 3.0*limit) return result;
    const float stability = 1.0-smoothstep(limit,3.0*limit,error);
    const float orientation = smoothstep(.98,.9995,normalWeight/result.coverage);
    const float cap = movement > 1.5 ? .875 : .9375;
    result.weight = min(cap,age/(age+1.0)) * stability * orientation * saturate(result.coverage/.94);
    if (result.weight <= .001)
    {
        result.weight = 0;
        return result;
    }
    result.reason = RVX_REUSE;
    result.sigma = oldSigma;
    return result;
}
