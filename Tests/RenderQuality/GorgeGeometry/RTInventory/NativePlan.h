#pragma once

#include "RHI/RHIBuffer.h"
#include "Render/RayTracing/RayTracingScene.h"
#include "Render/RayTracing/RayTracingSceneManager.h"
#include "RenderContracts/RenderIdentity.h"

#include <array>
#include <cstddef>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace RVX::GorgePack
{
    // Borrowed sources, always copied from byte zero. Offset is in the
    // destination. Only a missing tangent may use the caller's zero buffer.
    struct Piece
    {
        RHIBuffer* source = nullptr;
        uint64 offset = 0;
        uint64 size = 0;
    };

    struct Plan
    {
        std::array<std::vector<Piece>, 4> parts; // index, UV0, normal, tangent
        std::array<uint64, 4> bytes{};
        std::vector<RayTracingInstanceAlphaMetadata> geometry;
    };

    inline bool Build(const RayTracingSceneManager& scene, Plan& result, std::string& error)
    {
        result = {};
        error.clear();
        const auto fail = [&](const char* message) {
            error = message;
            return false;
        };
        constexpr uint32 meshCount = 267;
        constexpr uint32 instanceCount = 887;
        constexpr uint64 limit = 64ull << 20;
        const auto& stats = scene.GetStats();
        const auto& topology = scene.GetPreparedTLASStructuralSignature();
        const auto& records = scene.GetGeometryRecords();
        const auto& materials = scene.GetMaterialRecords();
        const auto& indices = scene.GetInstanceAlphaIndexBufferTable();
        const auto& uvs = scene.GetInstanceAlphaUVBufferTable();
        const auto& normals = scene.GetInstanceAlphaNormalBufferTable();
        const auto& tangents = scene.GetInstanceAlphaTangentBufferTable();
        if (!stats.prepared || stats.skippedCount != 0 || stats.requestedBLASCount != meshCount ||
            stats.instanceCount != instanceCount || records.size() != instanceCount ||
            materials.size() != instanceCount || topology.instanceCount != instanceCount ||
            topology.records.size() != instanceCount || indices.size() != meshCount ||
            uvs.size() != meshCount || normals.size() != meshCount || tangents.size() != 264)
            return fail("Expected the complete prepared Gorge scene and four original tables");

        // An index slot identifies one whole, zero-based mesh. Do not assume
        // the other three tables have the same order, even where counts agree.
        using Flags = RayTracingInstanceAlphaMetadataFlags;
        using Material = RayTracingMaterialMetadataFlags;
        std::array<uint32, meshCount> first;
        first.fill(RVX_INVALID_INDEX);
        uint32 maskedInstances = 0;
        uint32 maskedMeshes = 0;
        for (uint32 i = 0; i < instanceCount; ++i)
        {
            const auto& g = records[i];
            const auto& t = topology.records[i];
            const auto& m = materials[i];
            const auto has = [&](Flags flag) { return HasFlag(static_cast<Flags>(g.flags), flag); };
            const bool masked = has(Flags::AlphaTestEnabled);
            const bool tangent = has(Flags::HasTangentBuffer);
            if (!t.mesh.IsValid() || t.submeshIndex != 0 || t.instanceMask == 0 ||
                t.baseColorUVSet != 0 || g.baseColorUVSet != 0 || g.indexElementOffset != 0 ||
                g.baseVertex != 0 || !has(Flags::HasIndexBuffer) || !has(Flags::IndexFormatUInt32) ||
                has(Flags::IndexFormatUInt16) || !has(Flags::HasUVBuffer) || !has(Flags::HasNormalBuffer))
                return fail("Expected one whole UInt32 triangle mesh with UV0 and normals");
            if (g.indexBufferTableIndex >= indices.size() || g.uvBufferTableIndex >= uvs.size() ||
                g.normalBufferTableIndex >= normals.size() ||
                (tangent ? g.tangentBufferTableIndex >= tangents.size()
                         : g.tangentBufferTableIndex != RVX_INVALID_INDEX) ||
                (!tangent && HasRayTracingMaterialFlag(m.flags, Material::HasNormalTexture)))
                return fail("Invalid geometry slot or missing required tangent");
            if (m.baseColorTextureSampling.uvSet || m.normalTextureSampling.uvSet ||
                m.metallicRoughnessTextureSampling.uvSet || m.emissiveTextureSampling.uvSet)
                return fail("Material uses a texture coordinate set other than UV0");
            if (masked != HasRayTracingMaterialFlag(m.flags, Material::AlphaTest) ||
                t.renderMode != (masked ? MaterialRenderMode::Masked : MaterialRenderMode::Opaque) ||
                t.maskedMetadataStatus != (masked ? RayTracingMaskedMetadataStatus::Complete
                                                  : RayTracingMaskedMetadataStatus::NotMasked) ||
                (masked && (!tangent || !has(Flags::HasBaseColorTexture) || !has(Flags::HasResolvedBaseColorTexture) ||
                            g.baseColorTextureTableIndex >= scene.GetInstanceAlphaTextureTable().size())))
                return fail("Masked material and prepared TLAS disagree");
            maskedInstances += masked ? 1u : 0u;
            auto& slot = first[g.indexBufferTableIndex];
            if (slot == RVX_INVALID_INDEX)
            {
                slot = i;
                maskedMeshes += masked ? 1u : 0u;
                continue;
            }
            const auto& other = records[slot];
            const auto& mesh = topology.records[slot];
            if (t.mesh != mesh.mesh || t.meshContentRevision != mesh.meshContentRevision ||
                t.renderMode != mesh.renderMode || other.uvBufferTableIndex != g.uvBufferTableIndex ||
                other.normalBufferTableIndex != g.normalBufferTableIndex ||
                other.tangentBufferTableIndex != g.tangentBufferTableIndex)
                return fail("Shared index table entry maps to inconsistent mesh or attributes");
        }
        if (maskedInstances != 388 || maskedMeshes != 139 || stats.alphaTestedInstanceCount != maskedInstances)
            return fail("Gorge alpha-tested population changed");

        Plan next;
        for (auto& stream : next.parts)
            stream.reserve(meshCount);
        std::unordered_set<RHIBuffer*> seen;
        seen.reserve(indices.size()+uvs.size()+normals.size()+tangents.size());
        std::unordered_set<RenderResourceHandle, RenderResourceHandleHash> meshes;
        meshes.reserve(meshCount);
        for (const uint32 row : first)
        {
            if (row == RVX_INVALID_INDEX || !meshes.insert(topology.records[row].mesh).second)
                return fail("Missing index slot or multiple index buffers for one mesh");
            const auto& g = records[row];
            const bool hole = g.tangentBufferTableIndex == RVX_INVALID_INDEX;
            const std::array<RHIBuffer*, 4> sources{
                indices[g.indexBufferTableIndex], uvs[g.uvBufferTableIndex], normals[g.normalBufferTableIndex],
                hole ? nullptr : tangents[g.tangentBufferTableIndex]};
            std::array<uint64, 4> sizes{};
            for (std::size_t k = 0; k < sources.size(); ++k)
            {
                auto* source = sources[k];
                if (k == 3 && hole)
                    sizes[k] = (sizes[1] / 8) * 16;
                else
                {
                    if (!source || !seen.insert(source).second)
                        return fail("Null or aliased source in distinct mesh streams");
                    if (!HasFlag(source->GetUsage(), RHIBufferUsage::CopySrc))
                        return fail("Geometry source was not created with CopySrc");
                    sizes[k] = source->GetSize();
                }
                if (!sizes[k] || sizes[k] % 4 || next.bytes[k] % 4 || sizes[k] > limit - next.bytes[k])
                    return fail("Invalid copy alignment, empty stream or packed buffer over 64 MiB");
                next.parts[k].push_back({source, next.bytes[k], sizes[k]});
                next.bytes[k] += sizes[k];
            }
            const uint64 vertices = sizes[1] / 8;
            if (sizes[0] % 12 || sizes[1] % 8 || sizes[2] != vertices * 12 || sizes[3] != vertices * 16)
                return fail("Expected UInt32 triangles and matching float2/float3/float4 vertex domains");
        }
        if (seen.size() != indices.size()+uvs.size()+normals.size()+tangents.size())
            return fail("Unreferenced geometry table entry");

        // One part per original index slot in every stream, including holes.
        // Keep TLAS order, all material/alpha fields and absent-tangent sentinels.
        next.geometry = records;
        for (auto& g : next.geometry)
        {
            const uint32 slot = g.indexBufferTableIndex;
            g.indexElementOffset = static_cast<uint32>(next.parts[0][slot].offset / 4);
            g.baseVertex = static_cast<uint32>(next.parts[1][slot].offset / 8);
            g.indexBufferTableIndex = 0;
            g.uvBufferTableIndex = 0;
            g.normalBufferTableIndex = 0;
            if (g.tangentBufferTableIndex != RVX_INVALID_INDEX)
                g.tangentBufferTableIndex = 0;
        }
        // Rather than relying on aggregate byte counts, verify every remap
        // against the actual source pointers of the original TLAS instance.
        for (size_t i=0; i<records.size(); ++i)
        {
            const auto& old = records[i];
            const auto& g = next.geometry[i];
            const uint32 k = old.indexBufferTableIndex;
            const auto& ip = next.parts[0][k];
            const auto& uv = next.parts[1][k];
            const auto& np = next.parts[2][k];
            const auto& tp = next.parts[3][k];
            auto* tangent = old.tangentBufferTableIndex == RVX_INVALID_INDEX
                ? nullptr : tangents[old.tangentBufferTableIndex];
            if (ip.source!=indices[k] || uv.source!=uvs[old.uvBufferTableIndex] ||
                np.source!=normals[old.normalBufferTableIndex] || tp.source!=tangent ||
                ip.offset!=uint64(g.indexElementOffset)*4 || uv.offset!=uint64(g.baseVertex)*8 ||
                np.offset!=uint64(g.baseVertex)*12 || tp.offset!=uint64(g.baseVertex)*16 ||
                g.flags!=old.flags || g.indexBufferTableIndex || g.uvBufferTableIndex || g.normalBufferTableIndex ||
                g.tangentBufferTableIndex!=(tangent ? 0u : RVX_INVALID_INDEX))
                return fail("Packed address disagrees with the prepared TLAS record");
        }
        result = std::move(next);
        return true;
    }
}
