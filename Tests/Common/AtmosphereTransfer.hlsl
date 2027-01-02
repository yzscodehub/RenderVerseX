// Private numerical fixture. This is not a production sky shader or LUT.
// Each group solves one spectral band. Lane zero is the bottom of the slab.
// Directions point along photon travel, positive mu towards the ground.
struct AtmosphereInput
{
    float4 coefficients; // Rayleigh, Mie scattering, Mie absorption, ozone absorption (1/m)
    float4 heights;      // Rayleigh, Mie, ozone center and ozone half width (m)
    float4 geometry;     // radius, thickness (m), incident cosine, Mie g
};

struct LayerState
{
    float4 optical; // three vertical optical depths, then total depth above the cell
    float4 down;
    float4 up;
    float4 flux;    // absorbed, escaped to space, reached ground, intercepted
    uint4 stamp;
};

StructuredBuffer<AtmosphereInput> Inputs : register(t0);
StructuredBuffer<LayerState> Previous : register(t1);
RWStructuredBuffer<LayerState> Result : register(u2);

static const uint RVX_LAYERS = 32;
static const float4 RVX_MU = float4(0.1834346425, 0.5255324099, 0.7966664774, 0.9602898565);
static const float4 RVX_WEIGHT = float4(0.3626837834, 0.3137066459, 0.2223810345, 0.1012285363);
groupshared LayerState Prior[RVX_LAYERS];

// Integrated density above z, truncated at the top of the test atmosphere.
float OzoneAbove(float z, float center, float width)
{
    float t = clamp((z - center) / width, -1.0, 1.0);
    return width * (t < 0.0 ? 1.0 - 0.5 * (1.0 + t) * (1.0 + t)
                            : 0.5 * (1.0 - t) * (1.0 - t));
}

float3 OpticalAbove(AtmosphereInput spec, float z)
{
    float top = spec.geometry.y;
    float2 h = spec.heights.xy;
    float2 exponential = h * (exp(-z / h) - exp(-top / h));
    float ozone = OzoneAbove(z, spec.heights.z, spec.heights.w)
                - OzoneAbove(top, spec.heights.z, spec.heights.w);
    return float3(exponential * spec.coefficients.xy,
                  exponential.y * spec.coefficients.z + ozone * spec.coefficients.w);
}

float SumDepth(float3 optical)
{
    return optical.x + optical.y + optical.z;
}

// Separate curved sun path. Rationalize both differences of nearly equal radii.
// Squared distance spacing resolves the low aerosol scale height near the surface.
float4 DirectBeam(AtmosphereInput spec)
{
    float r = spec.geometry.x;
    float h = spec.geometry.y;
    float mu = spec.geometry.z;
    float b = r * mu;
    float c = h * (2.0 * r + h);
    float path = c / (sqrt(b * b + c) + b);
    float tau = 0.0;
    const uint steps = 1024;
    [loop] for (uint i = 0; i < steps; ++i)
    {
        float u = (float(i) + 0.5) / float(steps);
        float s = path * u * u;
        float delta = s * (s + 2.0 * b);
        float z = delta / (sqrt(r * r + delta) + r);
        float2 density = exp(-z / spec.heights.xy);
        float ozone = saturate(1.0 - abs(z - spec.heights.z) / spec.heights.w);
        float extinction = dot(float4(density, density.y, ozone), spec.coefficients);
        tau += extinction * (2.0 * path * u / float(steps));
    }
    return float4(tau, exp(-tau), exp(-SumDepth(OpticalAbove(spec, 0.0)) / mu), path);
}

float Direction(uint d)
{
    return (d < 4 ? 1.0 : -1.0) * RVX_MU[d & 3u];
}

// Gauss-Legendre ordinates in mu. The HG phase is averaged over the
// azimuthal half circle by symmetry. Normalize the two species separately.
float2 Phase(float incident, uint d, float g)
{
    float mu = Direction(d);
    float a = incident * mu;
    float b = sqrt(saturate((1.0 - incident * incident) * (1.0 - mu * mu)));
    float rayleigh = 1.0 + a * a + 0.5 * b * b;
    float aerosol = 0.0;
    [unroll] for (uint i = 0; i < 8; ++i)
    {
        float cosine = a + b * cos((float(i) + 0.5) * (3.141592653589793 / 8.0));
        float den = max(1.0e-5, 1.0 + g * g - 2.0 * g * cosine);
        aerosol += rsqrt(den) / den;
    }
    return RVX_WEIGHT[d & 3u] * float2(rayleigh, aerosol * (1.0 - g * g) / 8.0);
}

float Packet(uint layer, uint d)
{
    return d < 4u ? Prior[layer].down[d & 3u] : Prior[layer].up[d & 3u];
}

float CollisionFraction(float depth)
{
    // expm1 is unavailable in SM6. Avoid subtracting two numbers near one
    // in the upper atmosphere. The omitted term is <= 0.02^5 / 120.
    if (depth < 0.02)
        return depth * (1.0 + depth * (-0.5 + depth * (1.0 / 6.0 - depth / 24.0)));
    return 1.0 - exp(-depth);
}

// Gather contributions at this cell from every source in the preceding
// order. A cell's own packets start at its optical midpoint.
float Intercept(uint layer, uint d, float4 optical)
{
    float inverseMu = rcp(abs(Direction(d)));
    float tau = SumDepth(optical.xyz);
    float same = Packet(layer, d) * CollisionFraction(0.5 * tau * inverseMu);
    float incident = 0.0;
    [loop] for (uint s = 0; s < RVX_LAYERS; ++s)
    {
        if (d < 4u ? s <= layer : s >= layer)
            continue;
        float4 src = Prior[s].optical;
        float sourceDepth = src.w + 0.5 * SumDepth(src.xyz);
        float delta = d < 4u ? optical.w - sourceDepth : sourceDepth - (optical.w + tau);
        incident += Packet(s, d) * exp(-max(0.0, delta) * inverseMu);
    }
    return same + incident * CollisionFraction(tau * inverseMu);
}

[numthreads(32, 1, 1)]
void CSAtmosphereTransfer(uint3 tid : SV_DispatchThreadID)
{
    uint layer = tid.x;
    uint index = tid.y * RVX_LAYERS + layer;
    AtmosphereInput spec = Inputs[tid.y];
    Prior[layer] = Previous[index];
    GroupMemoryBarrierWithGroupSync();
    uint order = Prior[0].stamp.x; // a zero-filled seed selects the initial pass
    LayerState result = (LayerState)0;
    result.stamp = uint4(order + 1u, tid.y, layer, 0x534B5938u);
    if (order == 0u)
    {
        float2 u = float2(layer, layer + 1u) / float(RVX_LAYERS);
        float2 z = spec.geometry.y * u * u;
        float3 above = OpticalAbove(spec, z.y);
        result.optical = float4(max(0.0, OpticalAbove(spec, z.x) - above), SumDepth(above));
        if (layer == 0u)
            result.flux = DirectBeam(spec);
        Result[index] = result;
        return;
    }

    float4 optical = Prior[layer].optical;
    result.optical = optical;
    float tau = SumDepth(optical.xyz);
    float totalTau = Prior[0].optical.w + SumDepth(Prior[0].optical.xyz);
    float center = optical.w + 0.5 * tau;
    if (order == 1u && layer == 0u)
        result.flux.z = Prior[0].flux.z;
    [loop] for (uint incoming = 0; incoming < (order == 1u ? 1u : 8u); ++incoming)
    {
        float incident = spec.geometry.z;
        float energy;
        if (order == 1u)
        {
            energy = exp(-optical.w / incident) * CollisionFraction(tau / incident);
        }
        else
        {
            incident = Direction(incoming);
            float boundary = incident > 0.0 ? max(0.0, totalTau - center) : center;
            float escape = Packet(layer, incoming) * exp(-boundary / abs(incident));
            if (incident > 0.0) result.flux.z += escape;
            else result.flux.y += escape;
            energy = Intercept(layer, incoming, optical);
        }
        if (tau <= 0.0 || energy <= 0.0)
            continue;
        result.flux.x += energy * (optical.z / tau);
        result.flux.w += energy;
        float2 kernel[8];
        float2 norm = 0.0;
        [unroll] for (uint d = 0; d < 8; ++d)
        {
            kernel[d] = Phase(incident, d, spec.geometry.w);
            norm += kernel[d];
        }
        float2 mixture = energy * (optical.xy / tau) / norm;
        [unroll] for (uint k = 0; k < 4; ++k)
        {
            result.down[k] += dot(mixture, kernel[k]);
            result.up[k] += dot(mixture, kernel[k + 4]);
        }
    }
    Result[index] = result;
}
