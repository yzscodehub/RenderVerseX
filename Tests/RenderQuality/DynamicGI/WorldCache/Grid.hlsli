#if RVX_GI_SEPARATE_POINT
// Private layered GI experiment. Read only last frame's immutable table.
static const uint G5_BYTES = 262144u * 20u;
static const uint G5_BAD = 0x80000000u;
static const uint G5_LIMIT = 16384u;
static const uint G5_MAX = 262143u;
static const float G5_SCALE = 1024.0;

struct G5Context
{
    uint mode;
    uint previous;
    uint salt;
    uint refresh;
    uint eligible;
    uint probes;
    uint hits;
    uint stored;
    uint collisions;
    uint rejected;
    uint invalid;
    uint overflow;
};

struct G5Path
{
    uint key;
    float3 incoming;
    float3 weight;
};

bool G5Initialize(uint2 pixel, inout G5Context grid)
{
    uint bytes;
    GIDiagnostics.GetDimensions(bytes);
    if (bytes < 256u) return false;
    uint4 header = GIDiagnostics.Load4(72u);
    uint2 frames = GIDiagnostics.Load2(88u);
    grid.mode = header.y;
    grid.previous = header.z;
    if (header.x != 0x35585256u || grid.mode > 2u || grid.previous > 1u || header.w == 0u ||
        bytes != (grid.mode == 0u ? 256u : 256u + 2u * G5_BYTES) ||
        frames.x == 0u || frames.x != GIPointLightHeader.y ||
        (grid.previous == 0u ? frames.y != 0u :
         (grid.mode != 2u || frames.y == 0u || frames.y >= frames.x || frames.x - frames.y > 8u)))
        return false;
    // The count's high bit is reserved for poisoned entries. Bound the total
    // number of reservations, even if every path lands in the same cell.
    if (GIExtentSamplesSeed.z == 0u || GIExtentSamplesSeed.z > 16u ||
        GIExtentSamplesSeed.x > 0x7fffffffu / max(1u, GIExtentSamplesSeed.y) / max(1u, GIExtentSamplesSeed.z))
        return false;
    grid.salt = GIHash(header.w ^ GIHash(frames.x ^ 0x9d734921u));
    if (all(pixel == 0u))
        GIDiagnostics.Store4(128u, uint4(0x35494853u, grid.mode, grid.previous, frames.x));
    return true;
}

uint G5Key(float3 position, float3 normal)
{
    if (any(position < -16.0) || any(position >= 16.0)) return 0u;
    // Floor before adding the bias, to avoid rounding the topmost cell to 256.
    uint3 cell = uint3(floor(position * 8.0) + 128.0);
    float2 oct = normal.xy / dot(abs(normal), float3(1, 1, 1));
    if (normal.z < 0)
        oct = (1.0 - abs(oct.yx)) * float2(oct.x >= 0 ? 1 : -1, oct.y >= 0 ? 1 : -1);
    uint2 bin = uint2(round(saturate(oct * 0.5 + 0.5) * 15.0));
    return cell.x | (cell.y << 8u) | (cell.z << 16u) | (bin.x << 24u) | (bin.y << 28u);
}

uint G5Offset(uint key)
{
    return 256u + (GIHash(key) & 262143u) * 20u;
}

bool G5Probe(uint key, inout G5Context grid, inout bool valid, out float3 incoming)
{
    incoming = 0;
    [branch] if (grid.mode != 2u || grid.previous == 0u || grid.refresh != 0u)
        return false;
    ++grid.probes;
    uint address = G5Offset(key) + G5_BYTES;
    if (GIDiagnostics.Load(address) != key) return false;
    uint count = GIDiagnostics.Load(address + 4u);
    if ((count & G5_BAD) != 0u) return false;
    if (count == 0u || count > G5_LIMIT)
    {
        valid = GIInvalid(0x100000u);
        return false;
    }
    uint3 sums = GIDiagnostics.Load3(address + 8u);
    if (any(sums > count * G5_MAX))
    {
        valid = GIInvalid(0x100000u);
        return false;
    }
    if (count < 4u) return false;
    incoming = float3(sums) / (G5_SCALE * float(count));
    return true;
}

void G5Finish(G5Path tail, inout G5Context grid, inout bool valid)
{
    if (tail.key == 0u) return;
    if (!valid || !RVX_IsDiffuseGIRadiance(tail.incoming))
    {
        ++grid.invalid;
        valid = GIInvalid(0x100000u);
        return;
    }
    uint address = G5Offset(tail.key);
    uint prior;
    GIDiagnostics.InterlockedCompareExchange(address, 0u, tail.key, prior);
    if (prior != 0u && prior != tail.key)
    {
        ++grid.collisions;
        return;
    }
    if (any(tail.incoming > float(G5_MAX) / G5_SCALE))
    {
        GIDiagnostics.InterlockedOr(address + 4u, G5_BAD);
        ++grid.overflow;
        return;
    }
    // Only reservations 0..16383 may add. Even a racing poison cannot
    // increase this bound: 16384 * 262143 = 4294950912 < 2^32.
    GIDiagnostics.InterlockedAdd(address + 4u, 1u, prior);
    if (prior >= G5_LIMIT)
    {
        GIDiagnostics.InterlockedOr(address + 4u, G5_BAD);
        ++grid.overflow;
        return;
    }
    uint3 rgb = uint3(round(tail.incoming * G5_SCALE));
    GIDiagnostics.InterlockedAdd(address + 8u, rgb.x);
    GIDiagnostics.InterlockedAdd(address + 12u, rgb.y);
    GIDiagnostics.InterlockedAdd(address + 16u, rgb.z);
    ++grid.stored;
}

void G5Report(G5Context grid)
{
    uint4 a = WaveActiveSum(uint4(grid.eligible, grid.probes, grid.hits, grid.stored));
    uint4 b = WaveActiveSum(uint4(grid.collisions, grid.rejected, grid.invalid, grid.overflow));
    if (WaveIsFirstLane())
    {
        GIDiagnostics.InterlockedAdd(96u, a.x);
        GIDiagnostics.InterlockedAdd(100u, a.y);
        GIDiagnostics.InterlockedAdd(104u, a.z);
        GIDiagnostics.InterlockedAdd(108u, a.w);
        GIDiagnostics.InterlockedAdd(112u, b.x);
        GIDiagnostics.InterlockedAdd(116u, b.y);
        GIDiagnostics.InterlockedAdd(120u, b.z);
        GIDiagnostics.InterlockedAdd(124u, b.w);
    }
}
#endif
