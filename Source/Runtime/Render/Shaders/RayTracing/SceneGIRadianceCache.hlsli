#ifndef RVX_SCENE_GI_RADIANCE_CACHE_HLSLI
#define RVX_SCENE_GI_RADIANCE_CACHE_HLSLI

// Only the completed predecessor may be sampled. The current table is an
// accumulator for independently traced, scene-linear incident radiance.
ByteAddressBuffer GIRadianceHistory : register(t18);
RWByteAddressBuffer GIRadianceWrite : register(u19);

static const uint RVX_RAD_TAG = 0x52444331u;
static const uint RVX_RAD_HEADER = 128u;
static const uint RVX_RAD_CAPACITY = 131072u;
static const uint RVX_RAD_STRIDE = 32u;
static const uint RVX_RAD_BYTES = RVX_RAD_HEADER + RVX_RAD_CAPACITY * RVX_RAD_STRIDE;
static const uint RVX_RAD_POISON = 0x80000000u;
static const uint RVX_RAD_LIMIT = 16384u;
static const uint RVX_RAD_MAX = 262143u;
static const float RVX_RAD_SCALE = 1024.0;
static const uint RVX_RAD_SOURCE = 1u;
static const uint RVX_RAD_FILL = 2u;
static const uint RVX_RAD_VERIFY = 3u;
static const uint RVX_RAD_REUSE = 4u;

struct RVXRadiancePath
{
    uint4 key;
    float3 estimate;
    bool found;
    bool reuse;
};

bool RVXRadianceReady()
{
    uint inputBytes, outputBytes;
    GIRadianceHistory.GetDimensions(inputBytes);
    GIRadianceWrite.GetDimensions(outputBytes);
    const uint mode = GIRadianceControl.y;
    const uint2 current = GIPointLightHeader.yz;
    const uint2 previous = GIRadianceStamp.zw;
    if (GIRadianceControl.x != RVX_RAD_TAG || mode < RVX_RAD_SOURCE || mode > RVX_RAD_REUSE ||
        GIRadianceControl.z != RVX_RAD_CAPACITY || GIRadianceControl.w != RVX_RAD_STRIDE ||
        all(GIRadianceStamp.xy == 0u) || all(current == 0u) || outputBytes != RVX_RAD_BYTES)
        return false;
    if (all(previous == 0u)) return inputBytes == RVX_RAD_HEADER;
    if (mode < RVX_RAD_VERIFY || inputBytes != RVX_RAD_BYTES) return false;
    const uint age = current.x - previous.x;
    const uint borrow = current.x < previous.x ? 1u : 0u;
    if (age == 0u || age > 8u || current.y < previous.y || current.y - previous.y != borrow) return false;
    return all(GIRadianceHistory.Load4(0u) == uint4(RVX_RAD_TAG, mode, previous)) &&
           all(GIRadianceHistory.Load2(16u) == GIRadianceStamp.xy) &&
           all(GIRadianceHistory.Load2(32u) == GIRadianceControl.zw) &&
           GIRadianceHistory.Load(100u) == 0u;
}

void RVXRadianceBegin()
{
    GIRadianceWrite.Store4(0u, uint4(GIRadianceControl.xy, GIPointLightHeader.yz));
    GIRadianceWrite.Store4(16u, GIRadianceStamp);
    GIRadianceWrite.Store2(32u, GIRadianceControl.zw);
}

// The hash chooses a slot only. Each of the four actual key words is
// nonzero, so concurrent writers can reserve the exact same prefix without
// waiting on another thread or seeing a partially initialized sample.
uint4 RVXRadianceKey(uint instanceId, uint primitiveId, bool front, float3 position, float3 normal)
{
    // Examine the input bits before arithmetic. A non-finite coordinate
    // must never be rounded into a valid cell by the backend.
    if (instanceId > 0xffffffu || primitiveId == 0xffffffffu ||
        any((asuint(position) & 0x7fffffffu) >= 0x7f800000u) ||
        any((asuint(normal) & 0x7fffffffu) >= 0x7f800000u)) return 0u;
    const float3 cell = floor(position * 4.0);
    const float norm = dot(abs(normal), float3(1, 1, 1));
    if (any(abs(cell) > 32767.0) || asuint(norm) >= 0x7f800000u || norm < 1.0e-6) return 0u;
    const uint3 xyz = uint3(cell + 32768.0);
    float2 oct = normal.xy / norm;
    if (normal.z < 0.0)
        oct = (1.0 - abs(oct.yx)) * float2(oct.x >= 0.0 ? 1 : -1, oct.y >= 0.0 ? 1 : -1);
    const uint2 n = uint2(round(saturate(oct * 0.5 + 0.5) * 63.0));
    return uint4((instanceId + 1u) | (front ? (1u << 25u) : 0u), primitiveId + 1u,
                 xyz.x | (xyz.y << 16u), xyz.z | (n.x << 16u) | (n.y << 22u));
}

uint RVXRadianceMix(uint value)
{
    value ^= value >> 16u;
    value *= 0x7feb352du;
    value ^= value >> 15u;
    value *= 0x846ca68bu;
    return value ^ (value >> 16u);
}

uint RVXRadianceIndex(uint4 key)
{
    const uint h = key.x * 0x85ebca6bu ^ key.y * 0xc2b2ae35u ^ key.z * 0x9e3779b9u ^ key.w;
    return RVXRadianceMix(h) & (RVX_RAD_CAPACITY - 1u);
}

bool RVXRadianceRefresh(uint directionSeed)
{
    return (RVXRadianceMix(directionSeed ^ RVXRadianceMix(GIPointLightHeader.y ^ 0x51c6faadu)) & 3u) == 0u;
}

void RVXRadianceCount(uint address)
{
    const uint n = WaveActiveCountBits(true);
    if (WaveIsFirstLane()) GIRadianceWrite.InterlockedAdd(address, n);
}

bool RVXRadianceInvalid()
{
    RVXRadianceCount(100u);
    return false;
}

bool RVXRadianceProbe(uint4 key, bool refresh, out RVXRadiancePath path)
{
    path = (RVXRadiancePath)0;
    if (any(key == 0u)) return RVXRadianceInvalid();
    path.key = key;
    RVXRadianceCount(40u);
    if (all(GIRadianceStamp.zw == 0u)) return true;
    RVXRadianceCount(44u);
    const uint at = RVX_RAD_HEADER + RVXRadianceIndex(key) * RVX_RAD_STRIDE;
    if (any(GIRadianceHistory.Load4(at) != key))
    {
        RVXRadianceCount(88u);
        return true;
    }
    const uint4 row = GIRadianceHistory.Load4(at + 16u);
    if ((row.x & RVX_RAD_POISON) != 0u)
    {
        RVXRadianceCount(96u);
        return true;
    }
    if (!row.x || row.x > RVX_RAD_LIMIT || any(row.yzw > row.x * RVX_RAD_MAX))
        return RVXRadianceInvalid();
    if (row.x < 4u)
    {
        RVXRadianceCount(92u);
        return true;
    }
    path.estimate = float3(row.yzw) / (float(row.x) * RVX_RAD_SCALE);
    path.found = true;
    RVXRadianceCount(48u);
    if (GIRadianceControl.y == RVX_RAD_REUSE)
    {
        path.reuse = !refresh;
        if (refresh) RVXRadianceCount(72u);
        else RVXRadianceCount(68u);
    }
    return true;
}

bool RVXRadianceFinish(RVXRadiancePath path, float3 incoming, uint tailSegments, bool complete)
{
    // Reusing an estimate must never make it another observation.
    if (any(path.key == 0u) || path.reuse || tailSegments == 0u ||
        any((asuint(incoming) & 0x7fffffffu) >= 0x7f800000u) ||
        any(incoming < 0.0)) return RVXRadianceInvalid();
    const uint segments = WaveActiveSum(tailSegments);
    if (WaveIsFirstLane()) GIRadianceWrite.InterlockedAdd(84u, segments);
    if (GIRadianceControl.y == RVX_RAD_SOURCE) return true;
    if (!complete)
    {
        if (path.found) return RVXRadianceInvalid();
        RVXRadianceCount(60u);
        return true;
    }
    if (path.found)
    {
        RVXRadianceCount(76u);
        const float3 peak = max(path.estimate, incoming);
        const float threshold = max(0.01, 0.1 * max(peak.r, max(peak.g, peak.b)));
        if (any(abs(path.estimate - incoming) > threshold)) RVXRadianceCount(80u);
    }

    const uint at = RVX_RAD_HEADER + RVXRadianceIndex(path.key) * RVX_RAD_STRIDE;
    uint prior;
    [unroll] for (uint i = 0u; i < 4u; ++i)
    {
        GIRadianceWrite.InterlockedCompareExchange(at + 4u * i, 0u, path.key[i], prior);
        if (prior != 0u && prior != path.key[i])
        {
            RVXRadianceCount(56u);
            return true;
        }
    }
    if (any(incoming > float(RVX_RAD_MAX) / RVX_RAD_SCALE))
    {
        GIRadianceWrite.InterlockedOr(at + 16u, RVX_RAD_POISON);
        RVXRadianceCount(64u);
        return true;
    }
    // At most 16384 accepted additions of 262143 per channel, strictly
    // below 2^32. A racing poison disqualifies the whole cell next frame.
    GIRadianceWrite.InterlockedAdd(at + 16u, 1u, prior);
    if (prior >= RVX_RAD_LIMIT)
    {
        GIRadianceWrite.InterlockedOr(at + 16u, RVX_RAD_POISON);
        RVXRadianceCount(64u);
        return true;
    }
    const uint3 rgb = uint3(round(incoming * RVX_RAD_SCALE));
    GIRadianceWrite.InterlockedAdd(at + 20u, rgb.r);
    GIRadianceWrite.InterlockedAdd(at + 24u, rgb.g);
    GIRadianceWrite.InterlockedAdd(at + 28u, rgb.b);
    RVXRadianceCount(52u);
    return true;
}

#endif
