// Test-only V2 page records: original mesh-local face ordinal, then three
// original R32 indices. Not the V6 shader's source-ordered uint4 stream.
StructuredBuffer<uint4> Page0 : register(t0);
StructuredBuffer<uint4> Page1 : register(t1);
RWStructuredBuffer<uint> Restored : register(u2);

[numthreads(64, 1, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID)
{
    // This fixture is specific to the two 6400-face Gorge ridges. CPU
    // admission proves one and only one writer for every destination face.
    uint i = tid.x;
    if (i >= 6400u)
        return;
    uint4 record;
    [branch] if (i < 4096u)
        record = Page0[i];
    else
        record = Page1[i - 4096u];
    if (record.x >= 6400u || any(record.yzw >= 3333u))
        return;
    uint dst = record.x * 3u;
    Restored[dst] = record.y;
    Restored[dst + 1u] = record.z;
    Restored[dst + 2u] = record.w;
    // Diagnostic suffix, outside the draw range. Proves which packed record
    // wrote each source face even if both ridges share identical L0 topology.
    Restored[19200u + record.x] = i + 1u;
}
