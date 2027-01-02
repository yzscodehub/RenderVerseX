#pragma once

#include "Render/GPUDriven/GPUCulling.h"
#include "Render/Material/MaterialSystem.h"
#include "Render/Passes/MeshPassProcessor.h"
#include "Render/Submission/OpaqueRasterSubmission.h"

#include <span>
#include <unordered_set>
#include <vector>

namespace RVX
{
    /** One graph pass, exclusively whole-texture ShaderResource reads at Pixel. */
    class OpaqueMaterialPixelReads final
    {
    public:
        template<class Resolve, class Read>
        [[nodiscard]] bool Declare(RenderResourceHandle material, Resolve resolve, Read read)
        {
            if (!material.IsValid() || !m_materials.insert(material).second)
                return true;
            const auto* data = resolve(material);
            if (!data || !data->metadataValid)
                return true; // MaterialSystem still owns the fallback decision.
            for (const auto& binding : data->textureBindings)
            {
                const auto texture = binding.texture;
                if (texture.IsValid() && m_textures.insert(texture).second && !read(texture))
                    return false;
            }
            return true;
        }

    private:
        std::unordered_set<RenderResourceHandle, RenderResourceHandleHash> m_materials;
        std::unordered_set<RenderResourceHandle, RenderResourceHandleHash> m_textures;
    };

    [[nodiscard]] inline bool SelectsOpaqueGPUGroup(
        OpaqueRasterSurfaceRoute route, SurfacePathEligibility eligibility) noexcept
    {
        return route == OpaqueRasterSurfaceRoute::AllOpaque ||
            (route == OpaqueRasterSurfaceRoute::DeferredOpaque &&
             eligibility == SurfacePathEligibility::DeferredOpaque) ||
            (route == OpaqueRasterSurfaceRoute::ForwardSpecialOpaque &&
             eligibility == SurfacePathEligibility::ForwardSpecialOpaque);
    }

    struct OpaqueGPUResourceSelection
    {
        bool hasGroups = false;
        uint64 tablePackets = 0;
    };

    [[nodiscard]] inline OpaqueGPUResourceSelection SelectOpaqueGPUResources(
        std::span<const GPUCullingDrawGroup> groups, OpaqueRasterSurfaceRoute route)
    {
        OpaqueGPUResourceSelection selection;
        for (const auto& group : groups)
        {
            if (!SelectsOpaqueGPUGroup(route, group.batchKey.pipeline.surfacePathEligibility))
                continue;
            selection.hasGroups = true;
            if (group.batchKey.usesMaterialParameterTable)
                selection.tablePackets += group.maxDrawCount;
        }
        return selection;
    }

    // Visit every selected member, not just group leaders. The material table
    // builder checks conflicting generations and normal-map policies per slot.
    template<class ResolveBasis>
    [[nodiscard]] bool CollectOpaqueTableRequests(
        std::span<const MeshPassProcessorResult> candidates,
        OpaqueRasterSurfaceRoute route, uint64 expectedCount, ResolveBasis resolveBasis,
        std::vector<MaterialParameterTableEntryRequest>& requests)
    {
        requests.clear();
        if (expectedCount > candidates.size())
            return false;
        requests.reserve(static_cast<size_t>(expectedCount));
        for (const auto& source : candidates)
        {
            if (!source.groupKey.usesMaterialParameterTable)
                continue;
            const auto eligibility = source.packet.pipelineKey.surfacePathEligibility;
            if (source.groupKey.pipeline.surfacePathEligibility != eligibility)
                return false;
            if (!SelectsOpaqueGPUGroup(route, eligibility))
                continue;
            bool allowNormalMap = false;
            if (!resolveBasis(source.packet.geometryKey.mesh, allowNormalMap))
                return false;
            requests.push_back({source.packet.materialKey.material, allowNormalMap});
        }
        return requests.size() == expectedCount;
    }
}
