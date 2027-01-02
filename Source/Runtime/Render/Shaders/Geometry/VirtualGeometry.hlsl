// One visibility bit per mesh-local leaf, followed by stable block compaction.
// The two uint4 records preserve the 32-byte V6 layout on DXIL and SPIR-V.
struct Leaf
{
    uint4 minAndCount;
    uint4 maxAndPage;
};

cbuffer CullConstants : register(b0, space0)
{
    float4 RowX;
    float4 RowY;
    float4 RowZ;
    float4 RowW;
    float4 MagnitudeX;
    float4 MagnitudeY;
    float4 MagnitudeZ;
    float4 MagnitudeW;
    float4 TransformGuard;
};
StructuredBuffer<Leaf> Leaves : register(t1, space0);
RWStructuredBuffer<uint> Visible : register(u2, space0);

// Return -1 for definitely outside, 1 for definitely inside and 0 for a
// crossing or an uncertain result. 2^-18 covers roundoff in the combined
// matrix, the plane support, and the two raster dot products. Magnitudes
// include both transforms' terms before cancellation.
int Classify(float4 plane, float4 magnitude, float3 lo, float3 hi)
{
    float3 minCorner = float3(plane.x < 0 ? hi.x : lo.x,
                              plane.y < 0 ? hi.y : lo.y,
                              plane.z < 0 ? hi.z : lo.z);
    float3 maxCorner = float3(plane.x < 0 ? lo.x : hi.x,
                              plane.y < 0 ? lo.y : hi.y,
                              plane.z < 0 ? lo.z : hi.z);
    float low = dot(plane, float4(minCorner, 1.0));
    float high = dot(plane, float4(maxCorner, 1.0));
    float scale = dot(magnitude, float4(max(abs(lo), abs(hi)), 1.0));
    if (!all(isfinite(float3(low, high, scale))) || low > high)
        return 0;
    float tolerance = 1.0e-5 + 3.814697265625e-6 * scale;
    return high < -tolerance ? -1 : (low > tolerance ? 1 : 0);
}

bool KeepLeaf(float3 lo, float3 hi)
{
    if (any(lo > hi) || !all(isfinite(lo)) || !all(isfinite(hi)))
        return true;
    // Leave headroom for intermediate dot products and plane formation.
    // Even a finite final matrix can hide overflow in the world transform.
    float largestTermSum = dot(TransformGuard, float4(max(abs(lo), abs(hi)), 1.0));
    if (!isfinite(largestTermSum) || largestTermSum > 1.0e36)
        return true;
    // Both native clip volumes use 0 <= z <= w. Either endpoint may
    // represent the near plane. Never divide by w or trim a crossing box.
    int z0 = Classify(RowZ, MagnitudeZ, lo, hi);
    int z1 = Classify(RowW - RowZ, MagnitudeW + MagnitudeZ, lo, hi);
    if (z0 == 0 || z1 == 0)
        return true;
    if (z0 < 0 || z1 < 0)
        return false;

    float4 mx = MagnitudeW + MagnitudeX;
    float4 my = MagnitudeW + MagnitudeY;
    return Classify(RowW + RowX, mx, lo, hi) >= 0 &&
           Classify(RowW - RowX, mx, lo, hi) >= 0 &&
           Classify(RowW + RowY, my, lo, hi) >= 0 &&
           Classify(RowW - RowY, my, lo, hi) >= 0;
}

[numthreads(64, 1, 1)]
void CSCullLeaves(uint3 id : SV_DispatchThreadID)
{
    uint count, stride;
    Leaves.GetDimensions(count, stride);
    if (id.x >= count)
        return;
    Leaf leaf = Leaves[id.x];
    Visible[id.x] = KeepLeaf(asfloat(leaf.minAndCount.xyz), asfloat(leaf.maxAndPage.xyz)) ? 1u : 0u;
}

StructuredBuffer<uint4> Triangles : register(t3, space0);
StructuredBuffer<uint> Visibility : register(t4, space0);
RWStructuredBuffer<uint> Indices : register(u5, space0);
RWStructuredBuffer<uint> Arguments : register(u6, space0);

// Each lane handles two consecutive source faces. This keeps a 256-face
// command while requiring only 128 invocations per workgroup.
groupshared uint Prefix[128];

// A valid sum cannot exceed 256. One bad lookup makes the total larger
// than any valid sum without overflowing even if all 256 lookups fail.
static const uint InvalidLeaf = 512u;

uint LoadFace(uint ordinal, uint faceCount, uint leafCount, out uint3 corners)
{
    corners = 0u;
    if (ordinal >= faceCount)
        return 0u;
    uint4 source = Triangles[ordinal];
    [branch]
    if (source.w >= leafCount)
        return InvalidLeaf;
    uint bitValue = Visibility[source.w];
    if (bitValue > 1u)
        return InvalidLeaf;
    corners = source.xyz;
    return bitValue;
}

void WriteFace(uint ordinal, uint3 corners)
{
    uint dst = 3u * ordinal;
    Indices[dst] = corners.x;
    Indices[dst + 1u] = corners.y;
    Indices[dst + 2u] = corners.z;
}

[numthreads(128, 1, 1)]
void CSCompactTriangles(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint count, stride, leafCount, leafStride;
    Triangles.GetDimensions(count, stride);
    Visibility.GetDimensions(leafCount, leafStride);
    uint base = group.x * 256u;
    uint first = base + 2u * lane;
    uint3 left, right;
    uint a = LoadFace(first, count, leafCount, left);
    uint b = LoadFace(first + 1u, count, leafCount, right);
    Prefix[lane] = a + b;
    GroupMemoryBarrierWithGroupSync();
    [unroll]
    for (uint step = 1u; step < 128u; step *= 2u)
    {
        uint sum = Prefix[lane];
        if (lane >= step)
            sum += Prefix[lane - step];
        GroupMemoryBarrierWithGroupSync();
        Prefix[lane] = sum;
        GroupMemoryBarrierWithGroupSync();
    }
    bool valid = Prefix[127] <= 256u;
    uint kept = valid ? Prefix[127] : 0u;
    if (lane == 0u)
    {
        // An invalid block has all five words zero. A valid empty block
        // always keeps instanceCount=1 and its original base for readback.
        uint command = group.x * 5u;
        Arguments[command] = kept * 3u;
        Arguments[command + 1u] = valid ? 1u : 0u;
        Arguments[command + 2u] = valid ? base * 3u : 0u;
        Arguments[command + 3u] = 0u;
        Arguments[command + 4u] = 0u;
    }
    if (valid)
    {
        uint dst = base + Prefix[lane] - a - b;
        if (a != 0u)
            WriteFace(dst, left);
        if (b != 0u)
            WriteFace(dst + a, right);
    }
    // The suffix is disjoint from the compacted prefix. Invalid blocks
    // clear the entire in-bounds slice, including in the final short group.
    if (first >= base + kept && first < count)
        WriteFace(first, uint3(0u, 0u, 0u));
    if (first + 1u >= base + kept && first + 1u < count)
        WriteFace(first + 1u, uint3(0u, 0u, 0u));
}
