#pragma once

#include "Render/Pipelines/RayTracingPipelines.h"

#include <array>
#include <string>
#include <vector>

namespace RVX
{
    struct IncidentScene;

    /** An immutable generation of physical bindings. No RenderGraph handles cross frames. */
    class SceneGIStaticTables final : public RefCounted
    {
        friend class IncidentTrace;
        friend bool PrepareSceneGITables(IRHIDevice&, IncidentScene&,
            const RayTracingPipelineDependencies&, uint64, Ref<SceneGIStaticTables>&,
            bool&, std::string&);

        [[nodiscard]] bool Matches(const IRHIDevice& device, const IncidentScene& scene,
                                   const RayTracingPipelineDependencies& deps) const;

        // The device owns the recording lifetime. This pointer is an identity only.
        const IRHIDevice* m_device = nullptr;
        uint64 m_revision = 0;
        std::array<RHIDescriptorSetLayoutRef, 3> m_setLayouts{};
        RHIPipelineLayoutRef m_layout;
        // Views retain their source textures. Descriptor snapshots themselves
        // borrow both resources and layouts, so destroy the sets first.
        std::vector<RHITextureViewRef> m_textures;
        std::array<std::vector<RHIBufferRef>, 4> m_meshBuffers;
        RHIDescriptorSetRef m_textureSet;
        RHIDescriptorSetRef m_meshSet;
    };

    [[nodiscard]] bool PrepareSceneGITables(IRHIDevice& device, IncidentScene& scene,
        const RayTracingPipelineDependencies& deps, uint64 revision,
        Ref<SceneGIStaticTables>& cached, bool& reused, std::string& error);
}
