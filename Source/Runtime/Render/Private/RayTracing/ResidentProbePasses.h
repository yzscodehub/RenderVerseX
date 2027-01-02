#pragma once

#include "Render/Graph/RenderGraph.h"

namespace RVX
{
    // Caller-supplied pipelines keep the diagnostic recipe and the shader
    // compiler out of the renderer. All references are for one device.
    struct ResidentProbeKernels
    {
        RHIPipelineLayoutRef tracePipelineLayout;
        RHIPipelineLayoutRef computePipelineLayout;
        RHIDescriptorSetLayoutRef traceLayout;
        RHIPipelineRef trace;
        RHIShaderTableRef table;
        RHIDescriptorSetLayoutRef computeLayout;
        RHIPipelineRef plan;
        RHIPipelineRef reduce;
        RHIPipelineRef resolve;
        RHIPipelineRef compact;
        RHIPipelineRef scatter;
    };

    struct ResidentProbeScene
    {
        RHIAccelerationStructureRef tlas;
        std::vector<RHIAccelerationStructureRef> bottomLevels;
        RGBufferHandle storage;
    };

    struct ResidentProbeSlice
    {
        RGBufferHandle sites;
        RGBufferHandle radiance;
        RGBufferHandle planned;
        RGBufferHandle tiles;
        uint32 first = 0;
        uint32 count = 0;
        RGBufferHandle workList{};
        bool packed = false;
        bool classify = false;
        bool speculative = false;
    };

    // All bindings are local to this definition. No callbacks capture the
    // cache owner, so a later invalidation cannot retarget a recorded pass.
    void RecordResidentProbeUpdate(RenderGraph& graph, IRHIDevice& device,
                                   const ResidentProbeKernels& kernels,
                                   const ResidentProbeScene& scene,
                                   const ResidentProbeSlice& slice);
    void RecordResidentProbeResolve(RenderGraph& graph, IRHIDevice& device,
                                    const ResidentProbeKernels& kernels,
                                    RGBufferHandle sites, RGBufferHandle radiance,
                                    RGBufferHandle output, bool available, bool validate,
                                    float32 scale, float32 fallback,
                                    RGBufferHandle classification = {});
}
