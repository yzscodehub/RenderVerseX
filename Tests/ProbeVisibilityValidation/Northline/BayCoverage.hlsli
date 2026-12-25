// The instrumented host puts a fixed receiver ID in the unused G1 spp
// slot. Sample counts are compile-time constants in this DXR experiment.
// All profiles retain 256 sites and eight 32-site updates. A narrow
// discontinuity can use more samples along its normal in the tangent plane.
#if defined(RVX_BAY_WIDE) || defined(RVX_BAY_GRAZING)
static const uint2 BAY_GRID = uint2(32,8);
#else
static const uint2 BAY_GRID = uint2(16,16);
#endif

struct BaySurface
{
    float3 normal;
    float2 radius;
    uint2 origin;
    uint2 extent;
};

BaySurface SelectedSurface()
{
    BaySurface s;
    const uint panel = GIExtentSamplesSeed.z;
    s.normal = panel == 1 ? float3(0,0,1) : float3(0,1,0);
    s.radius = panel == 1 ? float2(.24,.28) : panel == 2 ? float2(.23,.26) : float2(.12,.20);
    s.origin = panel == 1 ? uint2(400,136) : panel == 2 ? uint2(352,960) : uint2(112,1224);
    s.extent = panel == 1 ? uint2(160,192) : panel == 2 ? uint2(320,96) : uint2(240,128);
    return s;
}

float2 LocalBay(float3 p, BaySurface s)
{
    const float3 delta = p - BayCenterOuter.xyz;
    return s.normal.z > 0 ? delta.xy : delta.xz;
}

float3 BaySite(uint2 ij, BaySurface s)
{
    const float2 delta = (float2(ij) * (2.0/(BAY_GRID-1)) - 1.0) * s.radius;
    return BayCenterOuter.xyz + (s.normal.z > 0 ? float3(delta,0) : float3(delta.x,0,delta.y));
}

float3 WorldBay(uint2 pixel, float depth)
{
    const float2 uv = (pixel+0.5) / float2(GIExtentSamplesSeed.xy);
    const float4 world = mul(GIInverseViewProjection, float4(2*uv.x-1,1-2*uv.y,depth,1));
    return world.xyz / world.w;
}

float3 NormalBay(uint2 pixel)
{
    const float2 oct = GINormal.Load(int3(pixel,0)).xy * 2 - 1;
    float3 n = float3(oct,1-abs(oct.x)-abs(oct.y));
    if (n.z < 0) n.xy = (1-abs(n.yx))*float2(n.x>=0?1:-1,n.y>=0?1:-1);
    return normalize(n);
}

// Zero is reserved for an uninitialised or corrupt field entry. An
// occluded or off-plane site is a completed entry with no support.
// Project at this frame's exact camera jitter, including on warm reads.
uint SiteTag(float3 p, BaySurface s)
{
    const float4 wp = float4(p,1);
    const float w = dot(BayClipW,wp);
    if (w <= 0) return BAY_NO_SURFACE;
    const float2 uv = float2(dot(BayClipX,wp),dot(BayClipY,wp))/w * float2(.5,-.5)+.5;
    if (!all(uv >= 0) || !all(uv < 1)) return BAY_NO_SURFACE;
    const uint2 xy = uint2(uv * GIExtentSamplesSeed.xy);
    const float3 q = WorldBay(xy,GIDepth.Load(int3(xy,0)));
    if (GIReceiverResponse.Load(int3(xy,0)).a < .5 || dot(NormalBay(xy),s.normal) <= .995 ||
        !all(isfinite(q)) || abs(dot(q-p,s.normal)) > .001)
        return BAY_NO_SURFACE;
    const uint slot = BayMaterial.Load(int3(xy,0));
    return slot > 0 && slot < 0x40000000u ? slot+1 : BAY_NO_SURFACE;
}

#if defined(RVX_BAY_GRAZING)
// Cosine sampling assigns little probability to the shallow directions
// from a floor point to lit vertical surfaces. Use a uniform hemisphere
// on +Y only. Relative to density 1/(2*pi), the cosine kernel cos/pi
// requires weight 2*cos. The G1 reference and fallback stay unchanged.
float3 IntegrateFloor(float3 receiver, uint block, uint scramble, inout bool valid)
{
    BayStats stats = (BayStats)0;
    float3 sum = 0;
    [loop] for (uint i=0; i<BAY_BLOCK_SPP && valid; ++i)
    {
        const float2 xi = RVX_DiffuseGIPathSample(block*BAY_BLOCK_SPP+i,scramble,0);
        const float height = 1.0-xi.x;
        const float radius = sqrt(max(0,1.0-height*height));
        const float angle = 2.0*RVX_DIFFUSE_GI_PI*xi.y;
        const float3 wi = float3(-radius*cos(angle),height,radius*sin(angle));
        sum += (2.0*height) * BaySample(receiver,float3(0,1,0),wi,BAY_BASE_POWER,stats,valid);
    }
    AccumulateBayStats(160,stats);
    return sum / BAY_BLOCK_SPP;
}
#endif

void UpdateBaySite(uint index, BaySurface s, inout bool valid)
{
    const uint node = BayJob.x + index / BAY_BLOCKS;
    const float3 receiver = BaySite(uint2(node%BAY_GRID.x,node/BAY_GRID.x),s);
    const uint tag = SiteTag(receiver,s);
    float3 estimate = 0;
    if (tag != BAY_NO_SURFACE)
    {
        const uint scramble = GIHash(BayJob.w ^ (node*0x9e3779b9u) ^ 0x82516db9u);
#if defined(RVX_BAY_GRAZING)
        if (s.normal.y != 1) valid = GIInvalid(0x4000000u);
        estimate = IntegrateFloor(receiver,index%BAY_BLOCKS,scramble,valid);
#else
        estimate = IntegrateBay(receiver,s.normal,(index%BAY_BLOCKS)*BAY_BLOCK_SPP,
                                BAY_BLOCK_SPP,scramble,BAY_BASE_POWER,160,valid);
#endif
    }
    GIDiagnostics.Store4(BAY_PARTIAL + index*16,
        uint4(asuint(estimate),valid && RVX_IsDiffuseGIRadiance(estimate) ? tag : 0));
}

bool SampleBayField(float3 p, uint slot, BaySurface s, out float3 incoming, inout bool valid)
{
    incoming = 0;
    if (abs(dot(p-BayCenterOuter.xyz,s.normal)) > .001)
        return false;
    const float2 coord = saturate(LocalBay(p,s) / (2*s.radius) + .5) * (BAY_GRID - 1);
    const uint2 base = min(uint2(coord), BAY_GRID-2);
#if defined(RVX_BAY_GUARD)
    // A conservative static-scene control. Keep a one-site margin from
    // missing or mixed support, but do not mask the outer edge of the grid.
    [unroll] for (int t=0; t<2; ++t)
    {
        const int2 offsets[4] = {int2(t,-1),int2(t,2),int2(-1,t),int2(2,t)};
        [unroll] for (int k=0; k<4; ++k)
        {
            int2 q = int2(base)+offsets[k];
            if (any(q < 0) || any(q >= int2(BAY_GRID))) continue;
            const uint address = BAY_FIELD + 16*(q.x+BAY_GRID.x*q.y);
            if (GIDiagnostics.Load(address+12) != slot+1) return false;
        }
    }
#endif
    const float2 f = coord - base;
    float3 taps[4];
    [unroll] for (uint i=0; i<4; ++i)
    {
        const uint2 ij = base + uint2(i & 1, i >> 1);
        const uint4 raw = GIDiagnostics.Load4(BAY_FIELD + 16*(ij.x + BAY_GRID.x*ij.y));
        if (raw.w == 0 || !RVX_IsDiffuseGIRadiance(asfloat(raw.xyz)))
        {
            valid = GIInvalid(0x4000000u);
            return false;
        }
        if (raw.w != slot+1 || SiteTag(BaySite(ij,s),s) != slot+1)
            return false;
        taps[i] = asfloat(raw.xyz);
    }
    incoming = lerp(lerp(taps[0],taps[1],f.x),lerp(taps[2],taps[3],f.x),f.y)
               * (BayColorPower.w / BAY_BASE_POWER);
    return true;
}

bool IsBayReceiver(BaySurface s, float4 response, float3 pos, float3 n, float depth)
{
    return response.a >= .5 && depth > 0 && depth < 1 && dot(n,s.normal) > .995 &&
        all(abs(LocalBay(pos,s)) <= s.radius) && abs(dot(pos-BayCenterOuter.xyz,s.normal)) <= .004;
}

void ResolveBayCoverage(uint2 pixel, uint index, inout bool valid)
{
    const BaySurface s = SelectedSurface();
    if (index == 0)
    {
        GIDiagnostics.Store(224,GIExtentSamplesSeed.z);
#if defined(RVX_BAY_WIDE)
        GIDiagnostics.Store(416,1);
#elif defined(RVX_BAY_GUARD)
        GIDiagnostics.Store(416,2);
#elif defined(RVX_BAY_GRAZING)
        GIDiagnostics.Store(416,3);
#endif
        GIDiagnostics.Store2(236,s.origin);
        GIDiagnostics.Store2(244,s.extent);
#if defined(RVX_BAY_SPLIT)
        GIDiagnostics.Store(44,BAY_SLICES);
#else
        GIDiagnostics.Store(44,1);
#endif
    }
    if (index < BayJob.y * BAY_BLOCKS) UpdateBaySite(index,s,valid);

    // Count eligible receivers outside the readback window over the
    // entire dispatch, regardless of how the inner work is partitioned.
    const bool inWindow = all(pixel >= s.origin) && all(pixel < s.origin+s.extent);
    uint unused;
    if (!inWindow)
    {
        const float4 outside = GIReceiverResponse.Load(int3(pixel,0));
        if (outside.a >= .5)
        {
            const float z = GIDepth.Load(int3(pixel,0));
            if (IsBayReceiver(s,outside,WorldBay(pixel,z),NormalBay(pixel),z))
                GIDiagnostics.InterlockedAdd(220,1,unused);
        }
#if defined(RVX_BAY_SPLIT)
        GIOutput[pixel] = 0;
#else
        return;
#endif
    }

#if defined(RVX_BAY_SPLIT)
    if (index >= BAY_WINDOW_PIXELS * BAY_SLICES) return;
    const uint slice = index % BAY_SLICES;
    const uint localId = index / BAY_SLICES;
    pixel = s.origin + uint2(localId%s.extent.x,localId/s.extent.x);
    index = pixel.x + pixel.y*GIExtentSamplesSeed.x;
    // Only the first worker owns the output and per-pixel counters.
    if (!slice) GIOutput[pixel] = 0;
#else
    const uint localId = (pixel.y-s.origin.y)*s.extent.x + pixel.x-s.origin.x;
#endif
    const float4 response = GIReceiverResponse.Load(int3(pixel,0));
    const float depth = GIDepth.Load(int3(pixel,0));
    const float3 pos = WorldBay(pixel,depth);
    const float3 n = NormalBay(pixel);
    const bool inside = IsBayReceiver(s,response,pos,n,depth);
    const uint slot = BayMaterial.Load(int3(pixel,0));
    float3 incoming = 0;
    bool cached = false;
    if (inside)
    {
        if (!RVX_IsDiffuseGIReflectance(response.rgb) || slot == 0 || slot >= 0x40000000u)
            valid = GIInvalid(0x4000000u);
        if (BayJob.z == 1 && valid)
            cached = SampleBayField(pos,slot,s,incoming,valid);
        if (!cached && valid)
        {
#if defined(RVX_BAY_SPLIT)
            const uint count = BAY_REFERENCE_SPP / BAY_SLICES;
            uint sampleTick = BayMeta.w;
#if defined(RVX_BAY_BUDGET)
            if (sampleTick >= GIExtentSamplesSeed.w)
                sampleTick -= GIExtentSamplesSeed.w;
#endif
            const float3 part = IntegrateBay(pos,n,sampleTick*BAY_REFERENCE_SPP+slice*count,
                                            count,GIHash(index ^ BayJob.w),BayColorPower.w,128,valid);
            GIDiagnostics.Store4(BAY_SHARDS + (localId*BAY_SLICES+slice)*16,
                                 uint4(asuint(part),valid ? slice+1 : 0));
#else
            incoming = IntegrateBay(pos,n,BayMeta.w*BAY_REFERENCE_SPP,BAY_REFERENCE_SPP,
                                    GIHash(index ^ BayJob.w),BayColorPower.w,128,valid);
#endif
        }
        if (!RVX_IsDiffuseGIRadiance(incoming)) valid = GIInvalid(0x4000000u);
    }
#if defined(RVX_BAY_SPLIT)
    if (slice) return;
#endif
    if (inside)
    {
        GIDiagnostics.InterlockedAdd(32,1,unused);
        GIDiagnostics.InterlockedAdd(cached ? 228u : 232u,1,unused);
#if defined(RVX_BAY_SPLIT)
        if (cached)
#endif
        GIOutput[pixel] = float4(incoming * RVX_DIFFUSE_GI_PI *
                                 RVXExposureProducerScale(GIExposure[0]),1);
    }
    const uint addr = BAY_PIXELS + localId*64;
    const uint flags = (slot & 0x3fffffffu) | (inside ? 0x80000000u : 0) | (cached ? 0x40000000u : 0);
#if defined(RVX_BAY_BUDGET)
    // Only this receiver tag is consumed by the reduction shader.
    GIDiagnostics.Store(addr+12,flags);
#else
    GIDiagnostics.Store4(addr,uint4(asuint(pos),flags));
    GIDiagnostics.Store4(addr+16,asuint(float4(n,depth)));
    GIDiagnostics.Store4(addr+32,asuint(response));
    GIDiagnostics.Store4(addr+48,asuint(float4(incoming * response.rgb,0)));
#endif
}
