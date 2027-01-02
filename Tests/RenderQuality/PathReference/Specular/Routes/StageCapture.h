#pragma once

#include "Render/Graph/RenderGraph.h"
#include "Render/Graph/RenderGraphExecution.h"
#include "RenderContracts/RenderFrameTypes.h"
#include "Resources/RenderSubmissionTracker.h"

#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>

namespace RVX::RouteStudy
{
    struct Plane
    {
        uint32 source, mip, width, height, bytes;
        constexpr uint32 Pitch() const { return (width*bytes+255u)&~255u; }
        constexpr uint64 Next(uint64 offset) const { return (offset+uint64(Pitch())*height+511ull)&~511ull; }
    };
    // File rows are packed. The GPU copies use padded row pitches and offsets.
#if defined(RVX_ROUTE_WEIGHTS_ONLY) && RVX_ROUTE_WEIGHTS_ONLY
    // Coverage experiments need only confidence and the resolved route plus
    // the actual constants. The full pyramid belongs to traversal diagnosis.
    inline constexpr std::array<Plane,2> Planes{{
        {4,0,1280,720,1}, {5,0,2560,1440,1}
    }};
#else
    inline constexpr std::array<Plane,11> Planes{{
        {0,0,2560,1440,4}, {1,0,2560,1440,8},
        {2,0,2560,1440,4}, {2,1,1280,720,4}, {2,2,640,360,4},
        {2,3,320,180,4}, {2,4,160,90,4}, {2,5,80,45,4},
        {3,0,1280,720,8}, {4,0,1280,720,1}, {5,0,2560,1440,1}
    }};
#endif
    static_assert(std::endian::native == std::endian::little);

    struct Snapshot final : IRenderGraphExecutionTerminalObserver
    {
        RenderFrameIdentity frame{};
        RenderViewIdentity view{};
        uint64 graph = 0, generation = 0, request = 0, completion = 0;
        std::array<std::array<uint8,1968>,14> constants{};
        uint32 seen = 0;
        RHIBufferRef readback;
        std::mutex guard;
        bool copied = false, presented = false, retired = false, failed = false, attempted = false;

        void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
        {
            const std::lock_guard lock(guard);
            if (token.count != 1 || token.points[0].domain != GPUQueueDomain::Graphics ||
                !token.points[0].value || completion || !copied || seen != 0x3fffu)
                failed = true;
            else completion = token.points[0].value;
        }
        void Cancel() noexcept
        {
            const std::lock_guard lock(guard);
            failed = true;
        }
        void OnRenderGraphAborted() noexcept override { Cancel(); }
        void OnRenderGraphDeviceLost() noexcept override { Cancel(); }
        void OnRenderGraphRetired() noexcept override
        {
            const std::lock_guard lock(guard);
            retired = true;
            Save();
        }
        void Present(const RenderViewHistoryIdentity& identity) noexcept
        {
            const std::lock_guard lock(guard);
            if (presented || !identity.IsValid() || identity.previousFrame != frame || identity.view != view)
                failed = true;
            presented = true;
            Save();
        }
        void Save() noexcept
        {
            if (failed || attempted || !presented || !retired || !completion || !copied || seen != 0x3fffu)
                return;
            attempted = true;
            const auto* data = static_cast<const uint8*>(readback->Map());
            if (!data) return;
            std::FILE* out = nullptr;
            bool ok = false;
            if (fopen_s(&out,"routes.bin","wbx") == 0 && out)
            {
                const uint64 header[]{frame.frameSequence, request, completion};
                ok = std::fwrite(header,1,sizeof(header),out) == sizeof(header);
                uint64 offset = 0;
                for (const auto& p : Planes)
                {
                    const size_t size = p.width*p.bytes;
                    for (uint32 y=0; ok && y<p.height; ++y)
                        ok = std::fwrite(data+offset+y*p.Pitch(),1,size,out)==size;
                    offset = p.Next(offset);
                }
                ok = ok && std::fwrite(constants.data(),1,sizeof(constants),out)==sizeof(constants);
                ok = std::fclose(out)==0 && ok;
            }
            readback->Unmap();
            if (ok)
            {
                std::printf("RVX_ROUTES %llu %llu %llu\n",frame.frameSequence,request,completion);
                std::fflush(stdout);
            }
        }
    };

    // Exactly one armed Color capture is permitted by this private executable.
    // The observer outlives the recording owner if retirement follows Present.
    inline std::atomic<std::shared_ptr<Snapshot>> pending{};

    template<typename Constants>
    bool RecordUpload(RGTextureHandle source, uint32 slot, const Constants& value)
    {
        static_assert(sizeof(Constants)==1968);
        auto s = pending.load();
        if (!s) return true;
        const std::lock_guard lock(s->guard);
        if (source.graphIdentity != s->graph || source.recordingGeneration != s->generation ||
            slot >= s->constants.size() || (s->seen & (1u<<slot)) || s->failed)
        {
            s->failed = true;
            return false;
        }
        s->seen |= 1u<<slot;
        std::memcpy(s->constants[slot].data(),&value,sizeof(value));
        return true;
    }
}

#ifdef RVX_ROUTE_READBACK_OWNER
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/PostProcess/SSR.h"
#include "Render/Renderer/RenderScene.h"

namespace RVX::RouteStudy
{
    struct Copy
    {
        std::shared_ptr<Snapshot> snapshot;
        std::array<RGTextureHandle,6> inputs;
        RGBufferHandle destination;
    };

    inline bool Record(RenderFeatureGraphBuilder& graph, IRHIDevice& device,
                       const RenderPassRecordContext& ctx, const SSROutput& ssr, RGTextureHandle guide)
    {
        if (!ctx.renderScene) return false;
        const auto& request = ctx.renderScene->GetCaptureRequest();
        if (request.kind != RenderFrameCaptureKind::Color) return true;
        if (!request.requestId || !ssr.halfResolutionTrace || ssr.hiZMipCount != 12 ||
            !ctx.MatchesTargetGraph(graph.GetGraph()) || ctx.featureFrameIdentity.frameSequence != ctx.identity.frameSequence ||
            !ctx.featureViewIdentity.IsValid() || ctx.featureViewIdentity.role != ViewRole::Main ||
            ctx.featureViewIdentity.subViewIndex != 0) return false;
        const std::array sources{ctx.view.depthTarget,guide,ssr.hiZPyramid,ssr.rawReflection,ssr.confidence,ssr.routeMask};
        constexpr std::array formats{RHIFormat::D32_FLOAT,RHIFormat::RGBA16_FLOAT,RHIFormat::R32_FLOAT,
                                    RHIFormat::RGBA16_FLOAT,RHIFormat::R8_UNORM,RHIFormat::R8_UNORM};
        for (size_t i=0; i<sources.size(); ++i)
        {
            if (!sources[i].IsValid() || sources[i].hasSubresourceRange ||
                !HasCurrentGraphProvenance(sources[i],ctx.identity)) return false;
            const auto* d = graph.GetGraph().GetTextureDesc(sources[i]);
            const bool half = i==3 || i==4;
            if (!d || d->format != formats[i] || d->width != (half?1280u:2560u) ||
                d->height != (half?720u:1440u) || d->mipLevels != (i==2?12u:1u) ||
                d->sampleCount != RHISampleCount::Count1 || d->arraySize != 1 || d->depth != 1 ||
                !HasFlag(d->usage,RHITextureUsage::CopySrc)) return false;
        }
        auto s = std::make_shared<Snapshot>();
        s->frame = ctx.featureFrameIdentity;
        s->view = ctx.featureViewIdentity;
        s->request = request.requestId;
        s->graph = ctx.identity.graphIdentity;
        s->generation = ctx.identity.graphRecordingGeneration;
        RHIBufferDesc desc;
        desc.size = 0;
        for (const auto& p : Planes) desc.size = p.Next(desc.size);
        desc.memoryType = RHIMemoryType::Readback;
        desc.usage = RHIBufferUsage::CopyDst;
        desc.debugName = "SSRRouteReadback";
        s->readback = device.CreateBuffer(desc);
        if (!s->readback || s->readback->GetSize() < desc.size ||
            !ctx.identity.graph->ObserveExecution(s)) return false;
        auto destination = graph.ImportBuffer(s->readback,RHIResourceState::CopyDest);
        if (!destination.IsValid()) return false;
        graph.SetExportState(destination,RHIResourceState::CopyDest);
        std::shared_ptr<Snapshot> empty;
        if (!pending.compare_exchange_strong(empty,s)) return false;
        // A depth-aspect copy requires graphics support on the Vulkan
        // validation target. Keep the other passes on their normal queues.
        return graph.AddGraphCallback("SSRRouteReadback",ctx,
            [s,sources,destination](RenderGraph& owner)
            {
                owner.AddPass<Copy>("SSRRouteReadback",RenderGraphPassType::Copy,RenderGraphQueueAffinity::Graphics,
                [s,sources,destination](RenderGraphBuilder& b, Copy& data)
                {
                    data.snapshot = s;
                    for (const auto& plane : Planes)
                    {
                        const auto i = plane.source;
                        if (!data.inputs[i].IsValid())
                            data.inputs[i] = b.Read(sources[i],RHIResourceState::CopySource);
                    }
                    data.destination = b.Write(destination,RHIResourceState::CopyDest);
                },
                [](const Copy& data, RenderGraphPassContext& c)
                {
                    const auto& snap = data.snapshot;
                    auto* dst = c.GetBuffer(data.destination);
                    const auto queue = c.Commands().GetQueueType();
                    if (dst != snap->readback.Get() ||
                        queue != RHICommandQueueType::Graphics ||
                        !c.RetainSubmissionResource(Ref<RefCounted>(snap->readback)))
                    {
                        c.MarkExecutionFailed("Invalid route readback destination");
                        return;
                    }
                    uint64 offset = 0;
                    for (const auto& p : Planes)
                    {
                        auto* src = c.GetTexture(data.inputs[p.source]);
                        if (!src)
                        {
                            c.MarkExecutionFailed("Missing SSR route source");
                            return;
                        }
                        RHIBufferTextureCopyDesc copy{};
                        copy.bufferOffset = offset;
                        copy.bufferRowPitch = p.Pitch();
                        copy.bufferImageHeight = p.height;
                        copy.textureSubresource = p.mip;
                        copy.textureRegion = {0,0,p.width,p.height};
                        c.Commands().CopyTextureToBuffer(src,dst,copy);
                        offset = p.Next(offset);
                    }
                    const std::lock_guard lock(snap->guard);
                    snap->copied = true;
                });
            });
    }
}
#endif
