// One diffuse bounce from the actual Bay inspection spot. The camera and
// grid use independent digital scrambles. Store incoming / pi-equivalent
// cosine averages, independent of exposure and receiver albedo.
#include "Spot.hlsli"
#include "BayLayout.hlsli"

void AccumulateBayStats(uint address, BayStats stats)
{
    uint old;
    GIDiagnostics.InterlockedAdd(address, stats.primary, old);
    GIDiagnostics.InterlockedAdd(address+4, stats.shadow, old);
    GIDiagnostics.InterlockedAdd(address+8, stats.blocked, old);
    GIDiagnostics.InterlockedAdd(address+12, stats.unsupported, old);
    GIDiagnostics.InterlockedAdd(address+16, stats.lit, old);
    GIDiagnostics.InterlockedAdd(address+20, stats.missed, old);
    GIDiagnostics.InterlockedAdd(address+24, stats.coat, old);
    GIDiagnostics.InterlockedAdd(address+28, stats.transmission, old);
    GIDiagnostics.InterlockedAdd(0u, stats.primary + stats.shadow, old);
    GIDiagnostics.InterlockedAdd(8u, stats.primary - stats.missed, old);
}

float3 IntegrateBay(float3 receiver, float3 normal, uint first, uint count,
                    uint seed, float power, uint address, inout bool valid)
{
    if (power == 0) return 0;
    BayStats stats = (BayStats)0;
#if defined(RVX_BAY_LAYERS)
    stats.collect = true;
#elif defined(RVX_BAY_SWEEP)
    stats.watch = address == 160;
#endif
    float3 sum = 0;
    [loop] for (uint sampleIndex = 0; sampleIndex < count && valid; ++sampleIndex)
    {
        const float3 wi = RVX_ProgressiveDiffuseGIDirection(normal, first+sampleIndex, seed, 0u);
        sum += BaySample(receiver, normal, wi, power, stats, valid);
    }
#if defined(RVX_BAY_SWEEP)
    if (stats.watch) StoreSweepBatch(stats.affectedPrimary,stats.affectedLamp,stats.affectedBoth);
#endif
    AccumulateBayStats(address, stats);
    return sum / float(count);
}

// Calibration segments are independent of the integration counters.
#if defined(RVX_BAY_CART)
#include "BayCartRay.hlsli"
#else
void BayWitness(uint lane, inout bool valid)
{
    const float3 floorPoint = lane == 0 ? float3(-1.4, 0.0, 0.2) : float3(0, 0, -2.18);
    // Both witnesses keep the original unobstructed and blocked wall-to-floor segments.
    const float3 origin = float3(-.75,1.9,-4.8745) + float3(0, 0, GIEnvironmentAndBias.y);
    GIPayload hit = GITrace(origin, normalize(floorPoint-origin));
    if (!hit.valid || hit.hit != GI_DIFFUSE)
    {
        valid = GIInvalid(0x4000000u);
        return;
    }
    BayStats stats = (BayStats)0;
    float3 incoming = BayIncident(hit.position, hit.normal, hit.transport, BayColorPower.w, stats, valid);
    const uint addr = 256 + lane * 80;
    GIDiagnostics.Store4(addr, asuint(float4(hit.position, 1)));
    GIDiagnostics.Store4(addr+16, asuint(float4(hit.normal, 0)));
    GIDiagnostics.Store4(addr+32, asuint(float4(hit.transport, 0)));
    GIDiagnostics.Store4(addr+48, asuint(float4(incoming, 0)));
    GIDiagnostics.Store4(addr+64, uint4(stats.shadow, stats.blocked, stats.unsupported, stats.lit));
}

#endif
#if defined(RVX_BAY_COVERAGE)
#include "BayCoverage.hlsli"
#else
float3 ReadBay(float3 pos, inout bool valid)
{
    float2 uv = saturate((pos.xy - BayCenterOuter.xy) / (2 * BAY_HALF) + 0.5);
    float2 p = uv * (BAY_SIDE - 1);
    uint2 ij = min(uint2(p), BAY_SIDE - 2);
    float2 fraction = p - ij;
    uint offset = BAY_FIELD + 16 * (ij.x + BAY_SIDE * ij.y);
    const uint stride = BAY_SIDE * 16;
    float4 a = asfloat(GIDiagnostics.Load4(offset));
    float4 b = asfloat(GIDiagnostics.Load4(offset + 16));
    float4 c = asfloat(GIDiagnostics.Load4(offset + stride));
    float4 d = asfloat(GIDiagnostics.Load4(offset + stride + 16));
    if (any(float4(a.w,b.w,c.w,d.w) != 1) ||
        !RVX_IsDiffuseGIRadiance(a.xyz) || !RVX_IsDiffuseGIRadiance(b.xyz) ||
        !RVX_IsDiffuseGIRadiance(c.xyz) || !RVX_IsDiffuseGIRadiance(d.xyz))
    {
        valid = GIInvalid(0x4000000u);
        return 0;
    }
    return lerp(lerp(a.xyz,b.xyz,fraction.x),lerp(c.xyz,d.xyz,fraction.x),fraction.y)
        * (BayColorPower.w / BAY_BASE_POWER);
}

#endif

[shader("raygeneration")]
void DiffuseGIRayGen()
{
    const uint2 pixel = DispatchRaysIndex().xy;
    const uint index = pixel.x + pixel.y * GIExtentSamplesSeed.x;
    uint bytes;
    GIDiagnostics.GetDimensions(bytes);
#if !defined(RVX_BAY_SPLIT)
    GIOutput[pixel] = 0;
#endif
    if (bytes != BAY_BYTES || any(GIExtentSamplesSeed.xy != uint2(2560,1440)) ||
        BayJob.y > BAY_BATCH || BayJob.x + BayJob.y > BAY_SITES ||
        BayJob.z > 3 || BayMeta.x == 0)
    {
        if (index==0) GIInvalid(0x4000000u);
        return;
    }
    // BayJob = first, count, path (0 reference / 1 ready / 2 warm-up / 3 no-add), seed.
    // BayMeta = physical sequence low/high, generation, simulation tick.
    bool valid = true;
#if defined(RVX_BAY_LAYERS)
    uint count, stride;
    GIMaterials.GetDimensions(count,stride);
    // Layer witnesses reuse the inactive G1 field. Cache writes are forbidden.
    if (count != 160 || stride != 288 || any(BayJob.xyz != 0))
    {
        if (index == 0) GIInvalid(0x4000000u);
        return;
    }
    if (index < 12) LayerWitness(index,valid);
    if (index == 0)
    {
        GIDiagnostics.Store(416,0x47323934u); // sampled-alpha audit, revision 2
#if defined(RVX_BAY_SINGLE_LAYER)
        GIDiagnostics.Store(420,1u);
#elif defined(RVX_BAY_OPACITY)
        GIDiagnostics.Store(420,2u);
#endif
    }
#endif
    if (index == 0)
    {
#if defined(RVX_BAY_SWEEP)
        StoreSweepHeader();
#endif
        GIDiagnostics.Store4(48, BayMeta);
        GIDiagnostics.Store4(64, BayJob);
        GIDiagnostics.Store4(80, asuint(BayPositionRange));
        GIDiagnostics.Store4(96, asuint(BayColorPower));
        GIDiagnostics.Store4(112, asuint(BayAxisInner));
        GIDiagnostics.Store4(192, asuint(BayCenterOuter));
#if defined(RVX_BAY_COVERAGE)
        GIDiagnostics.Store(208, 0x47323931u);
#else
        GIDiagnostics.Store(208, 0x42323831u);
#endif
        GIDiagnostics.Store(212, asuint(RVXExposureProducerScale(GIExposure[0])));
    }
#if defined(RVX_BAY_BUDGET)
    // Keep the actual integrator, omit only the four calibration rays.
#elif defined(RVX_BAY_CART)
    if (index == 0) BayCartWitness(valid);
#else
    if (index < 2 && (BayJob.z == 0 || BayJob.z == 3) && BayColorPower.w > 0)
        BayWitness(index, valid);
#endif

#if defined(RVX_BAY_COVERAGE)
    ResolveBayCoverage(pixel,index,valid);
#else
    if (index < BayJob.y * BAY_BLOCKS)
    {
        const uint node = BayJob.x + index / BAY_BLOCKS;
        float2 grid = float2(node % BAY_SIDE, node / BAY_SIDE) / (BAY_SIDE-1);
        float3 receiver = BayCenterOuter.xyz + float3((grid*2-1)*BAY_HALF, 0);
        const uint scramble = GIHash(BayJob.w ^ (node*0x9e3779b9u) ^ 0x82516db9u);
        float3 estimate = IntegrateBay(receiver, float3(0,0,1),
            (index % BAY_BLOCKS)*BAY_BLOCK_SPP, BAY_BLOCK_SPP, scramble,
            BAY_BASE_POWER, 160, valid);
        GIDiagnostics.Store4(BAY_PARTIAL + index*16,
            asuint(float4(estimate,valid && RVX_IsDiffuseGIRadiance(estimate) ? 1 : 0)));
    }

    if (all(pixel >= BAY_MIN) && all(pixel < BAY_MIN+BAY_EXTENT))
    {
        const float4 response = GIReceiverResponse.Load(int3(pixel,0));
        const float depth = GIDepth.Load(int3(pixel,0));
        float2 uv = (pixel+0.5)/float2(GIExtentSamplesSeed.xy);
        float4 world = mul(GIInverseViewProjection,float4(2*uv.x-1,1-2*uv.y,depth,1));
        float3 pos = world.xyz / world.w;
        float2 oct = GINormal.Load(int3(pixel,0)).xy * 2 - 1;
        float3 n = float3(oct,1-abs(oct.x)-abs(oct.y));
        if (n.z<0) n.xy = (1-abs(n.yx))*float2(n.x>=0?1:-1,n.y>=0?1:-1);
        n = normalize(n);
        const uint addr = BAY_PIXELS + ((pixel.y-BAY_MIN.y)*BAY_EXTENT.x + pixel.x-BAY_MIN.x)*64;
        const float3 delta = abs(pos - BayCenterOuter.xyz);
        const bool inside = response.a >= 0.5 && n.z > 0.995 &&
            all(delta.xy <= BAY_HALF) && delta.z <= 0.004;
        float3 incoming = 0;
        if (inside)
        {
            if (!RVX_IsDiffuseGIReflectance(response.rgb)) valid = GIInvalid(0x4000000u);
            if (BayJob.z == 1)
                incoming = ReadBay(pos, valid);
            else
                incoming = IntegrateBay(pos, n, BayMeta.w * BAY_REFERENCE_SPP, BAY_REFERENCE_SPP,
                    GIHash(index ^ BayJob.w), BayColorPower.w, 128, valid);
            if (!RVX_IsDiffuseGIRadiance(incoming)) valid = GIInvalid(0x4000000u);
            uint unused;
            GIDiagnostics.InterlockedAdd(32u,1,unused);
            GIOutput[pixel] = float4(incoming * RVX_DIFFUSE_GI_PI *
                                     RVXExposureProducerScale(GIExposure[0]),1);
        }
        GIDiagnostics.Store4(addr, asuint(float4(pos,inside ? 1 : 0)));
        GIDiagnostics.Store4(addr+16, asuint(float4(n,depth)));
        GIDiagnostics.Store4(addr+32, asuint(response));
        GIDiagnostics.Store4(addr+48, asuint(float4(incoming * response.rgb,0)));
    }
#endif
    if (!valid)
    {
        uint unused;
        GIDiagnostics.InterlockedAdd(4,1,unused);
    }
}
