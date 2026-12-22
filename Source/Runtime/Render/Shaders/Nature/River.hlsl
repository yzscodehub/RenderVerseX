// Longitudinal coordinates follow the authored stream, including its falls.
#include "../Include/Exposure.hlsli"
#include "../Include/FroxelDepth.hlsli"

cbuffer RiverFrame : register(b0)
{
    float4x4 Clip;
    float4x4 InverseProjection;
    float4 EyeTime;
    float4 TexelJitter;
    float4 TintSpeed;
    float4 ReflectionSettings;
    float4 FogDepth;
    float4 CameraForward;
    float4x4 InverseViewProjection;
};
Texture2D<float4> Scene : register(t1);
Texture2D<float> Bottom : register(t2);
TextureCube<float4> ReflectedSky : register(t3);
SamplerState LinearClamp : register(s4);
StructuredBuffer<RVXExposureState> Exposure : register(t5);
Texture3D<float4> VolumetricFog : register(t6);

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
    output.clipPosition = mul(Clip, float4(positionBank.xyz, 1.0));
    return output;
}

float LinearDepth(float d)
{
    float4 v = mul(InverseProjection, float4(0, 0, d, 1));
    return abs(v.z) / max(abs(v.w), 1e-6);
}

bool ProjectPosition(float3 worldPosition, out float2 uv, out float deviceDepth)
{
    const float4 clip = mul(Clip, float4(worldPosition, 1.0));
    const float3 ndc = clip.xyz / max(clip.w, 1.0e-5);
    uv = ndc.xy * float2(0.5, ReflectionSettings.w) + 0.5;
    deviceDepth = ndc.z;
    return clip.w > 0.0 && ndc.z > 0.0 && ndc.z < 1.0 &&
           all(uv > TexelJitter.xy * 0.5) && all(uv < 1.0 - TexelJitter.xy * 0.5);
}

float ReadDepth(float2 uv)
{
    return Bottom.Load(int3(uv / TexelJitter.xy, 0));
}

bool HasOpaqueDepth(float deviceDepth)
{
    const float distanceFromClear = ReflectionSettings.z > 0.5 ? deviceDepth : 1.0 - deviceDepth;
    return distanceFromClear > 1.0e-6;
}

float3 SampleOpaque(float2 uv, float lod)
{
    return Scene.SampleLevel(LinearClamp, uv + TexelJitter.zw, lod).rgb;
}

bool TraceReflection(float3 origin, float3 direction, float3 surfaceNormal,
                     out float3 hit, out float confidence)
{
    hit = 0.0;
    confidence = 0.0;
    const float3 start = origin + surfaceNormal * 0.025;
    float lastFrontDistance = -1.0;
    // Realtime traces only the nearby bank. Distant scenery and every
    // unconfirmed crossing use the prefiltered environment.
    const bool nearOnly = ReflectionSettings.y < 1.5;
    const int stepCount = nearOnly ? 12 : 28;
    [loop] for (int step = 1; step <= stepCount; ++step)
    {
        const float distance = 0.055 * step + (nearOnly ? 0.11 : 0.047) * step * step;
        float2 uv;
        float rayDeviceDepth;
        if (!ProjectPosition(start + distance * direction, uv, rayDeviceDepth))
            break;

        const float terrainDepth = ReadDepth(uv);
        if (!HasOpaqueDepth(terrainDepth))
        {
            lastFrontDistance = distance;
            continue;
        }
        const float separation = LinearDepth(rayDeviceDepth) - LinearDepth(terrainDepth);
        if (separation < 0.0)
        {
            lastFrontDistance = distance;
            continue;
        }
        // Starting under the scene depth is an occlusion, not a crossing.
        if (lastFrontDistance < 0.0)
            return false;

        float front = lastFrontDistance;
        float back = distance;
        [unroll] for (int refine = 0; refine < 5; ++refine)
        {
            const float center = (front + back) * 0.5;
            float2 probeUV;
            float probeDepth;
            if (!ProjectPosition(start + center * direction, probeUV, probeDepth))
                return false;
            const float opaqueDepth = ReadDepth(probeUV);
            if (HasOpaqueDepth(opaqueDepth) && LinearDepth(probeDepth) >= LinearDepth(opaqueDepth))
            {
                back = center;
                uv = probeUV;
                rayDeviceDepth = probeDepth;
            }
            else
            {
                front = center;
            }
        }
        const float hitDeviceDepth = ReadDepth(uv);
        const float rayGap = LinearDepth(rayDeviceDepth) - LinearDepth(hitDeviceDepth);
        const float tolerance = 0.095 + back * 0.014;
        if (rayGap >= tolerance)
            return false;

        // Reconstruct from semantic NDC for both backends. Reject riverbed
        // and submerged geometry below the local water tangent plane.
        const float4 hitH = mul(InverseViewProjection,
            float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, hitDeviceDepth, 1.0));
        if (hitH.w <= 1.0e-6)
            return false;
        const float height = dot(hitH.xyz / hitH.w - origin, surfaceNormal);
        const float edge = min(min(uv.x, uv.y), min(1.0 - uv.x, 1.0 - uv.y));
        const float distanceFade = nearOnly ? smoothstep(11.0, 16.0, back) : smoothstep(22.0, 38.0, back);
        confidence = smoothstep(0.0, 0.12, edge) * smoothstep(0.025, 0.14, height) *
            (1.0 - distanceFade) * (1.0 - smoothstep(.25, 1.0, rayGap / tolerance));
        hit = float3(uv, back);
        return confidence > 0.0;
    }
    return false;
}

float3 ReflectedLight(float3 origin, float3 direction, float3 surfaceNormal,
                      float roughness, float preExposure)
{
    const float3 sky = ReflectedSky.SampleLevel(LinearClamp, direction, 4.0 * roughness).rgb *
                       ReflectionSettings.x * preExposure;
    if (ReflectionSettings.y < 0.5 || dot(direction, surfaceNormal) < 0.01)
        return sky;
    float3 hit;
    float confidence;
    if (!TraceReflection(origin, direction, surfaceNormal, hit, confidence))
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

float2 ResolveRefraction(float2 uv, float3 p, float3 refractedDirection,
                         float opticalPath, float waterDepth)
{
    float2 projected;
    float projectedDeviceDepth;
    if (!ProjectPosition(p + refractedDirection * opticalPath, projected, projectedDeviceDepth))
        return uv;

    // Resolve a finite screen-space offset. If the displaced sample belongs
    // to a rock or dry terrain in front of the refracted receiver, keep the
    // original sample instead of smearing its silhouette into the water.
    const float2 extent = abs(projected - uv);
    const float ratio = min(1.0, 0.022 / max(1e-6, max(extent.x, extent.y)));
    if (ratio < 1.0)
    {
        // Homogeneous interpolation: the desired fraction of screen-space
        // travel is t*w1 / lerp(w0, w1, t). Reproject the shortened ray so
        // that occlusion tests the very same position as the color lookup.
        const float endDepth = LinearDepth(projectedDeviceDepth);
        const float t = ratio * waterDepth / max(1e-6, lerp(endDepth, waterDepth, ratio));
        if (!ProjectPosition(p + refractedDirection * (opticalPath * t), projected, projectedDeviceDepth))
            return uv;
    }
    const float sceneDepth = LinearDepth(ReadDepth(projected));
    const float refractionDepth = LinearDepth(projectedDeviceDepth);
    const float overlap = sceneDepth - max(waterDepth + 0.012, refractionDepth);
    return lerp(uv, projected, smoothstep(-0.06, 0.045, overlap));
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
    float2 uv = input.clipPosition.xy * TexelJitter.xy;
    float3 p = input.positionBank.xyz;
    float bank = abs(input.positionBank.w);
    float2 flow = normalize(input.flowGrade.xy);
    const float grade = input.flowGrade.z;
    const float energy = saturate(input.flowDetails.z);
    const float advectedTime = EyeTime.w * TintSpeed.w;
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
    const float3 v = normalize(EyeTime.xyz - p);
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
    const float2 refractedUV = ResolveRefraction(uv, p, refractedDirection, opticalPath, waterDepth);
    const float3 background = SampleOpaque(uv, 0.0);
    const float3 through = SampleOpaque(refractedUV, lerp(0.08, 0.52, saturate(opticalPath * 0.55)));
    const float3 transmission = exp(-float3(0.80, 0.33, 0.22) * opticalPath);
    const float3 refracted = through * transmission + TintSpeed.rgb * preExposure * (1.0 - transmission);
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
    const float3 foamSky = ReflectedSky.SampleLevel(LinearClamp, float3(0.0, 1.0, 0.0), 4.0).rgb *
                           ReflectionSettings.x;
    const float3 foamRadiance = lerp(float3(0.43, 0.48, 0.46),
                                   min(foamSky, 1.3), 0.28) * preExposure;
    color = lerp(color, foamRadiance, foam);
    Targets output;
    // The opaque capture already includes atmospheric scattering.
    float z = RVXFroxelLogSlice(waterDepth, FogDepth.xy, uint(FogDepth.z));
    float air = FogDepth.w > 0 ? saturate(VolumetricFog.SampleLevel(LinearClamp,float3(uv,z),0).a) : 1.0;
    const float surfaceCoverage = smoothstep(0.002, 0.045, normalDepth) *
                                  (1.0 - smoothstep(0.97, 1.0, bank));
    output.color = float4(max(background + (color - background) * (air * surfaceCoverage), 0), 1);
    output.reactive = surfaceCoverage *
        saturate(0.13 + 0.40 * energy + 0.34 * foam + 0.12 * fresnel);
    return output;
}
