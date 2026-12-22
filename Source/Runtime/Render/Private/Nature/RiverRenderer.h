#pragma once

#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "RenderContracts/NatureRenderSnapshot.h"
#include "ShaderContracts/ShaderProgramProvider.h"

namespace RVX
{
    class PipelineCache;
    // A separate renderer for sloping, flowing streams. The authored banks and
    // the water ribbon share cross-sections and never depend on a horizontal sea.
    class RiverRenderer final
    {
    public:
        RiverRenderer(IRHIDevice* device, IShaderProgramProvider* programs, PipelineCache* cache, bool reverseZ);
        [[nodiscard]] bool Record(RenderFeatureGraphBuilder& builder,
                                  const RenderPassRecordContext& context,
                                  const std::vector<RiverRenderSnapshotItem>& rivers,
                                  std::string& reason);
    private:
        bool Initialize(std::string& reason);
        IRHIDevice* m_device = nullptr;
        IShaderProgramProvider* m_programs = nullptr;
        PipelineCache* m_cache = nullptr;
        bool m_reverseZ = false;
        RHIDescriptorSetLayoutRef m_set;
        RHIPipelineLayoutRef m_layout;
        RHIPipelineRef m_pipeline;
        RHISamplerRef m_sampler;
        struct Slot
        {
            RHIBufferRef constants;
            RHIBufferRef ribbon;
            std::vector<RiverRenderPoint> profile;
        };
        std::array<Slot, RVX_MAX_FRAME_COUNT> m_slots{};
    };
}
