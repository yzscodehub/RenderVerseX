#ifndef RVX_RASTER_TRANSPORT_HLSLI
#define RVX_RASTER_TRANSPORT_HLSLI

// Direct V3 pixel adapter. DefaultLit owns all resources, normal decoding,
// texture sampling and front-face correction. No second material table.
RVXTransportSurface RVXMakeRasterTransport(ResolvedForwardSurfaceData surface)
{
    RVXTransportSurface s;
    s.normal = surface.normal;
    s.coatNormal = surface.clearcoatNormal;
    s.tangent = surface.transportTangent.xyz;
    s.tangentSign = RVXInterpolatedHandedness(surface.transportTangent.w);
    s.baseColor = saturate(surface.baseColor.rgb);
    s.metallic = saturate(surface.metallic);
    s.roughness = clamp(surface.roughness, 0.04, 1.0);
    s.ior = surface.material.ThinTransmissionParams.y;
    s.specular = saturate(surface.specularFactor);
    s.specularColor = max(surface.specularColor, 0.0);
    s.coat = saturate(surface.clearcoatFactor);
    s.coatRoughness = clamp(surface.clearcoatRoughness, 0.04, 1.0);
    s.transmission = surface.material.ThinTransmissionParams.x;
    s.thickness = surface.material.ThinTransmissionParams.z;
    s.attenuationColor = surface.material.AttenuationColor.rgb;
    s.attenuationDistance = surface.material.ThinTransmissionParams.w;
    s.parameters = MaterialTransport;
    return s;
}

bool RVXRasterTransportSupported(ResolvedForwardSurfaceData surface, bool solidDraw)
{
    const uint flags = MaterialTransport.header.y;
    if (solidDraw)
    {
        return flags == RVX_MATERIAL_TRANSPORT_SOLID &&
               surface.material.ShadingModel == MATERIAL_SHADING_MODEL_THIN_TRANSMISSION &&
               surface.material.Workflow == MATERIAL_WORKFLOW_METALLIC_ROUGHNESS &&
               (surface.material.BlendMode == MATERIAL_BLEND_ALPHA ||
                surface.material.BlendMode == MATERIAL_BLEND_PREMULTIPLIED) &&
               surface.material.ThinTransmissionParams.x > 0.0 &&
               surface.material.ThinTransmissionParams.y >= 1.0 &&
               surface.material.ThinTransmissionParams.z > 0.0 &&
               RVXTransportInputsValid(RVXMakeRasterTransport(surface));
    }
    const uint fabric = RVX_MATERIAL_TRANSPORT_ANISOTROPY | RVX_MATERIAL_TRANSPORT_SHEEN;
    const bool leaf = flags == RVX_MATERIAL_TRANSPORT_LEAF;
    // Non-guarded and OIT exports cannot establish a solid exit.
    if ((flags & RVX_MATERIAL_TRANSPORT_SOLID) != 0u || flags == 0u ||
        ((flags & ~fabric) != 0u && !leaf &&
         flags != RVX_MATERIAL_TRANSPORT_SUBSURFACE && flags != RVX_MATERIAL_TRANSPORT_FIBER) ||
        (leaf && surface.material.DoubleSided == 0u) ||
        surface.material.ShadingModel != MATERIAL_SHADING_MODEL_STANDARD_LIT ||
        surface.material.Workflow != MATERIAL_WORKFLOW_METALLIC_ROUGHNESS ||
        (surface.material.BlendMode != MATERIAL_BLEND_OPAQUE &&
         surface.material.BlendMode != MATERIAL_BLEND_MASKED) ||
        surface.material.ThinTransmissionParams.x != 0.0 ||
        (surface.material.TextureFlags & (MATERIAL_TEXTURE_TRANSMISSION | MATERIAL_TEXTURE_THICKNESS)) != 0u)
        return false;
    return RVXTransportInputsValid(RVXMakeRasterTransport(surface));
}

float3 RVXTransportBiasNormal(float3 geometricNormal, float3 toLight)
{
    // Orient shadow-map bias toward the source even for reverse illumination.
    return dot(geometricNormal, toLight) < 0.0 ? -geometricNormal : geometricNormal;
}

float3 RVXRasterLocalLights(RVXTransportSurface s, float3 V, PSInput input,
                             float3 geometricNormal, bool receivesShadow)
{
    const uint cell = ResolveClusterIndex(input.Position, input.WorldPos);
    const bool clustered = cell != RVX_INVALID_CLUSTER_INDEX;
    GPUCluster cluster = (GPUCluster)0;
    if (clustered)
        cluster = ClusterData[cell];
    const uint pointCount = min(NumPointLights, 256u);
    const uint spotCount = min(NumSpotLights, 128u);
    const uint count = clustered ? min(cluster.count, RVX_MAX_CLUSTERED_LIGHTS_PER_PIXEL)
                                 : pointCount + spotCount;
    float3 total = 0.0;
    [loop]
    for (uint i = 0u; i < count; ++i)
    {
        uint kind = i < pointCount ? 0u : 1u;
        uint index = i < pointCount ? i : i - pointCount;
        if (clustered)
        {
            const uint packedIndex = ClusterLightIndices[cluster.offset + i];
            kind = packedIndex >> 16u;
            index = packedIndex & 0xffffu;
        }
        float3 L;
        float3 incident;
        if (kind == 0u && index < NumPointLights)
        {
            const PointLight source = PointLights[index];
            const float3 offset = source.position - input.WorldPos;
            const float distanceToLight = length(offset);
            if (distanceToLight <= 0.0 || distanceToLight >= source.range)
                continue;
            L = offset / distanceToLight;
            const float visibility = receivesShadow ? RVX_SamplePointLocalShadow(
                source, input.WorldPos, RVXTransportBiasNormal(geometricNormal, L)) : 1.0;
            incident = source.color * source.intensity *
                (AttenuatePoint(distanceToLight, source.range) * saturate(visibility));
        }
        else if (kind == 1u && index < NumSpotLights)
        {
            const SpotLight source = SpotLights[index];
            const float3 offset = source.position - input.WorldPos;
            const float distanceToLight = length(offset);
            if (distanceToLight <= 0.0 || distanceToLight >= source.range)
                continue;
            L = offset / distanceToLight;
            const float cone = AttenuateSpot(-L, RVXTransportUnit(source.direction),
                                             source.innerConeAngle, source.outerConeAngle);
            if (cone <= 0.0)
                continue;
            const float visibility = receivesShadow ? RVX_SampleSpotLocalShadow(
                source, input.WorldPos, RVXTransportBiasNormal(geometricNormal, L)) : 1.0;
            incident = source.color * source.intensity *
                (AttenuatePoint(distanceToLight, source.range) * cone * saturate(visibility));
        }
        else
        {
            continue;
        }
        total += RVXDirectSum(RVXEvaluateTransport(s, V, L)) * incident;
    }
    return total;
}

// The existing environment and SSR guide have one roughness coordinate.
// Preserve GGX slope area for this isotropic prefilter approximation. Only
// the explicit lights above evaluate the oriented two-axis distribution.
float RVXRasterPrefilterRoughness(RVXTransportSurface s)
{
    const uint flags = s.parameters.header.y;
    if ((flags & RVX_MATERIAL_TRANSPORT_FIBER) != 0u)
    {
        float2 widths = clamp(s.parameters.grain.zw, 0.04, 1.0);
        return sqrt(widths.x * widths.y);
    }
    if ((flags & RVX_MATERIAL_TRANSPORT_ANISOTROPY) == 0u || s.parameters.grain.x == 0.0)
        return s.roughness;
    float a = PerceptualRoughnessToAlpha(s.roughness);
    float k = saturate(s.parameters.grain.x);
    return sqrt(sqrt(a * lerp(a, 1.0, k * k)));
}

RVXLayeredIndirectSpecular RVXRasterIndirectSpecular(
    RVXTransportSurface s, float3 V, float3 f0, float roughness, float materialAO, float screenAO,
    bool textureIBL, float2 baseBrdf, float2 coatBrdf, float3 baseRadiance, float3 coatRadiance)
{
    const float nv = dot(s.normal, V);
    const float cv = dot(s.coatNormal, V);
    const float3 sheen = RVXTransportSheenColor(s.parameters);
    float3 baseScale = (1.0 - sheen * RVXTransportVelvet(nv, s.parameters.sheen.w)) *
                       RVXTransportFiberAttenuation(s.parameters);
    if (nv <= 0.0)
        baseScale = 0.0;
    // The shared lobe selector already applies outgoing coat attenuation
    // when the coat faces V. A hidden coat has no reflected contribution.
    if (cv <= 0.0)
        baseScale *= 1.0 - RVXTransportCoatFresnel(s.coat, cv);
    return RVX_EvaluateLayeredIndirectSpecular(s.normal, s.coatNormal, V,
        f0 * baseScale, ComputeSpecularF90(s.metallic, s.specular) * baseScale,
        roughness, cv > 0.0 ? s.coat : 0.0, s.coatRoughness, materialAO, screenAO,
        textureIBL, baseBrdf, coatBrdf, baseRadiance, coatRadiance);
}

float3 RVXRasterDiffuseEnvironment(float3 N)
{
    if (IBLTextureParams.x > 0.5)
        return IrradianceTexture.SampleLevel(IBLLinearClampSampler, N, 0.0).rgb *
               (IBLTextureParams.z * INV_PI);
    // Constant ambient is already E/pi.
    return IBLDiffuseAmbient.rgb * IBLDiffuseAmbient.a;
}

float4 RVXShadeRasterTransport(PSInput input, ResolvedForwardSurfaceData surface,
    RVXLayeredIndirectSpecular specular, float3 V, float sunVisibility, float preExposure,
    out float3 diffuseBaseline, out float3 diffuseResponse)
{
    const RVXTransportSurface s = RVXMakeRasterTransport(surface);
    const float3 toSun = RVXTransportUnit(-LightDirection);
    float3 direct = RVXDirectSum(RVXEvaluateTransport(s, V, toSun)) *
        DirectionalLightColor * (DirectionalLightIntensity * saturate(sunVisibility));
    direct += RVXRasterLocalLights(s, V, input, surface.transportGeometricNormal,
                                  input.ReceivesShadowValue > 0.5);

    const float nv = saturate(dot(s.normal, V));
    const float cover = 1.0 - RVXTransportCoatFresnel(s.coat, dot(s.coatNormal, V));
    const float3 response = RVXTransportDiffuseResponse(s, V);
    const float3 incident = RVXRasterDiffuseEnvironment(s.normal);
    const float screenAO = SampleScreenSpaceAmbientOcclusion(input.Position);
    const float materialAO = saturate(surface.occlusion);
    const float3 ambient = RVX_ApplyIndirectDiffuseAmbientOcclusion(
        response * (incident * materialAO + max(IBLTextureParams.w, 0.0)), screenAO);

    // Neither back-hemisphere light nor cloth reflection is replaced by
    // a front-hemisphere diffuse GI sample. Keep both outside its baseline.
    float3 extra = 0.0;
    const uint flags = s.parameters.header.y;
    if (nv > 0.0 && (flags & (RVX_MATERIAL_TRANSPORT_LEAF | RVX_MATERIAL_TRANSPORT_SUBSURFACE)) != 0u)
    {
        const float scatter = (1.0 - RVXTransportPeak(RVXTransportFresnel(s, nv))) *
                              (1.0 - s.metallic) * cover;
        extra = RVXRasterDiffuseEnvironment(-s.normal) * scatter *
                RVXTransportDiffuseShare(s, nv, nv, true);
    }
    if (nv > 0.0 && (flags & RVX_MATERIAL_TRANSPORT_SHEEN) != 0u)
    {
        // Cosine average of the incident velvet factor under constant
        // radiance: 2 integral_0^1 x (1-x)^k dx = 2 / ((k+1)(k+2)).
        const float r = saturate(s.parameters.sheen.w);
        const float mean = lerp(0.25 * r, 1.0, lerp(1.0 / 21.0, 1.0 / 3.0, r));
        extra += incident * RVXTransportSheenColor(s.parameters) *
                 (cover * RVXTransportVelvet(nv, r) * mean);
    }
    extra = RVX_ApplyIndirectDiffuseAmbientOcclusion(extra * materialAO, screenAO);
    diffuseBaseline = RVXApplyVolumetricSurfaceExtinction(
        input.Position, input.WorldPos, ambient * preExposure);
    diffuseResponse = RVXApplyVolumetricSurfaceExtinction(input.Position, input.WorldPos, response);
    const float3 radiance = direct + ambient + extra + specular.total + surface.emissive * cover;
    return float4(RVXApplyVolumetricSurfaceExtinction(
        input.Position, input.WorldPos, radiance * preExposure), surface.baseColor.a);
}

// Screen-space receiver approximation AFTER the exact same-object exit.
// Solve z(t)/w(t) = sampled device depth on the outgoing world-space ray.
// Reject an off-screen ray or an unstable depth iteration. Neither case
// licenses an unshifted fetch or changes the path measured inside the box.
bool RVXSolidBackgroundUV(RVXSolidExit hit, float2 extent, float lod, out float2 colorUV)
{
    colorUV = 0.0;
    float2 rasterUV;
    if (!RVXProjectTransmissionCandidate(
            ViewProjection, hit.position, extent, OpaqueSceneColorUVTransform.z, rasterUV))
        return false;
    const float4 origin = mul(ViewProjection, float4(hit.position, 1.0));
    const float4 delta = mul(ViewProjection, float4(hit.direction, 0.0));
    const float exitDepth = origin.z / origin.w;
    const bool reversed = ReverseZ > 0.5;
    const float slope = delta.z * origin.w - origin.z * delta.w;
    if (!all(isfinite(delta)) || !isfinite(exitDepth) || exitDepth < 0.0 || exitDepth > 1.0 ||
        !isfinite(slope) || (reversed ? slope >= 0.0 : slope <= 0.0))
        return false;
    const float canonicalExit = RVXCanonicalTransmissionDepth(exitDepth, reversed);
    const float2 margin = 0.5 / extent;
    [loop] for (uint iteration = 0u; iteration < 6u; ++iteration)
    {
        // Level zero stores nearest canonical depth over the guarded base
        // texel. Use it to locate a candidate, never to certify its filter.
        const int2 texel = int2(rasterUV * extent);
        const float depth = TransmissionDepthPyramidTexture.Load(int3(texel, 0));
        if (!RVXTransmissionDepthBehindExit(depth, canonicalExit, false))
            return false;
        float4 projected;
        if (depth == 1.0 && delta.w > 1.0e-5)
        {
            // Clear depth: project the outgoing direction at infinity.
            projected = delta;
        }
        else
        {
            const float target = reversed ? 1.0 - depth : depth;
            const float denominator = delta.z - target * delta.w;
            if (denominator == 0.0)
                return false;
            const float t = (target * origin.w - origin.z) / denominator;
            if (!isfinite(t) || t <= 0.0)
                return false;
            projected = origin + t * delta;
        }
        if (projected.w <= 1.0e-5 || !all(isfinite(projected)))
            return false;
        const float2 nextUV = RVXTransmissionClipUV(projected, OpaqueSceneColorUVTransform.z);
        if (any(nextUV < margin) || any(nextUV > 1.0 - margin))
            return false;
        if (all(abs(nextUV - rasterUV) * extent <= 0.25))
        {
            // Depth stays in raster coordinates. Check all bilinear taps
            // on both trilinear levels before applying the stable-color shift.
            const float nearest = RVXSampleTransmissionDepthPyramid(
                TransmissionDepthPyramidTexture, nextUV, lod);
            if (!RVXTransmissionDepthBehindExit(nearest, canonicalExit, false))
                return false;
            colorUV = nextUV + OpaqueSceneColorUVTransform.xy;
            return all(isfinite(colorUV)) && all(colorUV >= margin) && all(colorUV <= 1.0 - margin);
        }
        rasterUV = nextUV;
    }
    return false;
}

float3 RVXRasterSolidTransmission(PSInput input, ResolvedForwardSurfaceData surface, RVXSolidBox box)
{
    const RVXTransportSurface s = RVXMakeRasterTransport(surface);
    if (s.transmission <= 0.0 || s.metallic >= 1.0)
        return 0.0;
    RVXSolidExit hit;
    if (!RVXTraceSolidBox(box, CameraPosition, input.WorldPos, s.ior, hit))
        return 0.0;

    uint w, h, levels, depthWidth, depthHeight, depthLevels;
    OpaqueSceneColorPyramidTexture.GetDimensions(0u, w, h, levels);
    TransmissionDepthPyramidTexture.GetDimensions(0u, depthWidth, depthHeight, depthLevels);
    if (w == 0u || h == 0u || levels == 0u || levels > 17u ||
        w != depthWidth || h != depthHeight || levels != depthLevels)
        return 0.0;
    const float lod = s.roughness * s.roughness * float(levels - 1u);
    float2 colorUV;
    if (!RVXSolidBackgroundUV(hit, float2(w, h), lod, colorUV))
        return 0.0;
    const float3 background = OpaqueSceneColorPyramidTexture.SampleLevel(
        IBLLinearClampSampler, colorUV, lod).rgb;
    if (!RVXSolidFinite(background) || any(background < 0.0))
        return 0.0;

    // The background already contains producer pre-exposure and fog.
    // The surface shader owns reflection and reserves the transmitted
    // fraction. The trace includes both dielectric Fresnel losses, so
    // do not apply the thin-sheet Fresnel or mix in another reflection.
    const float3 V = RVXTransportUnit(CameraPosition - input.WorldPos);
    const float cover = (1.0 - RVXTransportCoatFresnel(s.coat, dot(V, hit.entryNormal))) *
                        (1.0 - RVXTransportCoatFresnel(s.coat, dot(hit.direction, hit.exitNormal)));
    const float3 absorption = RVXVolumeTransmittance(
        s.attenuationColor, s.attenuationDistance, hit.pathLength);
    return background * absorption *
           (hit.transmission * saturate(s.transmission) * (1.0 - s.metallic) * cover);
}

#endif
