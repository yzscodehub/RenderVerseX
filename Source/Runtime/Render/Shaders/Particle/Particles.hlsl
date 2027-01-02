// Soft balls that face the camera: fire, smoke, sparks and dust. ParticleRenderFeature.cpp
// fills the constants. The shape is made here, so that an effect needs no texture.

#include "../Include/Exposure.hlsli"
#include "../Include/FroxelDepth.hlsli"

cbuffer ParticleConstants : register(b0, space0)
{
    float4x4 ViewProjection;
    float4x4 InverseProjection;
    float4 CameraRightAndSoftness;    // w distance in which particles fade before a surface
    float4 CameraUpAndDetail;         // w 0 smooth, 1 torn to shreds
    float4 CameraBackAndEnvironment;  // w intensity of the environment map, 0 without one
    float4 InverseExtentAndFog;       // zw near and far of the volumetric grid
    float4 SunDirectionAndMips;       // xyz towards the sun, w mips of the environment map
    float4 SunIlluminance;
};

struct Particle
{
    float3 position;
    float size;
    float3 emission;
    float opacity;
    float3 stretch;
    float rotation;
    uint color;  // three times 10 bits
    float random;
    float age;
    float life;
};

StructuredBuffer<Particle> Particles : register(t1, space0);
Texture2D SceneDepth : register(t2, space0);
SamplerState LinearClamp : register(s3, space0);
Texture3D<float4> VolumetricLighting : register(t4, space0);
StructuredBuffer<RVXExposureState> ExposureState : register(t5, space0);
TextureCube Environment : register(t6, space0);

struct VertexOutput
{
    float4 position : SV_Position;
    float2 screen : TEXCOORD0;   // from -1 to 1 across the particle, not turned
    float2 pattern : TEXCOORD1;  // the same, turning with the particle
    nointerpolation float3 color : TEXCOORD2;
    nointerpolation float opacity : TEXCOORD3;
    nointerpolation float3 emission : TEXCOORD4;
    nointerpolation float3 randomAgeLife : TEXCOORD5;
};

VertexOutput VSMain(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
    static const float2 Corners[6] = {float2(-1, -1), float2(1, -1), float2(1, 1),
                                      float2(-1, -1), float2(1, 1), float2(-1, 1)};
    const Particle particle = Particles[instance];
    const float2 corner = Corners[vertex];
    float sine, cosine;
    sincos(particle.rotation, sine, cosine);

    VertexOutput output;
    // Draw the ball out along its way across the picture, which also trails behind it.
    const float2 way = float2(dot(particle.stretch, CameraRightAndSoftness.xyz), dot(particle.stretch, CameraUpAndDetail.xyz));
    const float2 along = length(way) > 1.0e-4f ? normalize(way) : 0.0f;
    const float2 offset = corner * particle.size * 0.5f + along * dot(corner, along) * length(way) * 0.5f - way * 0.5f;
    const float3 position = particle.position + CameraRightAndSoftness.xyz * offset.x + CameraUpAndDetail.xyz * offset.y;
    output.position = mul(ViewProjection, float4(position, 1.0f));
    output.screen = corner;
    output.pattern = float2(corner.x * cosine - corner.y * sine, corner.x * sine + corner.y * cosine);
    output.color = float3(particle.color & 1023u, (particle.color >> 10u) & 1023u, (particle.color >> 20u) & 1023u) / 1023.0f;
    output.opacity = particle.opacity;
    output.emission = particle.emission;
    output.randomAgeLife = float3(particle.random, particle.age, particle.life);
    return output;
}

float Hash(float3 cell)
{
    cell = frac(cell * float3(0.1031f, 0.1030f, 0.0973f));
    cell += dot(cell, cell.yzx + 33.33f);
    return frac((cell.x + cell.y) * cell.z);
}

float Noise(float3 position)
{
    const float3 cell = floor(position);
    const float3 f = frac(position);
    const float3 fade = f * f * (3.0f - 2.0f * f);
    const float4 left = float4(Hash(cell), Hash(cell + float3(0, 1, 0)), Hash(cell + float3(0, 0, 1)), Hash(cell + float3(0, 1, 1)));
    const float4 right = float4(Hash(cell + float3(1, 0, 0)), Hash(cell + float3(1, 1, 0)), Hash(cell + float3(1, 0, 1)), Hash(cell + float3(1, 1, 1)));
    const float4 x = lerp(left, right, fade.x);
    const float2 y = lerp(x.xz, x.yw, fade.y);
    return lerp(y.x, y.y, fade.z);
}

// From 0 to 1, with an average of about one half.
float Billows(float3 position)
{
    return (Noise(position) * 0.5f + Noise(position * 2.03f + 7.1f) * 0.25f + Noise(position * 4.01f + 3.7f) * 0.125f) / 0.875f;
}

float LinearDepth(float2 uv, float deviceDepth)
{
    const float4 position = mul(InverseProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, deviceDepth, 1.0f));
    return abs(position.z / max(abs(position.w), 1.0e-6f));
}

struct Targets
{
    float4 color : SV_Target0;
    float reactive : SV_Target1;
};

Targets PSMain(VertexOutput input)
{
    const float distanceSquared = dot(input.screen, input.screen);
    if (distanceSquared >= 1.0f)
    {
        discard;
    }

    // Noise eats into the ball from its edge. It moves with age, so that the shape boils.
    const float detail = CameraUpAndDetail.w;
    const float3 offset = float3(input.randomAgeLife.x * 61.0f, input.randomAgeLife.x * 23.0f, input.randomAgeLife.y * 0.45f);
    const float billows = Billows(float3(input.pattern * 1.7f, 0.0f) + offset);
    const float ball = 1.0f - sqrt(distanceSquared);
    // The older it is, the deeper the noise cuts, until only shreds are left.
    const float bite = detail * lerp(0.45f, 1.0f, input.randomAgeLife.z);
    float shape = saturate((ball - bite * 0.75f * billows) / (1.0f - bite * 0.45f));
    shape = shape * shape * (3.0f - 2.0f * shape);

    const float2 uv = input.position.xy * InverseExtentAndFog.xy;
    const float depth = LinearDepth(uv, input.position.z);
    const float gap = LinearDepth(uv, SceneDepth.Load(int3(input.position.xy, 0)).r) - depth;
    // Also fade right in front of the camera, where a ball would fill the screen.
    shape *= saturate(gap / CameraRightAndSoftness.w) * saturate(depth / InverseExtentAndFog.z * 0.25f - 0.5f);

    // Light the ball as if it were round, with the hollows of the noise a little darker.
    const float3 normal = normalize(CameraRightAndSoftness.xyz * input.screen.x + CameraUpAndDetail.xyz * input.screen.y +
                                    CameraBackAndEnvironment.xyz * sqrt(1.0f - distanceSquared));
    const float hollow = lerp(1.0f, 0.55f + 0.9f * (1.0f - billows), detail);
    const float3 toSun = SunDirectionAndMips.xyz;
    // Light enters smoke, so the side away from the sun is not black.
    const float sunCosine = saturate((dot(normal, toSun) + 0.5f) / 1.5f);
    // Thin smoke in front of the sun glows.
    const float towardsSun = saturate(-dot(CameraBackAndEnvironment.xyz, toSun));
    const float glow = 1.0f + 2.0f * pow(towardsSun, 8.0f) * (1.0f - shape);
    float3 light = SunIlluminance.xyz * (sunCosine * glow / 3.14159265f);
    if (CameraBackAndEnvironment.w > 0.0f)
    {
        light += Environment.SampleLevel(LinearClamp, normal, SunDirectionAndMips.w - 1.0f).rgb * CameraBackAndEnvironment.w;
    }

    float visibility = 1.0f;
    if (InverseExtentAndFog.w > InverseExtentAndFog.z)
    {
        uint width, height, slices;
        VolumetricLighting.GetDimensions(width, height, slices);
        const float slice = RVXFroxelLogSlice(RVXFroxelViewDepth(input.position.z, InverseProjection), InverseExtentAndFog.zw, slices);
        visibility = saturate(VolumetricLighting.SampleLevel(LinearClamp, float3(saturate(uv), slice), 0.0f).a);
    }

    const float exposure = RVXExposureProducerScale(ExposureState[0]);
    const float alpha = input.opacity * shape;
    // Hot gas is brightest where it is thickest.
    const float3 emission = input.emission * shape * shape;
    Targets output;
    output.color = float4((input.color * light * hollow * alpha + emission) * visibility * exposure, alpha);
    // Particles move without motion vectors, so that TAA must not trust its history.
    output.reactive = saturate(alpha + dot(emission * exposure, 1.0f / 3.0f));
    return output;
}
