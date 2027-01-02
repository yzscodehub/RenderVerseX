// Included by the private, unlayered GI demand variant only.
static const uint SURFACE_DEMAND_MAGIC = 0x31443447u;
static const uint SURFACE_DEMAND_HEADER = 64u;
static const uint SURFACE_DEMAND_STRIDE = 112u;
static const uint SURFACE_DEMAND_MASK = 2047u;
static const uint SURFACE_DEMAND_GRID = 64u;

struct SurfaceFootprint
{
    uint textureIndex;
    uint width;
    uint height;
    uint flags;
    uint4 taps;
    float2 fraction;
    float2 uv;
    float4 value;
};

void SurfaceDemandHeader()
{
    uint bytes;
    GIDiagnostics.GetDimensions(bytes);
    if (bytes > SURFACE_DEMAND_HEADER)
    {
        GIDiagnostics.Store(48, SURFACE_DEMAND_MAGIC);
        GIDiagnostics.Store(60, GIExtentSamplesSeed.w);
    }
}

void SurfaceDemandRecord(uint stage, float3 bary, float3 normal, bool transmissive,
                         uint flags, SurfaceFootprint footprint)
{
    uint bytes;
    GIDiagnostics.GetDimensions(bytes);
    if (bytes <= SURFACE_DEMAND_HEADER + 4u) return;
    if (GIDiagnostics.Load(bytes - 4u) != 1u) return;
    uint instance = InstanceID();
    uint primitive = PrimitiveIndex();
    uint2 bucket = min(uint2(saturate(bary.yz) * SURFACE_DEMAND_GRID), SURFACE_DEMAND_GRID - 1);
    uint hash = GIHash(GIHash(instance) ^ GIHash(primitive ^ 0x9e3779b9u) ^
                       GIHash((bucket.x | (bucket.y << 8)) ^ 0x76151f25u));
    // Select the surface cell, independent of frame, ray and stage. Keep all
    // events for each selected key until capacity is reached.
    if ((hash & SURFACE_DEMAND_MASK) != 0u) return;
    uint index;
    GIDiagnostics.InterlockedAdd(52, 1u, index);
    if (index >= (bytes - SURFACE_DEMAND_HEADER - 4u) / SURFACE_DEMAND_STRIDE)
    {
        uint ignored;
        GIDiagnostics.InterlockedAdd(56, 1u, ignored);
        return;
    }
    uint address = SURFACE_DEMAND_HEADER + SURFACE_DEMAND_STRIDE * index;
    uint2 pixel = DispatchRaysIndex().xy;
    GIDiagnostics.Store4(address, uint4(instance, primitive, stage, pixel.x | (pixel.y << 16)));
    GIDiagnostics.Store4(address + 16, uint4(flags, transmissive ? 1u : 0u, asuint(bary.yz)));
    GIDiagnostics.Store4(address + 32, uint4(footprint.textureIndex, footprint.width, footprint.height, footprint.flags));
    GIDiagnostics.Store4(address + 48, footprint.taps);
    GIDiagnostics.Store4(address + 64, uint4(asuint(footprint.fraction), asuint(footprint.uv)));
    GIDiagnostics.Store4(address + 80, asuint(footprint.value));
    GIDiagnostics.Store4(address + 96, uint4(asuint(normal), bucket.x | (bucket.y << 8)));
}
