#ifndef RVX_SCENE_GI_MATERIAL_HLSLI
#define RVX_SCENE_GI_MATERIAL_HLSLI

// One supplement per TLAS instance, in exactly the order of t8 and t9.
// The texture SRVs supply linear values, including sRGB decoding for color.
struct SceneGIMaterialRecord
{
    uint magic;
    uint sourceFlags;
    uint coatNormalEncoding;
    float occlusionStrength;
    uint4 textureIndices[2];                            // 16
    RayTracingMaterialTextureSamplingMetadata sampling[8]; // 48
    RVXTransportParameters transport;                  // 304, total 400 bytes
};

StructuredBuffer<SceneGIMaterialRecord> GISupplement : register(t17);

bool GISceneTexture(bool enabled, uint index, RayTracingMaterialTextureSamplingMetadata mapping,
                    RayTracingInstanceAlphaMetadata g, uint3 indices, float3 bary, out float4 texel RVX_SURFACE_PARAM)
{
    texel = 1.0;
    if (!enabled && index != RT_INVALID_INDEX)
        return GIInvalid(8u);
    if (!enabled)
        return true;
    if (index >= 640u || mapping.UVSet > 1u || mapping.UVSet != g.BaseColorUVSet ||
        mapping.Reserved != 0u || (mapping.SamplerFlags & ~31u) != 0u ||
        (mapping.SamplerFlags & (RT_ALPHA_WRAP_S_CLAMP | RT_ALPHA_WRAP_S_MIRROR)) ==
                                (RT_ALPHA_WRAP_S_CLAMP | RT_ALPHA_WRAP_S_MIRROR) ||
        (mapping.SamplerFlags & (RT_ALPHA_WRAP_T_CLAMP | RT_ALPHA_WRAP_T_MIRROR)) ==
                                (RT_ALPHA_WRAP_T_CLAMP | RT_ALPHA_WRAP_T_MIRROR))
        return GIInvalid(8u);
    return GISample(index, mapping, g, indices, bary, texel RVX_SURFACE_ARG);
}

bool GISceneMetadataValid(RayTracingInstanceMaterialMetadata m, RayTracingInstanceAlphaMetadata g,
                          SceneGIMaterialRecord extra)
{
    const uint textures = m.SourceTextureFlags;
    const uint modes = extra.transport.header.y;
    const bool unlit = m.ShadingModel == 2u;
    const bool thin = m.ShadingModel == 3u;
    const bool masked = (m.Flags & RT_MATERIAL_ALPHA_TEST) != 0u;
    const bool transparent = (m.Flags & RT_MATERIAL_TRANSPARENT) != 0u;
    // CPU admission limits this case to straight AlphaBlend. AnyHit owns
    // stochastic coverage; the accepted hit retains its full radiance.
    const bool alphaBlend = transparent && m.ShadingModel == 0u;
    const uint fabric = RVX_MATERIAL_TRANSPORT_ANISOTROPY | RVX_MATERIAL_TRANSPORT_SHEEN;
    if (extra.magic != 0x53474d31u || extra.sourceFlags != textures || m.SourceMaterialValid != 1u ||
        (textures & ~0x1fdfu) != 0u || (m.Flags & ~0x3ffu) != 0u || (g.Flags & ~0x1ffu) != 0u ||
        m.ShadingModel == 1u || m.ShadingModel > 3u || m.Workflow != (unlit ? 2u : 0u) ||
        unlit != ((m.Flags & RT_MATERIAL_UNLIT) != 0u) ||
        masked != ((g.Flags & RT_ALPHA_TEST_ENABLED) != 0u) || (masked && transparent) ||
        (transparent != thin && !alphaBlend) ||
        (!thin && ((textures & 0xc0u) != 0u || m.ClearcoatAndTransmission.w != 0.0)) ||
        ((textures & 1u) != 0u) != ((m.Flags & RT_MATERIAL_HAS_BASE_COLOR_TEXTURE) != 0u) ||
        ((textures & 2u) != 0u) != ((m.Flags & RT_MATERIAL_HAS_NORMAL_TEXTURE) != 0u) ||
        ((textures & 4u) != 0u) != ((m.Flags & RT_MATERIAL_HAS_METALLIC_ROUGHNESS_TEXTURE) != 0u) ||
        ((textures & 16u) != 0u) != ((m.Flags & RT_MATERIAL_HAS_EMISSIVE_TEXTURE) != 0u) ||
        m.NormalMapEncoding > RVX_NORMAL_MAP_XY_SNORM || extra.coatNormalEncoding > RVX_NORMAL_MAP_XY_SNORM ||
        ((textures & 2u) == 0u && m.NormalMapEncoding != 0u) ||
        ((textures & 0x1000u) == 0u && extra.coatNormalEncoding != 0u))
        return false;

    if (masked && (g.AlphaCutoff != m.MaterialFactors.z || g.BaseColorAlpha != m.BaseColorFactor.a ||
        ((textures & 1u) != 0u) != ((g.Flags & RT_ALPHA_HAS_BASE_COLOR_TEXTURE) != 0u) ||
        ((textures & 1u) != 0u) != ((g.Flags & RT_ALPHA_HAS_RESOLVED_BASE_COLOR_TEXTURE) != 0u)))
        return false;

    if (modes == RVX_MATERIAL_TRANSPORT_SOLID)
    {
        if (!thin || m.ClearcoatAndTransmission.w <= 0.0 || m.VolumeParameters.y <= 0.0)
            return false;
    }
    else if (modes != 0u && (m.ShadingModel != 0u || transparent ||
             ((modes & ~fabric) != 0u && modes != RVX_MATERIAL_TRANSPORT_LEAF &&
              modes != RVX_MATERIAL_TRANSPORT_SUBSURFACE && modes != RVX_MATERIAL_TRANSPORT_FIBER) ||
             (modes == RVX_MATERIAL_TRANSPORT_LEAF && (m.Flags & RT_MATERIAL_DOUBLE_SIDED) == 0u)))
        return false;

    const RVXTransportParameters p = extra.transport;
    return all(isfinite(m.BaseColorFactor)) && all(isfinite(m.EmissiveFactor)) &&
        all(isfinite(m.MaterialFactors)) && all(isfinite(m.SpecularColorAndFactor)) &&
        all(isfinite(m.ClearcoatAndTransmission)) && all(isfinite(m.VolumeParameters)) &&
        all(isfinite(m.AttenuationColor)) && isfinite(extra.occlusionStrength) &&
        extra.occlusionStrength >= 0.0 && extra.occlusionStrength <= 1.0 &&
        m.VolumeParameters.x >= 1.0 && all(m.VolumeParameters.yz >= 0.0) &&
        all(m.AttenuationColor.rgb >= 0.0) && all(m.AttenuationColor.rgb <= 1.0) &&
        all(p.grain.xzw >= 0.0) && all(p.grain.xzw <= 1.0) &&
        all(p.sheen >= 0.0) && all(p.sheen <= 1.0) && all(p.leaf >= 0.0) && all(p.leaf <= 1.0) &&
        all(p.subsurface.rgb > 0.0) && p.subsurface.a >= 0.0 && p.subsurface.a <= 1.0 &&
        all(p.fiber.rgb >= 0.0) && p.fiber.w == 0.0;
}

// Preserve the generic invalid-basis flag. The upper ten bits identify
// the physical table or interpolation check, with the first instance
// and offending value captured by GIInvalidMaterial.
bool GISceneBasis(RayTracingInstanceAlphaMetadata g, uint3 indices, float3 bary,
                  bool needTangent, out float3 N, out float3 T, out float handedness)
{
    N = 0.0;
    T = 0.0;
    handedness = 1.0;
    if (g.NormalBufferTableIndex >= 640u || (g.Flags & RT_ALPHA_HAS_NORMAL_BUFFER) == 0u)
        return GIInvalidMaterial(4u | (1u << 22u), float(g.NormalBufferTableIndex));
    uint bytes;
    GINormals[NonUniformResourceIndex(g.NormalBufferTableIndex)].GetDimensions(bytes);
    if (any(indices >= bytes / 12u))
        return GIInvalidMaterial(4u | (1u << 23u), float(bytes));
    for (uint i = 0u; i < 3u; ++i)
        N += asfloat(GINormals[NonUniformResourceIndex(g.NormalBufferTableIndex)].Load3(indices[i] * 12u)) * bary[i];
    N = RVXNormalizeShadingNormal(mul(N, (float3x3)WorldToObject3x4()));
    if (dot(N, N) < 0.5)
        return GIInvalidMaterial(4u | (1u << 24u), float(PrimitiveIndex()));

    // Orient the complete frame before applying either normal map. The
    // inverse-transpose normal already includes a possible mirrored Z axis.
    const float side = dot(N, WorldRayDirection()) > 0.0 ? -1.0 : 1.0;
    N *= side;
    if (!needTangent)
        return true;
    if (g.TangentBufferTableIndex >= 640u || (g.Flags & RT_ALPHA_HAS_TANGENT_BUFFER) == 0u)
        return GIInvalidMaterial(4u | (1u << 25u), float(g.TangentBufferTableIndex));
    GITangents[NonUniformResourceIndex(g.TangentBufferTableIndex)].GetDimensions(bytes);
    if (any(indices >= bytes / 16u))
        return GIInvalidMaterial(4u | (1u << 26u), float(bytes));
    float4 tangent = 0.0;
    for (uint j = 0u; j < 3u; ++j)
    {
        const float4 vertex = asfloat(GITangents[NonUniformResourceIndex(g.TangentBufferTableIndex)].Load4(indices[j] * 16u));
        if (!all(isfinite(vertex)) || abs(vertex.w) != 1.0)
            return GIInvalidMaterial(4u | (1u << 27u), vertex.w);
        tangent += vertex * bary[j];
    }
    const float3x3 world = (float3x3)ObjectToWorld3x4();
    const float orientation = determinant(world);
    if (!isfinite(orientation) || orientation == 0.0 || !all(isfinite(tangent)))
        return GIInvalidMaterial(4u | (1u << 28u), tangent.w);
    // Project at the original precision. A tiny transverse component
    // must be normalized by its own scale, not that of the parallel part.
    const float3 projected = cross(cross(N, mul(world, tangent.xyz)), N);
    T = RVXNormalizeShadingNormal(projected) * side;
    handedness = RVXInterpolatedHandedness(tangent.w * side * (orientation < 0.0 ? -1.0 : 1.0));
    if (dot(T, T) < 0.5)
        return GIInvalidMaterial(4u | (1u << 29u), dot(T, T));
    return true;
}

float3 GISceneMappedNormal(float3 N, float3 T, float signT, float3 texel, uint encoding, float scale)
{
    const float3 ts = RVXDecodeTangentNormal(texel, encoding, scale);
    return RVXTransportUnit(T * ts.x + signT * cross(N, T) * ts.y + N * ts.z);
}

#if RVX_SCENE_GI_SURFACE_CACHE
// Only immutable triangle attributes can be shared. Texture mapping, the
// shading basis, transport and visibility still belong to this intersection.
bool GIScenePrepareTriangle(RayTracingInstanceAlphaMetadata g, float3 bary,
                            out uint3 indices, out float3 preparedUV)
{
    indices = 0u;
    preparedUV = 0.0;
    if (g.UVBufferTableIndex >= RVX_GI_GEOMETRY_LIMIT || (g.Flags & RT_ALPHA_HAS_UV_BUFFER) == 0u)
        return GIInvalid(8u);
    const uint id = InstanceID();
    const uint primitive = PrimitiveIndex();
    RVXSurfaceTriangle prior;
    const bool found = RVXSurfaceProbe(id, primitive, prior);
    const bool reuse = RVXSurfaceReuse(id, primitive, found);
    RVXSurfaceTriangle chosen = prior;
    [branch] if (!reuse)
    {
        if (!GILoadIndices(g, chosen.indices)) return false;
        uint bytes;
        GIUVs[NonUniformResourceIndex(g.UVBufferTableIndex)].GetDimensions(bytes);
        if (bytes < 8u || any(chosen.indices >= bytes / 8u)) return GIInvalid(8u);
        chosen.uv0 = GIUVs[NonUniformResourceIndex(g.UVBufferTableIndex)].Load2(chosen.indices.x * 8u);
        chosen.uv1 = GIUVs[NonUniformResourceIndex(g.UVBufferTableIndex)].Load2(chosen.indices.y * 8u);
        chosen.uv2 = GIUVs[NonUniformResourceIndex(g.UVBufferTableIndex)].Load2(chosen.indices.z * 8u);
    }
    if (!RVXSurfaceFinish(id, primitive, found, prior, chosen, reuse)) return GIInvalid(8u);
    indices = chosen.indices;
    float2 uv = 0.0;
    uv += asfloat(chosen.uv0) * bary.x;
    uv += asfloat(chosen.uv1) * bary.y;
    uv += asfloat(chosen.uv2) * bary.z;
    if (!all(isfinite(uv))) return GIInvalid(8u);
    preparedUV = float3(uv, 1.0);
    return true;
}
#endif

// Both AnyHit routes and ClosestHit use the same instance order, index
// decoding and barycentrics. The CPU has admitted all slots against one UV set.
bool GISceneLoadHit(BuiltInTriangleIntersectionAttributes hit,
                    out RayTracingInstanceMaterialMetadata m, out RayTracingInstanceAlphaMetadata g,
                    out SceneGIMaterialRecord extra, out uint3 indices, out float3 bary
#if RVX_SCENE_GI_SURFACE_CACHE
                    , bool surfaceAllowed, out float3 preparedUV
#endif
                    )
{
#if RVX_SCENE_GI_SURFACE_CACHE
    preparedUV = 0.0;
#endif
    m = (RayTracingInstanceMaterialMetadata)0;
    g = (RayTracingInstanceAlphaMetadata)0;
    extra = (SceneGIMaterialRecord)0;
    indices = 0u;
    bary = 0.0;
    uint count, stride, geometryCount, geometryStride, extraCount, extraStride;
    GIMaterials.GetDimensions(count, stride);
    GIGeometry.GetDimensions(geometryCount, geometryStride);
    GISupplement.GetDimensions(extraCount, extraStride);
    const uint id = InstanceID();
    if (id >= count || count != geometryCount || count != extraCount ||
        stride != 288u || geometryStride != 80u || extraStride != 400u)
        return GIInvalid(1u);
    m = GIMaterials[id];
    g = GIGeometry[id];
    extra = GISupplement[id];
    if (!GISceneMetadataValid(m, g, extra))
        return GIInvalid(1u);

#if RVX_SCENE_GI_SURFACE_CACHE
    [branch] if (surfaceAllowed && m.SourceTextureFlags != 0u &&
        (m.Flags & (RT_MATERIAL_ALPHA_TEST | RT_MATERIAL_TRANSPARENT)) == 0u)
    {
        // Source retains the original index and per-texture UV fetches.
        if (GISurfaceControl.y == RVX_SURFACE_SOURCE)
            RVXSurfaceCount(40u);
        else
        {
            bary = float3(1.0 - hit.barycentrics.x - hit.barycentrics.y, hit.barycentrics);
            return GIScenePrepareTriangle(g, bary, indices, preparedUV);
        }
    }
#endif
    if (!GILoadIndices(g, indices))
        return false;
    bary = float3(1.0 - hit.barycentrics.x - hit.barycentrics.y, hit.barycentrics);
    return true;
}

bool GISceneBaseMap(RayTracingInstanceMaterialMetadata m, RayTracingInstanceAlphaMetadata g,
                    uint3 indices, float3 bary, out float4 baseMap RVX_SURFACE_PARAM)
{
    // g.BaseColorTextureTableIndex belongs to the separate shadow texture table.
    return GISceneTexture((m.SourceTextureFlags & 1u) != 0u, m.BaseColorTextureTableIndex,
                          m.BaseColorTextureSampling, g, indices, bary, baseMap RVX_SURFACE_ARG);
}

bool GISceneResolve(BuiltInTriangleIntersectionAttributes hit, out GIResolvedSurface surface, out float alpha
#if RVX_SCENE_GI_SURFACE_CACHE
                    , bool surfaceAllowed = false
#endif
                    )
{
    surface = (GIResolvedSurface)0;
    alpha = 0.0;
    RayTracingInstanceMaterialMetadata m;
    RayTracingInstanceAlphaMetadata g;
    SceneGIMaterialRecord extra;
    uint3 indices;
    float3 bary;
#if RVX_SCENE_GI_SURFACE_CACHE
    float3 preparedUV;
    if (!GISceneLoadHit(hit, m, g, extra, indices, bary, surfaceAllowed, preparedUV))
#else
    if (!GISceneLoadHit(hit, m, g, extra, indices, bary))
#endif
        return false;
    const uint flags = m.SourceTextureFlags;
    const uint modes = extra.transport.header.y;
    const bool needsBasis = (flags & 0x1002u) != 0u ||
        (modes & (RVX_MATERIAL_TRANSPORT_ANISOTROPY | RVX_MATERIAL_TRANSPORT_FIBER)) != 0u;
    float3 geometric, T;
    float signT;
    if (!GISceneBasis(g, indices, bary, needsBasis, geometric, T, signT))
        return false;

    float4 baseMap, normalMap, metalMap, emissiveMap;
    if (!GISceneBaseMap(m, g, indices, bary, baseMap RVX_SURFACE_ARG)) return false;
    if (!GISceneTexture((flags & 2u) != 0u, m.NormalTextureTableIndex,
                        m.NormalTextureSampling, g, indices, bary, normalMap RVX_SURFACE_ARG)) return false;
    if (!GISceneTexture((flags & 4u) != 0u, m.MetallicRoughnessTextureTableIndex,
                        m.MetallicRoughnessTextureSampling, g, indices, bary, metalMap RVX_SURFACE_ARG)) return false;
    if (!GISceneTexture((flags & 16u) != 0u, m.EmissiveTextureTableIndex,
                        m.EmissiveTextureSampling, g, indices, bary, emissiveMap RVX_SURFACE_ARG)) return false;

    // The t17 slot order skips emissive and ToonRamp.
    float4 maps[8];
    [unroll] for (uint k = 0u; k < 8u; ++k)
    {
        const uint bit = k == 0u ? 8u : (0x20u << k);
        if (!GISceneTexture((flags & bit) != 0u, extra.textureIndices[k / 4u][k % 4u],
                            extra.sampling[k], g, indices, bary, maps[k] RVX_SURFACE_ARG)) return false;
    }
    const float4 base = m.BaseColorFactor * baseMap;
    const float3 emission = m.EmissiveFactor.rgb * m.EmissiveFactor.a * emissiveMap.rgb;
    const float occlusion = lerp(1.0, maps[0].r, extra.occlusionStrength);
    alpha = m.BaseColorFactor.a * baseMap.a;
    RVXTransportSurface s;
    s.parameters = extra.transport;
    s.tangent = T;
    s.tangentSign = signT;
    s.normal = geometric;
    s.coatNormal = geometric;
    if ((flags & 2u) != 0u)
        s.normal = GISceneMappedNormal(geometric, T, signT, normalMap.xyz, m.NormalMapEncoding, m.MaterialFactors.w);
    if ((flags & 0x1000u) != 0u)
        s.coatNormal = GISceneMappedNormal(geometric, T, signT, maps[7].xyz, extra.coatNormalEncoding,
                                           m.ClearcoatAndTransmission.z);
    if (dot(s.normal, s.normal) < 0.5 || dot(s.coatNormal, s.coatNormal) < 0.5)
        return GIInvalidMaterial(4u | (1u << 30u), min(dot(s.normal, s.normal), dot(s.coatNormal, s.coatNormal)));
    s.baseColor = saturate(base.rgb);
    s.metallic = saturate(m.MaterialFactors.x * metalMap.b);
    s.roughness = clamp(m.MaterialFactors.y * metalMap.g, 0.04, 1.0);
    s.ior = m.VolumeParameters.x;
    s.specular = saturate(m.SpecularColorAndFactor.w * maps[3].a);
    s.specularColor = m.SpecularColorAndFactor.rgb * maps[4].rgb;
    s.coat = saturate(m.ClearcoatAndTransmission.x * maps[5].r);
    s.coatRoughness = clamp(m.ClearcoatAndTransmission.y * maps[6].g, 0.04, 1.0);
    s.transmission = saturate(m.ClearcoatAndTransmission.w * maps[1].r);
    s.thickness = m.VolumeParameters.y * maps[2].g;
    s.attenuationColor = m.AttenuationColor.rgb;
    s.attenuationDistance = m.VolumeParameters.z;
    if (!RVXTransportInputsValid(s) || !all(isfinite(base)) || occlusion < 0.0 || occlusion > 1.0)
        return GIInvalid(1u);

    surface.position = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
    surface.normal = s.normal;
    surface.materialFlags = m.Flags;
    surface.unlit = m.ShadingModel == 2u;
    if (surface.unlit)
    {
        s.baseColor = 0.0;
        surface.emission = base.rgb + emission;
    }
    else
    {
        const float3 V = RVXTransportUnit(-WorldRayDirection());
        const float cover = 1.0 - RVXTransportCoatFresnel(s.coat, dot(s.coatNormal, V));
        surface.emission = emission * cover;
        surface.diffuse = RVXTransportDiffuseResponse(s, V) * occlusion;
        if (modes == RVX_MATERIAL_TRANSPORT_SOLID)
        {
            // The two exact dielectric interfaces and measured absorption
            // are evaluated together in GITraverseSceneVolume.
            surface.transmission = cover * (1.0 - s.metallic) * s.transmission;
        }
        else if (s.transmission > 0.0)
            surface.transmission = RVXTransportTransmission(s, V, s.thickness);
    }
    surface.material = s;
    if (!RVX_IsDiffuseGIReflectance(surface.diffuse))
        return GIInvalidMaterial(16u, RVXTransportPeak(surface.diffuse));
    if (!RVX_IsDiffuseGIReflectance(surface.transmission))
        return GIInvalidMaterial(512u, RVXTransportPeak(surface.transmission));
    if (!RVX_IsDiffuseGIRadiance(surface.emission))
        return GIInvalidMaterial(1024u, RVXTransportPeak(surface.emission));
    if (!all(isfinite(surface.position)))
        return GIInvalidMaterial(4u | (1u << 31u), surface.position.x);
    return true;
}

#endif
