// A box without lighting, for the test of the module interface.

cbuffer MarkerConstants : register(b0, space0)
{
    float4x4 WorldViewProjection;
    float4 Color;
};

float4 VSMain(uint vertex : SV_VertexID) : SV_Position
{
    // Two triangles for each of the six sides.
    static const float2 Corners[6] = {{-1, -1}, {1, -1}, {1, 1}, {-1, -1}, {1, 1}, {-1, 1}};
    const uint side = vertex / 6;
    const float2 corner = Corners[vertex % 6] * 0.5f;
    const float depth = (side & 1) == 0 ? 0.5f : -0.5f;
    const float3 position = side < 2 ? float3(corner, depth)
                                     : side < 4 ? float3(depth, corner) : float3(corner.y, depth, corner.x);
    return mul(WorldViewProjection, float4(position, 1.0f));
}

float4 PSMain() : SV_Target0
{
    return Color;
}
