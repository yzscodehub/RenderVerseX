#ifndef RVX_SCENE_GI_MASK_HLSLI
#define RVX_SCENE_GI_MASK_HLSLI

static const uint GI_SCENE_MASK_CANDIDATES = 116u;
static const uint GI_SCENE_MASK_SIMPLIFIED = 120u;
static const uint GI_SCENE_MASK_IGNORED = 124u;

// Count AnyHit invocations, not unique triangles or completed segments.
// A traversal can report multiple candidates per segment. The invocation
// crossing UINT_MAX poisons the entire frame even if later adds wrap.
bool GISceneCountMask(uint offset)
{
    uint previous;
    GIDiagnostics.InterlockedAdd(offset, 1u, previous);
    if (previous == 0xffffffffu)
        return GIInvalid(0x1000u);
    return true;
}

// This opt-in path skips basis and secondary texture evaluation for masked
// candidates. ClosestHit always shades the winning surface in full. Compare
// mode keeps the full validation even for candidates discarded by traversal.
bool GISceneMaskOpacity(BuiltInTriangleIntersectionAttributes hit, out float alpha)
{
    alpha = 0.0;
    RayTracingInstanceMaterialMetadata m;
    RayTracingInstanceAlphaMetadata g;
    SceneGIMaterialRecord extra;
    uint3 indices;
    float3 bary;
#if RVX_SCENE_GI_SURFACE_CACHE
    float3 unused;
    if (!GISceneLoadHit(hit, m, g, extra, indices, bary, false, unused))
#else
    if (!GISceneLoadHit(hit, m, g, extra, indices, bary))
#endif
        return false;
    float4 baseMap;
    if (!GISceneBaseMap(m, g, indices, bary, baseMap))
        return false;
    alpha = m.BaseColorFactor.a * baseMap.a;
    if (!isfinite(alpha))
        return GIInvalid(1u);
    return true;
}

bool GISceneCandidateAlpha(BuiltInTriangleIntersectionAttributes hit,
                           RayTracingInstanceMaterialMetadata m, bool masked, out float alpha)
{
    alpha = 0.0;
    const uint options = GISceneLimits.y;
    const bool audit = masked && (options & GI_SCENE_AUDIT_MASKS) != 0u;
    const bool simplified = masked && (options & GI_SCENE_OPACITY_ONLY) != 0u &&
        m.ShadingModel == 0u && (m.Flags & RT_MATERIAL_TRANSPARENT) == 0u &&
        (m.Flags & RT_MATERIAL_HAS_BASE_COLOR_TEXTURE) != 0u;
    if (audit)
    {
        if (!GISceneCountMask(GI_SCENE_MASK_CANDIDATES))
            return false;
    }
    [branch] if (simplified)
    {
        if (!GISceneMaskOpacity(hit, alpha))
            return false;
        if (audit)
        {
            if (!GISceneCountMask(GI_SCENE_MASK_SIMPLIFIED))
                return false;
        }
        if ((options & GI_SCENE_COMPARE_OPACITY) == 0u)
            return true;
    }

    GIResolvedSurface surface;
    float reference;
    if (!GISceneResolve(hit, surface, reference))
        return false;
    if (simplified && alpha != reference)
        return GIInvalid(0x2000u);
    alpha = reference;
    return true;
}

#endif
