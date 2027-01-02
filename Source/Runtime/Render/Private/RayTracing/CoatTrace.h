#pragma once

#include "RayTracing/CoatFilter.h"

namespace RVX
{
    class DiffuseGI;

    // Remains valid only during synchronous graph setup. RenderGraph captures
    // its own references and handles, never this request or its inputs.
    struct CoatTraceRequest
    {
        const RenderPassRecordContext& context;
        const LightingOutputs& lighting;
        const CoatPipelines& programs;
        IRHIDevice& device;
        CoatSettings settings;
        RGTextureHandle route;
        std::shared_ptr<IIncidentObserver> observer;
    };

    struct CoatTraceOutput
    {
        RGTextureHandle raw;
        RGBufferHandle counters;
    };

    [[nodiscard]] bool RecordCoatTrace(RenderFeatureGraphBuilder& builder, const DiffuseGI& scene,
                                       const CoatTraceRequest& request, CoatTraceOutput& output);
}
