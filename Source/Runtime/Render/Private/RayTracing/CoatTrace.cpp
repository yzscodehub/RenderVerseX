#include "RayTracing/CoatTrace.h"

#include "RayTracing/IncidentTrace.h"
#include "Render/RayTracing/DiffuseGI.h"

#include <array>
#include <cstring>

namespace RVX
{
    namespace
    {
        constexpr uint64 RVX_COUNTER_BYTES = 256;
        // b6 is shared with the scene-hit programs. Only the coat raygen uses
        // the policy in the disabled point-light header. No light is enabled.
        struct TraceConstants
        {
            Mat4 inverseViewProjection;
            Vec4 cameraAndDistance;
            std::array<uint32,4> extentSamplesSeed;
            Vec4 environmentAndBias;
            std::array<uint32,4> disabledLightPolicy;
        };
        static_assert(offsetof(TraceConstants, extentSamplesSeed) == 80 &&
                      offsetof(TraceConstants, disabledLightPolicy) == 112 && sizeof(TraceConstants) == 128);

        RHIBufferRef Upload(IRHIDevice& device, const TraceConstants* data)
        {
            RHIBufferDesc desc;
            desc.debugName = data ? "CoatTraceConstants" : "CoatZeroCounters";
            desc.usage = data ? RHIBufferUsage::Constant : RHIBufferUsage::CopySrc;
            desc.memoryType = RHIMemoryType::Upload;
            desc.size = RVX_COUNTER_BYTES;
            auto buffer = device.CreateBuffer(desc);
            auto* mapped = buffer ? buffer->Map() : nullptr;
            if (!mapped)
                return {};
            std::memset(mapped, 0, RVX_COUNTER_BYTES);
            if (data)
                std::memcpy(mapped, data, sizeof(*data));
            return buffer->CommitMappedWrite() ? buffer : RHIBufferRef{};
        }

        bool AddCounterClear(RenderFeatureGraphBuilder& graph, IRHIDevice& device, IncidentDispatch& trace)
        {
            struct Reset
            {
                RGBufferHandle src{}, dst{};
                RHIBufferRef zero, counters;
            };
            Reset reset;
            reset.zero = Upload(device, nullptr);
            reset.counters = trace.counters;
            if (!reset.zero)
                return false;
            reset.src = graph.ImportBuffer(reset.zero, RHIResourceState::CopySource);
            reset.dst = trace.counterHandle;
            return reset.src.IsValid() && graph.AddPass<Reset>("CoatCounterClear", RenderGraphPassType::Copy,
                [reset](RenderGraphBuilder& b, Reset& d)
                {
                    d = reset;
                    b.Read(d.src, RHIResourceState::CopySource);
                    b.Write(d.dst, RHIResourceState::CopyDest);
                },
                [](const Reset& d, RenderGraphPassContext& c)
                {
                    if (c.GetBuffer(d.src) != d.zero.Get() || c.GetBuffer(d.dst) != d.counters.Get() ||
                        !c.RetainSubmissionResource(Ref<RefCounted>(d.zero)) ||
                        !c.RetainSubmissionResource(Ref<RefCounted>(d.counters)))
                    {
                        c.MarkExecutionFailed("Invalid coat counter initialization");
                        return;
                    }
                    c.Commands().CopyBuffer(d.zero.Get(),d.counters.Get(),0,0,RVX_COUNTER_BYTES);
                });
        }
    }

    bool RecordCoatTrace(RenderFeatureGraphBuilder& graph, const DiffuseGI& scene,
                         const CoatTraceRequest& r, CoatTraceOutput& output)
    {
        output = {};
        if (!r.settings.IsValid() || !graph.IsValid() || !r.context.MatchesTargetGraph(graph.GetGraph()))
            return false;
        const auto size = r.lighting.hdrSceneColorMetadata.extent;
        if (!size.IsValid() || uint64(size.width)*size.height > 0xffffffffu / (r.settings.proposals*32u))
            return false;
        const auto& context = r.context;
        const auto& view = context.view;
        const uint32 seed = uint32(context.effectTime.simulationTick) ^ (context.effectTime.deterministicSeed*0x9e3779b9u);
        const TraceConstants constants{
            view.inverseJitteredViewProjectionMatrix, Vec4(view.cameraPosition,1000.0f),
            {size.width,size.height,r.settings.proposals,seed},
            Vec4(view.textureIBLIntensity,0.002f,0.001f,2.0f),
            {0,0,uint32(r.settings.adaptive),0}};

        IncidentDispatch trace;
        trace.name = "CoatTrace";
        trace.pipeline = r.programs.trace;
        trace.table = r.programs.table;
        trace.layout = r.programs.traceLayout;
        trace.dependencies = r.programs.traceDependencies;
        trace.observer = r.observer;
        trace.response = r.route;
        trace.constants = Upload(r.device, &constants);
        const uint64 extra = r.observer ? r.observer->CaptureBytes(context) : 0;
        if (extra > 0xffffffffu - RVX_COUNTER_BYTES || (extra & 3u) != 0)
            return false;
        RHIBufferDesc desc;
        desc.size = RVX_COUNTER_BYTES + extra;
        desc.usage = RHIBufferUsage::UnorderedAccess | RHIBufferUsage::CopyDst;
        if (extra)
            desc.usage = desc.usage | RHIBufferUsage::CopySrc;
        desc.debugName = "CoatCounters";
        trace.counters = r.device.CreateBuffer(desc);
        if (!trace.counters || !trace.constants)
            return false;
        trace.constantHandle = graph.ImportBuffer(trace.constants,RHIResourceState::ConstantBuffer);
        trace.counterHandle = graph.ImportBuffer(trace.counters,RHIResourceState::Common);
        auto texture = RHITextureDesc::Texture2D(size.width,size.height,RHIFormat::RGBA16_FLOAT,
            RHITextureUsage::ShaderResource | RHITextureUsage::UnorderedAccess);
        texture.debugName = "CoatIncidentRadianceAndFirstHit";
        trace.output = graph.CreateTexture(texture);
        if (!trace.constantHandle.IsValid() || !trace.counterHandle.IsValid() || !trace.output.IsValid() ||
            !AddCounterClear(graph,r.device,trace) || !scene.RecordSecondary(graph,context,r.lighting,trace))
            return false;
        output = {trace.output,trace.counterHandle};
        return true;
    }
}
