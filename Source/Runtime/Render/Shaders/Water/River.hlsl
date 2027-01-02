// Water that flows through a bed. RiverRenderFeature.cpp builds the ribbon and fills the constants.
// The color target gets the finished pixel: the water already contains what lies behind it.

#include "../Include/Exposure.hlsli"
#include "../Include/FroxelDepth.hlsli"
#include "../Include/ScreenReflection.hlsli"
#include "../Include/ScreenRefraction.hlsli"

cbuffer RiverConstants : register(b0, space0)
{
    float4x4 ViewProjection;
    float4x4 InverseProjection;
    float4x4 InverseViewProjection;
    float4 CameraPositionAndTime;
    float4 InverseExtentAndColorUV;
    float4 ViewParameters;          // reverse z, scale of v, near, far of the volumetric grid
    float4 CameraForward;
    float4 ColorAndSpeed;
    float4 EnvironmentIntensity;    // x intensity of the environment map, 0 without one
};

Texture2D SceneColor : register(t1, space0);
Texture2D SceneDepth : register(t2, space0);
SamplerState LinearClamp : register(s3, space0);
Texture3D<float4> VolumetricLighting : register(t4, space0);
StructuredBuffer<RVXExposureState> Exposure : register(t5, space0);
TextureCube<float4> Environment : register(t6, space0);

struct Surface
{
    float4 clipPosition : SV_POSITION;
    float4 positionBank : TEXCOORD0;
    float4 flowGrade : TEXCOORD1;
    float3 flowDetails : TEXCOORD2;
};

Surface VSMain(float4 positionBank : POSITION, float4 flowGrade : TEXCOORD0,
               float4 flowDetails : TEXCOORD1)
{
    Surface output;
    output.positionBank = positionBank;
    output.flowGrade = flowGrade;
    output.flowDetails = flowDetails.xyz;
    output.clipPosition = mul(ViewProjection, float4(positionBank.xyz, 1.0));
    return output;
}

float LinearDepth(float d)
{
    float4 v = mul(InverseProjection, float4(0, 0, d, 1));
    return abs(v.z) / max(abs(v.w), 1e-6);
}

bool ProjectPosition(float3 worldPosition, out float2 uv, out float deviceDepth)
{
    const float4 clip = mul(ViewProjection, float4(worldPosition, 1.0));
    const float3 ndc = clip.xyz / max(clip.w, 1.0e-5);
    uv = ndc.xy * float2(0.5, ViewParameters.y) + 0.5;
    deviceDepth = ndc.z;
    return clip.w > 0.0 && ndc.z > 0.0 && ndc.z < 1.0 &&
           all(uv > InverseExtentAndColorUV.xy * 0.5) && all(uv < 1.0 - InverseExtentAndColorUV.xy * 0.5);
}

float ReadDepth(float2 uv)
{
    return SceneDepth.Load(int3(uv / InverseExtentAndColorUV.xy, 0)).r;
}

bool HasOpaqueDepth(float deviceDepth)
{
    const float distanceFromClear = ViewParameters.x > 0.5 ? deviceDepth : 1.0 - deviceDepth;
    return distanceFromClear > 1.0e-6;
}

float3 SampleOpaque(float2 uv, float lod)
{
    return SceneColor.SampleLevel(LinearClamp, uv + InverseExtentAndColorUV.zw, lod).rgb;
}

float3 ReflectedLight(float3 origin, float3 direction, float3 surfaceNormal,
                      float roughness, float preExposure)
{
    const float3 sky = Environment.SampleLevel(LinearClamp, direction, 4.0 * roughness).rgb *
                       EnvironmentIntensity.x * preExposure;
    if (dot(direction, surfaceNormal) < 0.01)
        return sky;
    RVXReflectionView view;
    view.viewProjection = ViewProjection;
    view.inverseViewProjection = InverseViewProjection;
    view.inverseProjection = InverseProjection;
    view.inverseExtent = InverseExtentAndColorUV.xy;
    view.rasterToColorUV = InverseExtentAndColorUV.zw;
    view.uvScaleY = ViewParameters.y;
    view.reverseZ = ViewParameters.x > 0.5f;
    float3 hit;
    const float confidence = RVXTraceReflection(view, SceneDepth, origin, direction, surfaceNormal, 40.0f, hit);
    if (confidence <= 0.0f)
        return sky;
    // A roughened mip and soft crossing confidence suppress noisy shoreline
    // silhouettes. The scene pyramid is already in the producer's exposure.
    const float3 reflected = SampleOpaque(hit.xy, roughness * 4.0 + 0.045 * hit.z);
    return lerp(sky, reflected, confidence * (1.0 - roughness * 0.35));
}

struct Targets
{
    float4 color : SV_Target0;
    float reactive : SV_Target1;
};

// Smooth random slope field in stream coordinates. Moving the two bands at
// different speeds breaks up the standing cross-stream stripes of a sine wave.
float PatchHeight(float2 cell)
{
    float3 k = frac(cell.xyx * float3(0.1031,0.1030,0.0973));
    k += dot(k, k.yzx + 33.33);
    return frac((k.x + k.y) * k.z);
}

float SurfaceFootprint(float2 p)
{
    return max(length(ddx(p)), length(ddy(p)));
}

float2 SurfaceSlope(float2 p, float footprint)
{
    float2 cell = floor(p);
    float2 f = frac(p);
    float2 fade = f*f*(3.0-2.0*f);
    float a = PatchHeight(cell);
    float b = PatchHeight(cell + float2(1,0));
    float c = PatchHeight(cell + float2(0,1));
    float d = PatchHeight(cell + 1);
    const float coverage = 1.0 - smoothstep(0.27, 0.85, footprint);
    return coverage * 6.0*f*(1.0-f)*float2(lerp(b-a,d-c,fade.y), lerp(c-a,d-b,fade.x));
}

float FlowPatch(float2 p, float footprint)
{
    const float2 cell = floor(p);
    const float2 f = frac(p);
    const float2 fade = f*f*(3.0-2.0*f);
    const float noise = lerp(
        lerp(PatchHeight(cell), PatchHeight(cell + float2(1, 0)), fade.x),
        lerp(PatchHeight(cell + float2(0, 1)), PatchHeight(cell + 1), fade.x), fade.y);
    return lerp(noise, 0.5, smoothstep(0.34, 0.9, footprint));
}

// Only the ripples bend the view. Calm water would shift the whole bed towards the camera, and behind each
// stone it would need a part of the bed that the stone hides.
float2 ResolveRefraction(float2 uv, float3 p, float3 rippledDirection, float3 calmDirection,
                         float opticalPath, float waterDepth)
{
    float2 rippled, calm;
    float rippledDepth, calmDepth;
    if (!ProjectPosition(p + rippledDirection * opticalPath, rippled, rippledDepth) ||
        !ProjectPosition(p + calmDirection * opticalPath, calm, calmDepth))
        return uv;
    const float2 bend = clamp(rippled - calm, -0.022, 0.022);
    return RVXLimitRefraction(SceneDepth, InverseProjection, InverseExtentAndColorUV.xy, uv, uv + bend,
                              waterDepth + 0.012);
}

float UpstreamObstruction(float3 worldSurface, float3 forward)
{
    float2 uv;
    float deviceDepth;
    if (!ProjectPosition(worldSurface - forward * 0.35, uv, deviceDepth))
        return 0.0;
    const float sceneDepth = ReadDepth(uv);
    if (!HasOpaqueDepth(sceneDepth))
        return 0.0;
    const float clearance = LinearDepth(sceneDepth) - LinearDepth(deviceDepth);
    return 1.0 - smoothstep(0.03, 0.32, abs(clearance));
}

Targets PSMain(Surface input)
{
    RVXExposureState exposure = Exposure[0];
    if (!RVXExposureStateIsValid(exposure)) discard;
    float preExposure = RVXExposureProducerScale(exposure);
    float2 uv = input.clipPosition.xy * InverseExtentAndColorUV.xy;
    float3 p = input.positionBank.xyz;
    float bank = abs(input.positionBank.w);
    float2 flow = normalize(input.flowGrade.xy);
    const float grade = input.flowGrade.z;
    const float energy = saturate(input.flowDetails.z);
    const float advectedTime = CameraPositionAndTime.w * ColorAndSpeed.w;
    const float2 crossFlow = float2(flow.y, -flow.x);
    const float2 metres = float2(input.flowDetails.x, input.flowGrade.w);
    const float2 stream = float2(metres.x, input.flowDetails.y - advectedTime);
    // Never differentiate a coordinate that already contains a filtered
    // derivative. The physical footprint comes from the original flow grid.
    const float2 swellUV = (metres - float2(0.0, advectedTime * 0.55)) * float2(1.15, 1.42);
    const float2 rippleUV = float2(stream.x + 0.24 * stream.y, stream.y) * float2(2.9, 2.45);
    const float2 detailUV = float2(stream.x - 0.31 * stream.y, stream.y * 1.25) * 6.5;
    const float2 swell = SurfaceSlope(swellUV, SurfaceFootprint(swellUV));
    const float2 ripples = SurfaceSlope(rippleUV + swell * 0.28, SurfaceFootprint(rippleUV));
    const float2 detail = SurfaceSlope(detailUV + ripples * 0.17, SurfaceFootprint(detailUV));
    const float2 disturbance = swell * 0.24 + ripples * 0.50 + detail * 0.19;
    const float3 geometryNormal = normalize(float3(grade * flow.x, 1.0, grade * flow.y));
    const float2 gradient = grade * flow +
        (0.064 + energy * 0.145) * (crossFlow * disturbance.x + flow * disturbance.y);
    const float3 normal = normalize(float3(gradient.x, 1.0, gradient.y));
    const float3 v = normalize(CameraPositionAndTime.xyz - p);
    const float waterDepth = LinearDepth(input.clipPosition.z);
    const float sceneDepth = LinearDepth(ReadDepth(uv));
    const float rayForward = max(0.05, dot(-v, CameraForward.xyz));
    const float normalDepth = min(6.0,
        max(sceneDepth - waterDepth, 0.0) * max(dot(v, geometryNormal), 0.0) / rayForward);

    // Estimate bottom separation normal to the ribbon, then measure the
    // path along the refracted ray. View-Z alone underestimates oblique rays
    // and lets the shoreline foam width change with the camera angle.
    const float3 refractedDirection = refract(-v, normal, 0.75019);
    const float opticalPath = min(normalDepth /
        max(0.14, -dot(refractedDirection, geometryNormal)), 8.0);
    const float3 calmDirection = refract(-v, geometryNormal, 0.75019);
    const float2 refractedUV = ResolveRefraction(uv, p, refractedDirection, calmDirection, opticalPath, waterDepth);
    const float3 background = SampleOpaque(uv, 0.0);
    const float3 through = SampleOpaque(refractedUV, lerp(0.08, 0.52, saturate(opticalPath * 0.55)));
    const float3 transmission = exp(-float3(0.80, 0.33, 0.22) * opticalPath);
    const float3 refracted = through * transmission + ColorAndSpeed.rgb * preExposure * (1.0 - transmission);
    const float fresnel = 0.0204 + 0.9796 * pow(1.0 - saturate(dot(v, normal)), 5);
    const float unresolvedRipples = smoothstep(0.025, 0.13, SurfaceFootprint(stream));
    const float roughness = lerp(0.075, 0.23, unresolvedRipples) + 0.24 * energy;
    const float3 reflection = ReflectedLight(p, reflect(-v, normal), geometryNormal, roughness, preExposure);

    // Rocks and exposed bed seed isolated shallow streaks. The contact band
    // fades both into dry ground and into deeper water to avoid an outline.
    const float3 tangent = normalize(float3(flow.x, -grade, flow.y));
    const float shallowContact = smoothstep(0.012, 0.065, normalDepth) *
                                 (1.0 - smoothstep(0.10, 0.33, normalDepth));
    const float obstruction = UpstreamObstruction(p, tangent);
    const float2 bankUV = stream * float2(3.2, 1.6);
    const float bankPatches = FlowPatch(bankUV + swell * 0.47, SurfaceFootprint(bankUV));
    const float contactFoam = shallowContact * smoothstep(0.62, 0.91, bankPatches) *
        (0.19 + obstruction * 0.39);

    // Steep sections generate elongated packets of bubbles that continue into
    // the downstream wake. Independent bands cut dark breaks across the flow.
    const float2 braidUV = stream * float2(1.55, 0.78);
    const float2 bubbleUV = stream * float2(7.0, 4.2);
    const float braid = FlowPatch(braidUV + float2(swell.x * .34, 0), SurfaceFootprint(braidUV));
    const float bubbles = FlowPatch(bubbleUV + ripples * 0.3, SurfaceFootprint(bubbleUV));
    const float streamCore = 1.0 - smoothstep(0.72, 1.0, bank);
    const float brokenFoam = energy * streamCore * smoothstep(0.28, 0.74, braid) *
        smoothstep(0.31, 0.67, bubbles + 0.20 * braid) * 0.88;
    const float foam = saturate(contactFoam + brokenFoam);
    float3 color = lerp(refracted, reflection, fresnel);
    const float3 foamSky = Environment.SampleLevel(LinearClamp, float3(0.0, 1.0, 0.0), 4.0).rgb *
                           EnvironmentIntensity.x;
    const float3 foamRadiance = lerp(float3(0.43, 0.48, 0.46),
                                   min(foamSky, 1.3), 0.28) * preExposure;
    color = lerp(color, foamRadiance, foam);
    Targets output;
    // The opaque capture already includes atmospheric scattering.
    float air = 1.0;
    if (ViewParameters.w > ViewParameters.z)
    {
        uint width, height, slices;
        VolumetricLighting.GetDimensions(width, height, slices);
        const float slice = RVXFroxelLogSlice(waterDepth, ViewParameters.zw, slices);
        air = saturate(VolumetricLighting.SampleLevel(LinearClamp, float3(uv, slice), 0).a);
    }
    const float surfaceCoverage = smoothstep(0.002, 0.045, normalDepth) *
                                  (1.0 - smoothstep(0.97, 1.0, bank));
    output.color = float4(max(background + (color - background) * (air * surfaceCoverage), 0), 1);
    output.reactive = surfaceCoverage *
        saturate(0.13 + 0.40 * energy + 0.34 * foam + 0.12 * fresnel);
    return output;
}
