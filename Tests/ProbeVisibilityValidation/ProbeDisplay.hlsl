// Draw the resolved 17x17 receiver patch on the qualification swap chain.
StructuredBuffer<float4> ProbeResolved : register(t0);

static const uint RVX_PATCH_SIZE = 17;

struct VertexOutput
{
    float4 position : SV_Position;
    float2 uv : TEXCOORD0;
};

VertexOutput ProbeDisplayVS(uint vertexId : SV_VertexID)
{
    VertexOutput output;
    output.uv = float2(vertexId == 1 ? 2.0 : 0.0, vertexId == 2 ? 2.0 : 0.0);
    output.position = float4(output.uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return output;
}

float4 ProbeDisplayPS(VertexOutput input) : SV_Target0
{
    const uint2 cell = min(uint2(saturate(input.uv) * RVX_PATCH_SIZE), RVX_PATCH_SIZE - 1);
    const float4 value = ProbeResolved[cell.x * RVX_PATCH_SIZE + cell.y];
    const float intensity = saturate(value.x * 8.0);
    const float3 color = value.z > 0.0
        ? intensity * float3(1.0, 0.45, 0.08)
        : float3(intensity, intensity, intensity);
    return float4(color, 1.0);
}
