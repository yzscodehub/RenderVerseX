#ifndef RVX_BAY_SWEEP_HLSLI
#define RVX_BAY_SWEEP_HLSLI

#include "BayLayout.hlsli"

// The cart is the only moving mesh in this fixed DXR study. Expand the
// union of both translated endpoint boxes by at least two millimeters.
// The CPU independently verifies containment of every cooked vertex.
void SweptBounds(out float3 lo, out float3 hi)
{
    const bool floorPanel = GIExtentSamplesSeed.z == 2;
    const float z = floorPanel ? -.55 : .60;
    lo = float3((floorPanel ? -2.65 : -3.05)-.639, -.002, z-.379);
    hi = float3((floorPanel ? -2.20 : -2.81)+.639,  .967, z+.379);
}

// Only a finite segment strictly separated from a slab can be safe.
// Include the origin-to-TMin interval. No extrapolation past the old hit.
bool TouchesSweep(float3 a, float3 b)
{
    if (!all(isfinite(a)) || !all(isfinite(b))) return true;
    float3 lo,hi;
    SweptBounds(lo,hi);
    const float3 d = b-a;
    float nearT = 0, farT = 1;
    [unroll] for (uint axis=0; axis<3; ++axis)
    {
        if (abs(d[axis]) < 1.e-6)
        {
            if (max(a[axis],b[axis]) < lo[axis] || min(a[axis],b[axis]) > hi[axis])
                return false;
        }
        else
        {
            const float t = (lo[axis]-a[axis])/d[axis];
            const float s = (hi[axis]-a[axis])/d[axis];
            nearT = max(nearT,min(t,s));
            farT = min(farT,max(t,s));
        }
    }
    return nearT <= farT+1.e-6;
}

void StoreSweepHeader()
{
    float3 lo,hi;
    SweptBounds(lo,hi);
    GIDiagnostics.Store(420,0x47323934u);
    GIDiagnostics.Store3(464,asuint(lo));
    GIDiagnostics.Store3(476,asuint(hi));
}

// Each updating lane integrates one 64-direction block. Count this exact
// block once, regardless of how many of its samples encounter the cart.
void StoreSweepBatch(uint primary, uint lamp, uint both)
{
    const uint2 id = DispatchRaysIndex().xy;
    const uint lane = (id.x + id.y*GIExtentSamplesSeed.x)/BAY_BLOCKS;
    uint unused;
    if (lane >= BAY_BATCH || BAY_BATCH > 32 || both > min(primary,lamp) ||
        primary + lamp - both > BAY_BLOCK_SPP)
    {
        GIDiagnostics.InterlockedAdd(4u,1u,unused);
        return;
    }
    if (primary) GIDiagnostics.InterlockedOr(424, 1u<<lane, unused);
    if (lamp) GIDiagnostics.InterlockedOr(428, 1u<<lane, unused);
    GIDiagnostics.InterlockedAdd(432,uint(primary>0),unused);
    GIDiagnostics.InterlockedAdd(436,uint(lamp>0),unused);
    GIDiagnostics.InterlockedAdd(440,uint(primary+lamp>0),unused);
    GIDiagnostics.InterlockedAdd(444,primary,unused);
    GIDiagnostics.InterlockedAdd(448,lamp,unused);
    GIDiagnostics.InterlockedAdd(452,both,unused);
    GIDiagnostics.InterlockedAdd(456,1u,unused);
}
#endif
