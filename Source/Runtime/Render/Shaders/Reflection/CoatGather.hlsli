float CoatY(float3 rgb)
{
    return dot(rgb, float3(0.2126, 0.7152, 0.0722));
}

float CoatDepth(float z, float4 projection)
{
    float d = z * projection.z - projection.x;
    return abs(d) > 1.e-9 ? abs((projection.y - z * projection.w) / d) : 0;
}

float3 CoatNormal(float2 oct)
{
    const float2 xy = oct * 2.0 - 1.0;
    float3 n = float3(xy, 1.0 - abs(xy.x) - abs(xy.y));
    if (n.z < 0) n.xy = (1.0 - abs(xy.yx)) * float2(xy.x >= 0 ? 1 : -1, xy.y >= 0 ? 1 : -1);
    return normalize(n);
}

uint CoatPackGuide(float4 g)
{
    uint4 q = uint4(round(saturate(g) * 255));
    return q.x | (q.y << 8u) | (q.z << 16u) | (q.w << 24u);
}

float4 CoatUnpackGuide(uint value)
{
    return float4(uint4(value, value >> 8u, value >> 16u, value >> 24u) & 255u) / 255.0;
}

struct CoatTap
{
    float4 raw;
    float3 normal;
    float roughness;
    float depth;
    float strength;
    uint material;
};

// The 8x8 block and 2-pixel apron are loaded exactly once. No in-place
// filtering, including when a tap would have been out of bounds.
groupshared CoatTap Tile[144];

CoatTap LoadCoat(int2 pos)
{
    CoatTap tap = (CoatTap)0;
    if (any(pos < 0) || any(pos >= int2(Grid.xy))) return tap;
    int3 at = int3(pos, 0);
    tap.raw = Raw.Load(at);
    if (tap.raw.w == 0) return tap;
    const float4 guide = Guide.Load(at);
    tap.depth = CoatDepth(DeviceDepth.Load(at), Depth);
    tap.material = Material.Load(at);
    tap.normal = CoatNormal(guide.xy);
    tap.roughness = guide.z;
    tap.strength = -Response.Load(at).a;
    return tap;
}

bool SameCoat(CoatTap a, CoatTap b, float depthTolerance)
{
    return b.raw.w != 0 && b.material == a.material && b.depth > 0.0 &&
           abs(a.depth - b.depth) <= depthTolerance &&
           abs(a.roughness - b.roughness) <= 0.055 && abs(a.strength-b.strength) <= 0.006 &&
           dot(a.normal,b.normal) > lerp(0.999,0.965,saturate(a.roughness*2.0));
}

bool CompatibleHit(float a, float b, float roughness)
{
    if (a == 0 || b == 0 || a == -RVX_SKY || b == -RVX_SKY) return false;
    if (a == RVX_SKY || b == RVX_SKY) return a == b;
    if ((a < 0) != (b < 0)) return false;
    const float nearHit = min(abs(a),abs(b));
    // Very rough lobes see a distribution of distances. Distance is a
    // hard boundary only for narrow lobes and large discontinuities.
    return abs(a-b) < 0.035 + nearHit * (0.08 + 3.5 * roughness * roughness);
}

struct Estimate
{
    float3 color;
    float sigma;
    float localWeight;
};

Estimate GatherCoat(uint tile, CoatTap center)
{
    float3 sum = center.raw.rgb;
    float centerY = CoatY(sum);
    float second = centerY * centerY;
    float weight = 1.0;
    const bool spatial = (Grid.z & 1u) != 0;
    const float radius = lerp(0.34, 1.17, smoothstep(0.045,0.35,center.roughness));
    const float falloff = -0.72134752 / (radius * radius);
    [loop] for (int y=-2; y<=2; ++y)
    {
        [unroll] for (int x=-2; x<=2; ++x)
        {
            const int r2 = x*x + y*y;
            if (!r2 || r2 > 5) continue;
            const CoatTap other = Tile[int(tile)+y*12+x];
            if (!SameCoat(center,other,0.003 + 0.009*center.depth*sqrt(float(r2)))) continue;
            const float angular = saturate(dot(center.normal,other.normal));
            const bool hit = CompatibleHit(center.raw.w,other.raw.w,center.roughness);
            // Keep valid zero contributions in the kernel. A proposal that
            // missed a light is part of the estimator even in a dark patch.
            const float affinity = hit ? 1.0 : smoothstep(0.06,0.32,center.roughness)*0.80;
            const float wi = affinity * exp2(float(r2)*falloff - (1.0-angular)*80.0);
            float l = CoatY(other.raw.rgb);
            sum += other.raw.rgb * wi;
            second += (l*l) * wi;
            weight += wi;
        }
    }
    const float3 average = sum / weight;
    const float mean = CoatY(average);
    Estimate result;
    result.color = spatial ? average : center.raw.rgb;
    result.sigma = sqrt(max(0,second/weight - mean*mean));
    result.localWeight = spatial ? weight : 1.0;
    return result;
}
