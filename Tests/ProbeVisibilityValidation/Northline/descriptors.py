"""Rebalance the isolated Bay diffuse-GI descriptor tables."""

TEXTURES = 64
# Keep the geometry span adjacent to textures and the original UAV tail.
TABLES = (
    ("GIIndices", 74, 192),
    ("GIUVs", 266, 192),
    ("GINormals", 458, 192),
    ("GITangents", 650, 128),
)


def replace(source, before, after):
    if source.count(before) != 1:
        raise ValueError(f"Missing or ambiguous Bay descriptor hook: {before[:80]}")
    return source.replace(before, after)


def capacities():
    return ",".join(str(count) for _, _, count in TABLES)


def transform(path, source):
    if path.name == "RayTracingPipelines.cpp":
        source = replace(source,
            "bindings.AddBinding(10, RHIBindingType::SampledTexture, visibility, 256);",
            f"bindings.AddBinding(10,RHIBindingType::SampledTexture,visibility,{TEXTURES});")
        geometry = "\n    ".join(
            f"bindings.AddBinding({slot},RHIBindingType::ShaderResourceBuffer,visibility,{count});"
            for _, slot, count in TABLES
        )
        return replace(source,
            "for (uint32 slot : {266u, 394u, 522u, 650u})\n"
            "        bindings.AddBinding(slot, RHIBindingType::ShaderResourceBuffer, visibility, 128);",
            geometry)
    if path.name == "IncidentTrace.cpp":
        source = replace(source, "for (uint32 i = 0; i < 256; ++i)",
                         f"for (uint32 i = 0; i < {TEXTURES}; ++i)")
        slots = ", ".join(str(slot) for _, slot, _ in TABLES)
        source = replace(source, "constexpr std::array<uint32, 4> slots{266, 394, 522, 650};",
                         f"constexpr std::array<uint32, 4> slots{{{slots}}};\n"
                         f"        constexpr std::array<uint32, 4> capacities{{{capacities()}}};")
        return replace(source, "for (uint32 i = 0; i < 128; ++i)",
                       "for (uint32 i = 0; i < capacities[t]; ++i)")
    if path.name != "DiffuseGI.cpp":
        raise ValueError(path)

    source = replace(source,
        "if (material.sourceMaterialValid!=1 || (material.sourceTextureFlags & ~31u)!=0 ||",
        "if (material.sourceMaterialValid!=1 ||\n"
        """                ((material.sourceTextureFlags & ~31u)!=0 &&
                 (material.sourceTextureFlags!=0x1c0cu ||
                  (material.flags & (static_cast<uint32>(RayTracingMaterialMetadataFlags::AlphaTest) |
                                     static_cast<uint32>(RayTracingMaterialMetadataFlags::Transparent)))!=0 ||
                  material.clearcoatAndTransmission.w!=0.0f)) ||""")
    source = replace(source, "if(ids.size()>256)", f"if(ids.size()>{TEXTURES})")
    return replace(source, "if(tables[table]->size()>128)",
        f"constexpr std::array<uint32,4> capacities{{{capacities()}}};\n"
        "            if(tables[table]->size()>capacities[table])")


def ray_source(source, *, coverage=False, motion=False, layers=False):
    if layers and (not coverage or motion):
        raise ValueError("Layer contacts require stationary coverage")
    if motion and not coverage:
        raise ValueError("Cart witnesses require the coverage variant")
    source = replace(source, "Texture2D<float4> GITextures[256] : register(t10);",
                     f"Texture2D<float4> GITextures[{TEXTURES}] : register(t10);")
    source = replace(source, "if (index >= 256 ||", f"if (index >= {TEXTURES} ||")
    old_slots = (266, 394, 522, 650)
    bounds = ("g.IndexBufferTableIndex", "geometry.UVBufferTableIndex",
              "g.NormalBufferTableIndex", "g.TangentBufferTableIndex")
    for (name, slot, count), old_slot, bound in zip(TABLES, old_slots, bounds, strict=True):
        source = replace(source, f"ByteAddressBuffer {name}[128] : register(t{old_slot});",
                         f"ByteAddressBuffer {name}[{count}] : register(t{slot});")
        source = replace(source, f"{bound} >= 128", f"{bound} >= {count}")

    source = replace(source, "    float4 GIEnvironmentAndBias; // intensity, normal bias, ray min T, depth clear",
        """    float4 GIEnvironmentAndBias; // intensity, normal bias, ray min T, depth clear
    float4 BayPositionRange;
    float4 BayColorPower;
    float4 BayAxisInner;
    float4 BayCenterOuter;
    uint4 BayJob;
    uint4 BayMeta;""")
    if coverage:
        source = replace(source, "    uint4 BayMeta;", """    uint4 BayMeta;
    float4 BayClipX;
    float4 BayClipY;
    float4 BayClipW;""")
        source = replace(source, "Texture2D<float4> GIReceiverResponse : register(t779);",
                         "Texture2D<float4> GIReceiverResponse : register(t779);\n"
                         "Texture2D<uint> BayMaterial : register(t782);")
    source = replace(source, "static const uint GI_TRANSMISSION = 2u;",
        "static const uint GI_TRANSMISSION = 2u;\nstatic const uint GI_UNSUPPORTED = 3u;")
    source = replace(source, '[shader("anyhit")]', '''// The known out-of-contract material blocks a secondary ray without
// contributing an invented diffuse response. Let GIResolve check every other hit.
bool GIBayUnsupportedMaterial()
{
    uint count, stride, geometryCount;
    GIMaterials.GetDimensions(count, stride);
    GIGeometry.GetDimensions(geometryCount, stride);
    const uint id = InstanceID();
    if (id >= count || id >= geometryCount) return false;
    const RayTracingInstanceMaterialMetadata material = GIMaterials[id];
    return material.SourceMaterialValid == 1u &&
           material.ShadingModel != 1u && material.ShadingModel <= 3u &&
           (material.Flags & (RT_MATERIAL_ALPHA_TEST | RT_MATERIAL_TRANSPARENT)) == 0u &&
           material.ClearcoatAndTransmission.w == 0.0 &&
           material.SourceTextureFlags == 0x1c0cu;
}

[shader("anyhit")]''')
    source = replace(source, "    GIResolvedSurface surface; float alpha;",
                     "    if (GIBayUnsupportedMaterial()) return;\n    GIResolvedSurface surface; float alpha;")
    source = replace(source, "    if (payload.valid==0) return;",
        """    if (payload.valid==0) return;
    if (GIBayUnsupportedMaterial())
    {
        payload.position = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
        payload.normal = 0;
        payload.transport = 0;
        payload.emission = 0;
        payload.hit = GI_UNSUPPORTED;
        payload.valid = 1;
        return;
    }""")
    source = replace(source, "    const bool transmissive = any(surface.transmission > 0);",
        """    const bool transmissive = any(surface.transmission > 0) ||
        (GIMaterials[InstanceID()].Flags & RT_MATERIAL_TRANSPARENT) != 0;""")
    if motion:
        # Bay integrates only light from the selected inspection spot. Its
        # hit payload has three unused emission components. Reuse exactly
        # those 12 bytes for instance ID and full material identity.
        source = replace(source, "    float3 emission;\n    uint hit;",
                         "    uint3 sourceIdentity;\n    uint hit;")
        for assignment in ("payload.emission = 0;", "payload.emission = surface.emission;"):
            source = replace(source, assignment,
                "payload.sourceIdentity = uint3(InstanceID(), GIMaterials[InstanceID()].MaterialId);")
    if layers:
        # The RGB spot estimator never reads emission. Keep the DXR payload
        # at 56 bytes, using those words for instance/triangle, t and roughness.
        source = replace(source, "    float3 emission;\n    uint hit;",
                         "    uint3 contact;\n    uint hit;")
        source = replace(source, "    float3 transmission;\n};",
                         "    float3 transmission;\n    float hitRoughness;\n};")
        source = replace(source, "    float3 view = -WorldRayDirection();",
                         "    surface.hitRoughness = roughness;\n    float3 view = -WorldRayDirection();")
        source = replace(source, '[shader("closesthit")]',
            """uint BayContact(float alpha)
{
    // 160 pinned instances, fewer than 2^21 triangles in the whole scene.
    // Keep the sampled alpha category only until accounting in raygen.
    const uint band = !(alpha >= 0 && alpha <= 1) ? 3 : alpha == 0 ? 0 : alpha == 1 ? 2 : 1;
    return InstanceID() | (uint(HitKind() == HIT_KIND_TRIANGLE_FRONT_FACE) << 8)
                        | (PrimitiveIndex() << 9) | (band << 30);
}

[shader("closesthit")]""")
        source = replace(source, "payload.emission = 0;",
                         "payload.contact = uint3(BayContact(1.0),asuint(RayTCurrent()),0);")
        source = replace(source, "payload.emission = surface.emission;",
                         "payload.contact = uint3(BayContact(alpha),asuint(RayTCurrent()),asuint(surface.hitRoughness));")
    marker = "// Opt-in experiment cooked by CookRoomGIMIS"
    if source.count(marker) != 1:
        raise ValueError("Cannot locate the end of the stock diffuse-GI hit shaders")
    return source[:source.index(marker)] + '#include "BayRay.hlsli"\n'
