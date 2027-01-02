// A rectangle of water with Gerstner waves. WaterRenderFeature.cpp fills the constants.
// The color target gets the finished pixel: the water already contains what lies behind it.

#include "../Include/BRDF.hlsli"
#include "../Include/Exposure.hlsli"
#include "../Include/FroxelDepth.hlsli"
#include "../Include/ScreenReflection.hlsli"
#include "../Include/ScreenRefraction.hlsli"

static const uint MaxWaves = 8;
static const uint MaxRipples = 8;

cbuffer WaterConstants : register(b0, space0)
{
    float4x4 ViewProjection;
    float4x4 InverseProjection;
    float4x4 InverseViewProjection;
    float4 CameraPosition;
    float4 InverseExtentAndColorUV;
    float4 ViewParameters;              // reverse z, scale of v, near, far of the volumetric grid
    float4 PositionAndDepth;
    float4 SizeRoughnessReflection;     // xy size, z roughness, w reflection
    float4 ShallowColorAndRefraction;
    float4 DeepColorAndFoam;
    float4 FoamColorAndHeight;
    float4 AbsorptionAndEnvironment;    // w intensity of the environment map, 0 without one
    float4 SunDirectionAndMips;         // xyz towards the sun, w mips of the environment map
    float4 SunIlluminance;
    float4 WaveDirectionAmplitude[MaxWaves];    // xy direction, z amplitude
    float4 WaveSteepnessNumberPhase[MaxWaves];  // x steepness, y wave number, z phase, w 1 if it is used
    float4 Ripples[MaxRipples];                 // xy direction times wave number, z phase, w slope
};

Texture2D SceneColor : register(t1, space0);
Texture2D SceneDepth : register(t2, space0);
SamplerState LinearClamp : register(s3, space0);
Texture3D<float4> VolumetricLighting : register(t4, space0);
StructuredBuffer<RVXExposureState> ExposureState : register(t5, space0);
TextureCube Environment : register(t6, space0);

struct VertexOutput
{
    float4 position : SV_Position;
    float3 worldPosition : TEXCOORD0;
    float3 tangentX : TEXCOORD1;
    float3 tangentZ : TEXCOORD2;
    float crest : TEXCOORD3;
};

VertexOutput VSMain(float2 corner : POSITION)
{
    // The waves belong to the surface. Moving the water moves them along.
    const float2 calm = corner * SizeRoughnessReflection.xy;
    VertexOutput output;
    output.worldPosition = float3(calm.x, 0.0f, calm.y) + PositionAndDepth.xyz;
    output.tangentX = float3(1.0f, 0.0f, 0.0f);
    output.tangentZ = float3(0.0f, 0.0f, 1.0f);
    output.crest = 0.0f;
    [unroll]
    for (uint i = 0; i < MaxWaves; ++i)
    {
        const float2 direction = WaveDirectionAmplitude[i].xy;
        const float amplitude = WaveDirectionAmplitude[i].z * WaveSteepnessNumberPhase[i].w;
        const float steepness = WaveSteepnessNumberPhase[i].x * WaveSteepnessNumberPhase[i].w;
        const float waveNumber = max(WaveSteepnessNumberPhase[i].y, 1.0e-6f);
        float sine, cosine;
        sincos(waveNumber * dot(direction, calm) + WaveSteepnessNumberPhase[i].z, sine, cosine);
        const float slope = amplitude * waveNumber * cosine;
        const float pinch = steepness * sine;
        output.worldPosition += float3(direction.x * steepness / waveNumber * cosine, amplitude * sine,
                                       direction.y * steepness / waveNumber * cosine);
        output.tangentX += float3(-direction.x * direction.x * pinch, direction.x * slope, -direction.x * direction.y * pinch);
        output.tangentZ += float3(-direction.x * direction.y * pinch, direction.y * slope, -direction.y * direction.y * pinch);
        output.crest += max(amplitude * sine, 0.0f);
    }
    output.position = mul(ViewProjection, float4(output.worldPosition, 1.0f));
    return output;
}

// Small waves that the grid cannot hold. Returns their slope, and what the pixel is too large to show as roughness.
float2 EvaluateRipples(float2 position, out float hiddenSlope)
{
    // A slow bend breaks up the pattern that straight waves make together.
    position += 0.35f * float2(sin(position.y * 0.61f + position.x * 0.13f), sin(position.x * 0.53f - position.y * 0.17f));
    const float pixelSize = max(length(ddx(position)), length(ddy(position)));
    float2 slope = 0.0f;
    hiddenSlope = 0.0f;
    [unroll]
    for (uint i = 0; i < MaxRipples; ++i)
    {
        const float2 wave = Ripples[i].xy;
        const float waveNumber = max(length(wave), 1.0e-6f);
        const float visible = 1.0f - smoothstep(0.6f, 2.4f, waveNumber * pixelSize);
        slope += wave / waveNumber * Ripples[i].w * visible * cos(dot(wave, position) + Ripples[i].z);
        hiddenSlope += Ripples[i].w * Ripples[i].w * 0.5f * (1.0f - visible * visible);
    }
    return slope;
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
    const float exposure = RVXExposureProducerScale(ExposureState[0]);
    const float2 uv = input.position.xy * InverseExtentAndColorUV.xy;
    const float2 colorUV = uv + InverseExtentAndColorUV.zw;
    const float3 toCamera = normalize(CameraPosition.xyz - input.worldPosition);

    float hiddenSlope;
    const float2 ripples = EvaluateRipples(input.worldPosition.xz - PositionAndDepth.xz, hiddenSlope);
    const float3 waveNormal = normalize(cross(input.tangentZ, input.tangentX));
    float3 normal = normalize(waveNormal + float3(-ripples.x, 0.0f, -ripples.y));
    // Seen almost edge-on, a steep ripple would face away from the camera.
    normal = normalize(normal + toCamera * max(0.02f - dot(normal, toCamera), 0.0f));
    const float roughness = saturate(sqrt(SizeRoughnessReflection.z * SizeRoughnessReflection.z + sqrt(hiddenSlope) * 0.35f));

    // Bend the view ray, but not so far that it shows something in front of the water.
    const float waterDepth = LinearDepth(uv, input.position.z);
    const float straightThickness = max(LinearDepth(uv, SceneDepth.Load(int3(input.position.xy, 0)).r) - waterDepth, 0.0f);
    const float2 bend = normal.xz * ShallowColorAndRefraction.w * saturate(straightThickness) / max(waterDepth, 0.5f);
    const float2 behindUV = RVXLimitRefraction(SceneDepth, InverseProjection, InverseExtentAndColorUV.xy, uv, uv + bend, waterDepth);
    const float thickness =
        max(LinearDepth(behindUV, SceneDepth.Load(int3(behindUV / InverseExtentAndColorUV.xy, 0)).r) - waterDepth, 0.0f);
    const float3 behind = SceneColor.SampleLevel(LinearClamp, behindUV + InverseExtentAndColorUV.zw, 0.0f).rgb;
    const float3 transmission = exp(-AbsorptionAndEnvironment.xyz * thickness);
    const float3 waterColor = lerp(ShallowColorAndRefraction.xyz, DeepColorAndFoam.xyz,
                                   saturate(thickness / max(PositionAndDepth.w, 0.001f))) * exposure;
    const float3 throughWater = behind * transmission + waterColor * (1.0f - transmission);

    const float fresnel = (0.02f + 0.98f * pow(1.0f - saturate(dot(toCamera, normal)), 5.0f)) * SizeRoughnessReflection.w;
    float3 direction = reflect(-toCamera, normal);
    direction.y = abs(direction.y);
    // Without an environment map the calm water color is the best guess.
    float3 reflected = ShallowColorAndRefraction.xyz * exposure;
    if (AbsorptionAndEnvironment.w > 0.0f)
    {
        reflected = Environment.SampleLevel(LinearClamp, direction, roughness * (SunDirectionAndMips.w - 1.0f)).rgb *
                    AbsorptionAndEnvironment.w * exposure;
    }
    RVXReflectionView view;
    view.viewProjection = ViewProjection;
    view.inverseViewProjection = InverseViewProjection;
    view.inverseProjection = InverseProjection;
    view.inverseExtent = InverseExtentAndColorUV.xy;
    view.rasterToColorUV = InverseExtentAndColorUV.zw;
    view.uvScaleY = ViewParameters.y;
    view.reverseZ = ViewParameters.x > 0.5f;
    float3 hit;
    const float trust = RVXTraceReflection(view, SceneDepth, input.worldPosition, direction, waveNormal, 60.0f, hit);
    if (trust > 0.0f)
    {
        uint width, height, mipCount;
        SceneColor.GetDimensions(0, width, height, mipCount);
        const float lod = roughness * (float(mipCount) - 1.0f);
        reflected = lerp(reflected, SceneColor.SampleLevel(LinearClamp, hit.xy + view.rasterToColorUV, lod).rgb, trust);
    }

    const float3 toSun = SunDirectionAndMips.xyz;
    const float3 halfway = normalize(toSun + toCamera);
    const float alpha = max(roughness * roughness, 0.004f);
    const float viewCosine = max(dot(normal, toCamera), 0.02f);
    const float glint = D_GGX(saturate(dot(normal, halfway)), alpha) *
                        (0.02f + 0.98f * pow(1.0f - saturate(dot(halfway, toCamera)), 5.0f)) /
                        max(4.0f * viewCosine, 0.08f);
    const float3 sun = dot(normal, toSun) > 0.0f ? SunIlluminance.xyz * min(glint, 60.0f) * SizeRoughnessReflection.w * exposure : 0.0f;

    const float foam = saturate((input.crest - FoamColorAndHeight.w) * 4.0f) * saturate(DeepColorAndFoam.w);
    float3 water = lerp(throughWater, reflected, saturate(fresnel)) + sun;
    water = lerp(water, FoamColorAndHeight.xyz * exposure, foam);

    // What lies behind the water already went through the fog. Only the water itself is dimmed.
    float visibility = 1.0f;
    if (ViewParameters.w > ViewParameters.z)
    {
        uint width, height, slices;
        VolumetricLighting.GetDimensions(width, height, slices);
        const float slice = RVXFroxelLogSlice(RVXFroxelViewDepth(input.position.z, InverseProjection), ViewParameters.zw, slices);
        visibility = saturate(VolumetricLighting.SampleLevel(LinearClamp, float3(saturate(uv), slice), 0.0f).a);
    }

    Targets output;
    const float3 untouched = SceneColor.SampleLevel(LinearClamp, colorUV, 0.0f).rgb;
    output.color = float4(untouched + (water - untouched) * visibility, 1.0f);
    // The water moves without motion vectors, so that TAA must not trust its history.
    output.reactive = saturate(0.35f + 0.65f * (1.0f - dot(transmission, 1.0f / 3.0f)) + foam);
    return output;
}
