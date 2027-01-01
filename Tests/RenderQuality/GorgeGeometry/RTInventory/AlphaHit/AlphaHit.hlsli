// Only for the complete Gorge NativePlan. Opaque BLAS instances must bypass
// AnyHit. A masked candidate uses the same material table as GIResolve, not
// the smaller, independently numbered alpha texture table used for shadows.
bool GorgeResolveAlpha(BuiltInTriangleIntersectionAttributes hit, out float alpha, out float cutoff)
{
    alpha = cutoff = 0;
    uint count, stride, geometryCount;
    GIMaterials.GetDimensions(count,stride);
    GIGeometry.GetDimensions(geometryCount,stride);
    uint id = InstanceID();
    if (count != 887u || geometryCount != 887u || id >= count || id >= geometryCount)
        return GIInvalid(1);
    RayTracingInstanceMaterialMetadata m = GIMaterials[id];
    RayTracingInstanceAlphaMetadata g = GIGeometry[id];
    if (m.SourceMaterialValid != 1 || (m.SourceTextureFlags & ~31u) != 0 ||
        (m.ShadingModel != 2u && m.Workflow != 0u) ||
        m.ShadingModel == 1u || m.ShadingModel > 3u ||
        !all(isfinite(m.BaseColorFactor)) || !all(isfinite(m.MaterialFactors)) ||
        !all(isfinite(m.SpecularColorAndFactor)) || !all(isfinite(m.ClearcoatAndTransmission)) ||
        !all(isfinite(m.VolumeParameters)) || !all(isfinite(m.AttenuationColor))) return GIInvalid(1);
    const uint required = RT_ALPHA_TEST_ENABLED | RT_ALPHA_HAS_BASE_COLOR_TEXTURE |
                          RT_ALPHA_HAS_RESOLVED_BASE_COLOR_TEXTURE | RT_ALPHA_INDEX_FORMAT_UINT32;
    if ((m.Flags & RT_MATERIAL_ALPHA_TEST) == 0 || (m.Flags & RT_MATERIAL_TRANSPARENT) != 0 ||
        (m.Flags & RT_MATERIAL_HAS_BASE_COLOR_TEXTURE) == 0 || (m.Flags & ~511u) != 0 ||
        (g.Flags & required) != required || (g.Flags & RT_ALPHA_INDEX_FORMAT_UINT16) != 0 ||
        g.BaseColorUVSet != 0u || g.IndexBufferTableIndex != 0u || g.UVBufferTableIndex != 0u ||
        m.BaseColorTextureTableIndex >= 42u || g.BaseColorTextureTableIndex >= 6u)
        return GIInvalid(1);

    uint3 indices; if (!GILoadIndices(g,indices)) return false;
    float3 bary = float3(1-hit.barycentrics.x-hit.barycentrics.y,hit.barycentrics);
    float4 base = m.BaseColorFactor, sampled;
    if (!GISample(m.BaseColorTextureTableIndex,m.BaseColorTextureSampling,g,indices,bary,sampled)) return false;
    base *= sampled;
    alpha = base.a;
    cutoff = m.MaterialFactors.z;
    return isfinite(alpha) ? true : GIInvalid(8);
}

[shader("anyhit")]
void DiffuseGIAnyHit(inout GIPayload payload,BuiltInTriangleIntersectionAttributes hit)
{
    float alpha, cutoff;
    if (!GorgeResolveAlpha(hit,alpha,cutoff)) { payload.valid=0; return; }
    if (alpha < cutoff) IgnoreHit();
}
