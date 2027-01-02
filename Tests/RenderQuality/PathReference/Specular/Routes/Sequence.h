#pragma once

#include "Capture.h"

namespace RVX::CoatStudy
{
    // Diagnostic only. One short counter record per accepted submission
    // captures the entire run, not just the result in the screenshot.
    class Sequence final : public IIncidentObserver
    {
        struct Stream
        {
            Stream() { if (fopen_s(&file,"sequence.bin","wbx") != 0) file = nullptr; }
            ~Stream() { if (file) std::fclose(file); }
            std::mutex lock;
            std::FILE* file = nullptr;
        };
        struct Row final : IRenderGraphExecutionTerminalObserver
        {
            std::shared_ptr<Stream> stream;
            RHIBufferRef data;
            uint64 frame = 0, tick = 0, completion = 0;
            bool copied = false, retired = false, presented = false, closed = false;

            void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
            {
                const std::lock_guard guard(stream->lock);
                if (!copied || token.count!=1 || token.points[0].domain!=GPUQueueDomain::Graphics ||
                    !token.points[0].value || completion) closed=true;
                else completion=token.points[0].value;
            }
            void OnRenderGraphAborted() noexcept override
            {
                const std::lock_guard guard(stream->lock);
                closed=true;
            }
            void OnRenderGraphDeviceLost() noexcept override { OnRenderGraphAborted(); }
            void OnRenderGraphRetired() noexcept override
            {
                const std::lock_guard guard(stream->lock);
                retired=true;
                Write();
            }
            void Accept(uint64 sequence) noexcept
            {
                const std::lock_guard guard(stream->lock);
                if (frame!=sequence || presented) closed=true;
                presented=true;
                Write();
            }
            void Write() noexcept
            {
                if (closed || !presented || !retired || !completion) return;
                closed = true;
                const auto* ptr=data->Map();
                if (!ptr) return;
                const uint64 info[]{frame,tick,completion};
                const bool done = std::fwrite(info,1,sizeof(info),stream->file)==sizeof(info) &&
                    std::fwrite(ptr,1,HeaderBytes,stream->file)==HeaderBytes;
                data->Unmap();
                if (!done) std::fputs("[error] Cannot store coat timeline\n",stderr);
            }
        };
        struct Copy { std::shared_ptr<Row> row; RGBufferHandle src{},dst{}; };
        IRHIDevice& m_device;
        Capture m_base;
        std::shared_ptr<Stream> m_stream = std::make_shared<Stream>();
        std::shared_ptr<Row> m_row;

    public:
        explicit Sequence(IRHIDevice& device) : m_device(device), m_base(device) {}
        uint64 CaptureBytes(const RenderPassRecordContext& ctx) const noexcept override
        {
            const auto size = m_base.CaptureBytes(ctx);
            return size ? size : sizeof(uint32);
        }

        bool Register(RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& ctx,
                      RGBufferHandle counters) override
        {
            if (!m_base.Register(graph,ctx,counters) || !m_stream->file || m_row) return false;
            auto row = std::make_shared<Row>();
            row->frame=ctx.identity.frameSequence;
            row->tick=ctx.effectTime.simulationTick;
            row->stream=m_stream;
            RHIBufferDesc desc;
            desc.memoryType = RHIMemoryType::Readback;
            desc.usage = RHIBufferUsage::CopyDst;
            desc.size = HeaderBytes;
            desc.debugName = "CoatSequenceRecord";
            row->data=m_device.CreateBuffer(desc);
            if (!row->data || !ctx.identity.graph->ObserveExecution(row)) return false;
            auto dst = graph.ImportBuffer(row->data,RHIResourceState::CopyDest);
            if (!dst.IsValid()) return false;
            graph.SetExportState(dst,RHIResourceState::CopyDest);
            m_row=row;
            return graph.AddGraphCallback("CoatSequence",ctx,[row,counters,dst](RenderGraph& owner)
            {
                owner.AddPass<Copy>("CoatSequence",RenderGraphPassType::Copy,RenderGraphQueueAffinity::Graphics,
                    [row,counters,dst](RenderGraphBuilder& b,Copy& d)
                    {
                        d={row,b.Read(counters,RHIResourceState::CopySource),b.Write(dst,RHIResourceState::CopyDest)};
                    },
                    [](const Copy& d,RenderGraphPassContext& c)
                    {
                        auto* src=c.GetBuffer(d.src);
                        auto* target=c.GetBuffer(d.dst);
                        if (!src || target!=d.row->data.Get() ||
                            !c.RetainSubmissionResource(Ref<RefCounted>(d.row->data)))
                        {
                            c.MarkExecutionFailed("Bad diagnostic timeline");
                            return;
                        }
                        c.Commands().CopyBuffer(src,target,0,0,HeaderBytes);
                        d.row->copied=true;
                    });
            });
        }
        void Presented(const RenderViewHistoryIdentity& id) noexcept override
        {
            m_base.Presented(id);
            if (m_row) m_row->Accept(id.previousFrame.frameSequence);
            m_row.reset();
        }
        void Abandoned(uint64 frame) noexcept override
        {
            m_base.Abandoned(frame);
            if (m_row) m_row->OnRenderGraphAborted();
            m_row.reset();
        }
    };
}
