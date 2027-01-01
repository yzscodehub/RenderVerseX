// Private second dispatch. All source textures and the writable RGBA16F
// destination must be distinct. Material textures occupy slots [0,254).
#if !RVX_GI_SEPARATE_POINT && !RVX_GI_POINT_BOUNCE_REFERENCE
void RetraceCounters(uint byteOffset, uint4 counts)
{
    const uint4 total = WaveActiveSum(counts);
    if (WaveIsFirstLane() && any(total != 0u))
    {
        GIDiagnostics.InterlockedAdd(byteOffset, total.x);
        GIDiagnostics.InterlockedAdd(byteOffset + 4u, total.y);
        GIDiagnostics.InterlockedAdd(byteOffset + 8u, total.z);
        GIDiagnostics.InterlockedAdd(byteOffset + 12u, total.w);
    }
}

void RetraceRegion(uint2 pixel, uint4 bounds, uint byteOffset, uint4 counts)
{
    const bool inside = all(pixel >= bounds.xy) && all(pixel < bounds.zw);
    RetraceCounters(byteOffset, inside ? counts : uint4(0,0,0,0));
}

void RetraceGlobalFallback(uint2 pixel)
{
    uint bytes;
    GIDiagnostics.GetDimensions(bytes);
    const uint maskBytes = 2560u * 1440u / 2u;
    if (bytes != 256u && bytes != 256u + maskBytes)
    {
        if (all(pixel == 0u) && bytes >= 8u) GIDiagnostics.InterlockedAdd(4u, 1u);
        return;
    }
    const bool trace = GIEnvironmentAndBias.w == 3.0;
    const uint2 extent = GIExtentSamplesSeed.xy;
    uint sceneWidth, sceneHeight, baseWidth, baseHeight;
    GITextures[254].GetDimensions(sceneWidth, sceneHeight);
    GITextures[255].GetDimensions(baseWidth, baseHeight);
    // The host dispatches this extent. The readback must account for every
    // pixel. Avoid introducing a second launch builtin in the SPIR-V ABI.
    if (any(extent != uint2(2560,1440)) ||
        any(uint2(sceneWidth,sceneHeight) != extent) || any(uint2(baseWidth,baseHeight) != extent) ||
        GIExtentSamplesSeed.z == 0u || GIExtentSamplesSeed.z > 16u || GIPointLightHeader.x != 0u ||
        !RVXExposureStateIsValid(GIExposure[0]))
    {
        if (all(pixel == 0u))
        {
            GIInvalid(0x800000u);
            GIDiagnostics.InterlockedAdd(4u, 1u);
        }
        return;
    }

    const int3 texel = int3(pixel, 0);
    const float4 scene = GITextures[254].Load(texel);
    const float route = GIReceiverResponse.Load(texel).x;
    const float4 surface = GINormal.Load(texel);
    const float4 guide = GIReflectionGuide.Load(texel);
    bool valid = all(isfinite(scene)) && isfinite(route) && route >= 0.0 && route <= 1.0 &&
                 all(isfinite(surface)) && all(isfinite(guide));
    bool eligible = valid && route == 1.0 && guide.w == 1.0 &&
                          guide.z >= 0.0 && guide.z <= 0.1 && surface.w >= 0.95;
    float contactWeight = 1.0;
#if defined(RVX_CONTACT_GRAZING)
    // The original normal offset can move a shallow reflection well past
    // its contact. Fade the limited correction out at steeper incidence.
    if (eligible)
    {
        const float2 screen = (float2(pixel)+0.5)/float2(extent);
        const float4 h = mul(GIInverseViewProjection,
            float4(screen.x*2-1,1-screen.y*2,GIDepth.Load(texel),1));
        const float2 octNormal = guide.xy*2.0-1.0;
        float3 normal = float3(octNormal,1.0-abs(octNormal.x)-abs(octNormal.y));
        if (normal.z < 0)
            normal.xy=(1-abs(normal.yx))*float2(normal.x>=0?1:-1,normal.y>=0?1:-1);
        const float cosine = dot(normalize(normal),normalize(GICameraAndDistance.xyz*h.w-h.xyz));
        valid = all(isfinite(h)) && h.w > 1.e-8 && isfinite(cosine);
        contactWeight = 1.0-smoothstep(0.2,0.35,cosine);
        eligible = valid && cosine > 0.0 && contactWeight > 0.0;
    }
#endif
    float4 outputColor = scene;
    uint rayCount = 0u, hitCount = 0u, transmissionCount = 0u;
    bool applied = false;
    bool allMiss = false;
    [branch] if (trace && eligible)
    {
        const float3 baseline = GITextures[255].Load(texel).rgb;
        const float3 response = GISpecularResponse.Load(texel).rgb;
        const float depth = GIDepth.Load(texel);
        const float2 uv = (float2(pixel) + 0.5) / float2(extent);
        const float4 world = mul(GIInverseViewProjection, float4(uv.x*2-1, 1-uv.y*2, depth, 1));
        valid = RVX_IsDiffuseGIRadiance(baseline) && RVX_IsDiffuseGIRadiance(response) &&
                any(response > 0.0) && all(guide.xy >= 0.0) && all(guide.xy <= 1.0) &&
                all(isfinite(world)) && world.w > 1.e-8 && depth >= 0.0 && depth <= 1.0;
        if (valid)
        {
            const float2 oct = guide.xy * 2.0 - 1.0;
            float3 n = float3(oct, 1.0 - abs(oct.x) - abs(oct.y));
            if (n.z < 0.0)
                n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0 ? 1 : -1, n.y >= 0 ? 1 : -1);
            n = normalize(n);
            const float3 position = world.xyz / world.w;
            const float3 origin = position + n * GIEnvironmentAndBias.y;
            const float3 reflection = reflect(normalize(position - GICameraAndDistance.xyz), n);
            const uint seed = GIHash(pixel.x + pixel.y * extent.x) ^ 0x51633e2du;
            const float roughness = clamp(guide.z, 0.04, 1.0);
            GIPointLightSamples unusedLights = (GIPointLightSamples)0;
            valid = all(isfinite(origin)) && all(isfinite(reflection)) && all(isfinite(n));
            float3 weightedHits = 0.0;
            float hitWeight = 0.0, weightSum = 0.0;
            for (uint sampleIndex = 0u; valid && sampleIndex < GIExtentSamplesSeed.z; ++sampleIndex)
            {
                const uint index = GIExtentSamplesSeed.w * GIExtentSamplesSeed.z + sampleIndex;
                float weight;
                const float3 direction = RVX_SampleReflectionPrefilter(reflection,roughness,index,seed,weight);
                if (!isfinite(weight) || !all(isfinite(direction))) { valid = false; break; }
                if (weight <= 0.0 || dot(direction,n) <= 0.0) continue;
                const uint beforeHits = hitCount;
                const uint beforeThin = transmissionCount;
                const float3 incoming = GITraceIncident(origin,direction,index,seed,false,unusedLights,
                                                       valid,rayCount,hitCount,transmissionCount);
                if (!valid) break;
                weightSum += weight;
                // With point connections disabled, a miss through any number
                // of thin layers has no non-transmissive hit. Preserve its
                // original sky share, including for a completely open ray.
                if (hitCount - beforeHits > transmissionCount - beforeThin)
                {
                    weightedHits += incoming * weight;
                    hitWeight += weight;
                }
            }
            if (valid && hitWeight > 0.0)
            {
                // Only incoming is scene-linear. The other two textures have
                // already been pre-exposed, and the selected lobe is in scene.
                const float3 replacement = response * RVXExposureProducerScale(GIExposure[0]) * weightedHits;
                const float3 corrected = scene.rgb + contactWeight * (replacement - baseline * hitWeight) / weightSum;
                valid = all(isfinite(corrected)) && all(corrected <= 65504.0);
                if (valid)
                {
                    outputColor.rgb = max(corrected, 0.0);
                    applied = true;
                }
            }
            allMiss = valid && !applied && rayCount > 0u;
        }
    }
    // Flag an unintended edit before any temporal or presentation filter.
    if (!applied && any(asuint(outputColor) != asuint(scene))) valid = false;
    if (!valid) GIInvalid(0x800000u);
    GIOutput[pixel] = outputColor;

    // Half-open receiver regions from RoomFinish/study_finish.py. These
    // observations happen after the shading decision and never affect rays.
    const uint4 classification = uint4(1u, eligible ? 1u : 0u, applied ? 1u : 0u, allMiss ? 1u : 0u);
    RetraceCounters(0u, uint4(rayCount, valid ? 0u : 1u, hitCount, transmissionCount));
    RetraceCounters(32u, classification);
    const bool noLaunch = trace && eligible && rayCount == 0u;
    RetraceCounters(112u, uint4(noLaunch ? 1u : 0u,0u,0u,0u));
    if (bytes > 256u && eligible)
    {
        // Four bits per pixel. Zero is unselected. Codes 1..4 mean copy,
        // replacement, actual miss or thin escape, and no valid direction.
        const uint tag = !trace ? 1u : (applied ? 2u : (allMiss ? 3u : 4u));
        const uint index = pixel.y * extent.x + pixel.x;
        GIDiagnostics.InterlockedOr(256u + 4u * (index >> 3u), tag << (4u * (index & 7u)));
    }
    RetraceRegion(pixel, uint4(790,1042,875,1047), 48u, classification);
    RetraceRegion(pixel, uint4(816,437,942,672), 64u, classification);
    RetraceRegion(pixel, uint4(680,1150,1080,1360), 80u, classification);
    RetraceRegion(pixel, uint4(1192,502,1328,835), 96u, classification);
}
#endif
