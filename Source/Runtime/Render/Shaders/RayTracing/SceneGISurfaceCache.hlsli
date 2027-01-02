#ifndef RVX_SCENE_GI_SURFACE_CACHE_HLSLI
#define RVX_SCENE_GI_SURFACE_CACHE_HLSLI

// Each table is written in exactly one submitted frame. Only an immutable,
// completed and presented predecessor may supply records. All payloads are
// bit-preserving triangle inputs, independent of barycentrics and light.
ByteAddressBuffer GISurfaceHistory : register(t18);
RWByteAddressBuffer GISurfaceWrite : register(u19);

static const uint RVX_SURFACE_TAG = 0x53464331u;
static const uint RVX_SURFACE_CAPACITY = 65536u;
static const uint RVX_SURFACE_STRIDE = 48u;
static const uint RVX_SURFACE_HEADER = 128u;
static const uint RVX_SURFACE_BYTES = RVX_SURFACE_HEADER + RVX_SURFACE_CAPACITY * RVX_SURFACE_STRIDE;
static const uint RVX_SURFACE_SOURCE = 1u;
static const uint RVX_SURFACE_FILL = 2u;
static const uint RVX_SURFACE_VERIFY = 3u;
static const uint RVX_SURFACE_REUSE = 4u;

struct RVXSurfaceTriangle
{
    uint3 indices;
    uint2 uv0;
    uint2 uv1;
    uint2 uv2;
};

bool RVXSurfaceReady()
{
    uint inputSize, outputSize;
    GISurfaceHistory.GetDimensions(inputSize);
    GISurfaceWrite.GetDimensions(outputSize);
    const uint mode = GISurfaceControl.y;
    const uint2 current = GIPointLightHeader.yz;
    const uint2 previous = GISurfaceStamp.zw;
    if (GISurfaceControl.x != RVX_SURFACE_TAG || mode < RVX_SURFACE_SOURCE || mode > RVX_SURFACE_REUSE ||
        GISurfaceControl.z != RVX_SURFACE_CAPACITY || GISurfaceControl.w != RVX_SURFACE_STRIDE ||
        all(GISurfaceStamp.xy == 0u) || all(current == 0u) || outputSize != RVX_SURFACE_BYTES)
        return false;
    if (all(previous == 0u)) return inputSize == RVX_SURFACE_HEADER;
    if (mode < RVX_SURFACE_VERIFY || inputSize != RVX_SURFACE_BYTES) return false;
    // A small positive age is legal even across a low-word wrap. Do not
    // truncate the upper word or admit a previous frame from the future.
    const uint low = current.x - previous.x;
    const uint borrow = current.x < previous.x ? 1u : 0u;
    if (low == 0u || low > 8u || current.y < previous.y || current.y - previous.y != borrow) return false;
    const uint4 start = GISurfaceHistory.Load4(0u);
    return all(start == uint4(RVX_SURFACE_TAG, mode, previous)) &&
           all(GISurfaceHistory.Load2(16u) == GISurfaceStamp.xy) &&
           all(GISurfaceHistory.Load2(32u) == GISurfaceControl.zw) &&
           all(GISurfaceHistory.Load2(72u) == 0u);
}

void RVXSurfaceBegin()
{
    GISurfaceWrite.Store4(0u, uint4(GISurfaceControl.xy, GIPointLightHeader.yz));
    GISurfaceWrite.Store4(16u, GISurfaceStamp);
    GISurfaceWrite.Store2(32u, GISurfaceControl.zw);
}

uint RVXSurfaceIndex(uint instanceId, uint primitiveId)
{
    uint h = instanceId * 0x9e3779b9u ^ primitiveId;
    h ^= h >> 16u;
    h *= 0x7feb352du;
    h ^= h >> 15u;
    h *= 0x846ca68bu;
    return (h ^ (h >> 16u)) & (RVX_SURFACE_CAPACITY - 1u);
}

void RVXSurfaceCount(uint address)
{
    const uint activeCount = WaveActiveCountBits(true);
    if (WaveIsFirstLane()) GISurfaceWrite.InterlockedAdd(address, activeCount);
}

bool RVXSurfaceProbe(uint instanceId, uint primitiveId, out RVXSurfaceTriangle previous)
{
    previous = (RVXSurfaceTriangle)0;
    RVXSurfaceCount(40u);
    if (all(GISurfaceStamp.zw == 0u)) return false;
    RVXSurfaceCount(44u);
    const uint at = RVX_SURFACE_HEADER + RVXSurfaceIndex(instanceId, primitiveId) * RVX_SURFACE_STRIDE;
    const uint4 a = GISurfaceHistory.Load4(at);
    if (any(a.xyz != uint3(RVX_SURFACE_TAG, instanceId, primitiveId))) return false;
    const uint4 b = GISurfaceHistory.Load4(at + 16u);
    const uint4 c = GISurfaceHistory.Load4(at + 32u);
    previous.indices = uint3(a.w, b.xy);
    previous.uv0 = b.zw;
    previous.uv1 = c.xy;
    previous.uv2 = c.zw;
    RVXSurfaceCount(48u);
    return true;
}

bool RVXSurfaceReuse(uint instanceId, uint primitiveId, bool found)
{
    return found && GISurfaceControl.y == RVX_SURFACE_REUSE &&
           ((RVXSurfaceIndex(instanceId, primitiveId) ^ GIPointLightHeader.y) & 3u) != 0u;
}

bool RVXSurfaceFinish(uint instanceId, uint primitiveId, bool found, RVXSurfaceTriangle previous,
                      RVXSurfaceTriangle chosen, bool reused)
{
    if (reused != RVXSurfaceReuse(instanceId, primitiveId, found))
    {
        RVXSurfaceCount(76u);
        return false;
    }
    if (reused)
        RVXSurfaceCount(60u);
    else if (found)
    {
        if (GISurfaceControl.y == RVX_SURFACE_REUSE) RVXSurfaceCount(64u);
        RVXSurfaceCount(68u);
        if (any(chosen.indices != previous.indices) || any(chosen.uv0 != previous.uv0) ||
            any(chosen.uv1 != previous.uv1) || any(chosen.uv2 != previous.uv2))
        {
            RVXSurfaceCount(72u);
            return false;
        }
    }
    if (GISurfaceControl.y == RVX_SURFACE_SOURCE) return true;
    const uint at = RVX_SURFACE_HEADER + RVXSurfaceIndex(instanceId, primitiveId) * RVX_SURFACE_STRIDE;
    uint prior;
    GISurfaceWrite.InterlockedCompareExchange(at, 0u, RVX_SURFACE_TAG, prior);
    if (prior == 0u)
    {
        // No consumer reads this generation before the exact fence completes.
        GISurfaceWrite.Store3(at + 4u, uint3(instanceId, primitiveId, chosen.indices.x));
        GISurfaceWrite.Store4(at + 16u, uint4(chosen.indices.yz, chosen.uv0));
        GISurfaceWrite.Store4(at + 32u, uint4(chosen.uv1, chosen.uv2));
        RVXSurfaceCount(52u);
    }
    else RVXSurfaceCount(56u);
    return true;
}

#endif
