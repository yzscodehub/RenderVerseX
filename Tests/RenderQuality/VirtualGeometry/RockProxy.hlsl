RaytracingAccelerationStructure Scene : register(t0);

struct Ray
{
    float4 originAndMin;
    float4 directionAndMax;
};

struct Hit
{
    float distance;
    uint instance;
    uint primitive;
    uint valid;
};

struct Result
{
    Hit hit;
    uint cut;
    uint ray;
    uint2 reserved;
};

RWStructuredBuffer<Result> Output : register(u1);
cbuffer Replay : register(b2)
{
    uint4 Context;
};
StructuredBuffer<Ray> Rays : register(t3);

[shader("raygeneration")]
void TraceSegment()
{
    const uint index = DispatchRaysIndex().x;
    const Ray input = Rays[index];
    RayDesc ray;
    ray.Origin = input.originAndMin.xyz;
    ray.TMin = input.originAndMin.w;
    ray.Direction = input.directionAndMax.xyz;
    ray.TMax = input.directionAndMax.w;
    Hit hit;
    hit.distance = -1.0f;
    hit.instance = 0xffffffffu;
    hit.primitive = 0xffffffffu;
    hit.valid = 0u;
    TraceRay(Scene, RAY_FLAG_FORCE_OPAQUE, 0xffu, 0u, 1u, 0u, ray, hit);

    Result result;
    result.hit = hit;
    result.cut = Context.x;
    result.ray = index;
    result.reserved = uint2(0x52565852u, 0u);
    Output[index] = result;
}

[shader("closesthit")]
void RecordHit(inout Hit hit, BuiltInTriangleIntersectionAttributes attributes)
{
    hit.distance = RayTCurrent();
    hit.instance = InstanceID();
    hit.primitive = PrimitiveIndex();
    hit.valid = 1u;
}

[shader("miss")]
void RecordMiss(inout Hit hit)
{
    hit.valid = 0u;
}
