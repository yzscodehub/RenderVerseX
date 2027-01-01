#if RVX_COAT_DIAGNOSTICS
uint2 HalfRecord(float4 v)
{
    uint4 q = f32tof16(v);
    return q.xz | (q.yw << 16u);
}

void RecordCoatProbe(uint2 pixel, float z, float tag, float residual, float route,
                     float4 guide, float3 baseline, float4 scene, CoatTap tap,
                     Estimate current, Reuse reuse, float4 history, float4 color,
                     bool clamped, RVXExposureState exposure)
{
    const int3 at = int3(pixel,0);
    const float4 raw = tap.raw;
    const bool active = raw.w != 0;
    uint bytes;
    Counters.GetDimensions(bytes);
    const bool sampleSite = bytes == 256u + 640u*360u*112u && all(Grid.xy==uint2(2560,1440)) &&
                            all((pixel&3u)==2u);
    if (sampleSite)
    {
        uint base = 256u+((pixel.y>>2u)*640u+(pixel.x>>2u))*112u;
        Counters.Store4(base,uint4(asuint(z),asuint(tag),asuint(residual),asuint(route)));
        Counters.Store2(base+16u,HalfRecord(guide));
        Counters.Store2(base+24u,uint2(Material.Load(at),reuse.previousMaterial));
        const uint proposals = ((Limits.w>>16u) & 1u) != 0u ? Counters.Load(base+36u) : 0u;
        Counters.Store2(base+32u,HalfRecord(float4(baseline,float(proposals))));
        Counters.Store2(base+40u,HalfRecord(scene));
        Counters.Store2(base+48u,HalfRecord(raw));
        Counters.Store2(base+56u,HalfRecord(float4(current.color,current.sigma)));
        Counters.Store2(base+64u,HalfRecord(reuse.prior));
        Counters.Store2(base+72u,HalfRecord(history));
        Counters.Store2(base+80u,HalfRecord(color));
        Counters.Store2(base+88u,HalfRecord(float4(reuse.previousHit,reuse.coverage,reuse.weight,current.localWeight)));
        Counters.Store4(base+96u,uint4(asuint(reuse.previousPixel),reuse.reason,asuint(reuse.weight)));
    }
    const uint4 a = WaveActiveSum(uint4(1u,sampleSite,active,clamped));
    const uint4 b = WaveActiveSum(uint4(reuse.reason==RVX_COLD,reuse.reason==RVX_OUTSIDE,
                                        reuse.reason==RVX_RECEIVER,reuse.reason==RVX_HIT));
    const uint3 c = WaveActiveSum(uint3(reuse.reason==RVX_CHANGE,reuse.reason==RVX_REUSE,reuse.reason==RVX_NO_RAY));
    if (WaveIsFirstLane())
    {
        Counters.InterlockedAdd(96u,a.x);
        Counters.InterlockedAdd(104u,a.y);
        Counters.InterlockedAdd(108u,a.z);
        Counters.InterlockedAdd(112u,a.w);
        Counters.InterlockedAdd(116u,b.x);
        Counters.InterlockedAdd(120u,b.y);
        Counters.InterlockedAdd(124u,b.z);
        Counters.InterlockedAdd(128u,b.w);
        Counters.InterlockedAdd(132u,c.x);
        Counters.InterlockedAdd(136u,c.y);
        Counters.InterlockedAdd(140u,c.z);
    }
    if (all(pixel==0))
    {
        Counters.Store4(144u,uint4(0x53504631u,Grid.z,Grid.w,Limits.z));
        Counters.Store4(160u,uint4(Limits.x,Limits.y,Limits.w,asuint(RVXExposureProducerScale(exposure))));
    }
}
#endif
