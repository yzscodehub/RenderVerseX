#pragma once

#include "RayTracing/IncidentObserver.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Graph/RenderGraphExecution.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Renderer/RenderScene.h"
#include "Resources/RenderSubmissionTracker.h"
#include "StageBindings.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>

namespace RVX::CoatStudy
{
    constexpr uint64 GridBytes = 640ull * 360ull * 112ull;
    constexpr uint64 HeaderBytes = 256;

    // Retirement and presentation can be observed in either order. Neither
    // alone is sufficient authority to publish a screenshot measurement.
    struct Snapshot final : IRenderGraphExecutionTerminalObserver
    {
        uint64 sequence = 0;
        uint64 request = 0;
        RHIBufferRef readback;
        uint64 completion = 0;
        bool copied = false;
        bool retired = false;
        bool presented = false;
        bool failed = false;
        bool saved = false;
        std::mutex guard;

        void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
        {
            const std::lock_guard lock(guard);
            if (token.count != 1 || token.points[0].domain != GPUQueueDomain::Graphics ||
                completion || !token.points[0].value)
                failed = true;
            else
                completion = token.points[0].value;
        }

        void OnRenderGraphAborted() noexcept override { Cancel(); }
        void OnRenderGraphDeviceLost() noexcept override { Cancel(); }

        void OnRenderGraphRetired() noexcept override
        {
            const std::lock_guard lock(guard);
            retired = true;
            TrySave();
        }

        void Present(uint64 frame) noexcept
        {
            const std::lock_guard lock(guard);
            if (frame != sequence || presented) failed = true;
            presented = true;
            TrySave();
        }

        void Cancel() noexcept
        {
            const std::lock_guard lock(guard);
            failed = true;
        }

        void TrySave() noexcept
        {
            if (failed || saved || !retired || !presented || !completion || !copied || !readback)
                return;
            const auto* data = readback->Map();
            if (!data)
                return;
            const std::array<uint64,3> key{sequence,request,completion};
            std::array<uint32,64> words{};
            std::memcpy(words.data(),data,HeaderBytes);
            std::FILE* file = nullptr;
            if (fopen_s(&file,"retrace.bin","wbx")==0 && file)
            {
                saved = std::fwrite(key.data(),sizeof(uint64),key.size(),file)==key.size() &&
                        std::fwrite(data,1,HeaderBytes+GridBytes,file)==HeaderBytes+GridBytes;
                saved = std::fclose(file)==0 && saved;
            }
            readback->Unmap();
            if (saved)
            {
                std::printf("RVX_RETRACE %llu %llu %llu",sequence,request,completion);
                for (const auto word : words)
                    std::printf(" %u",word);
                std::printf("\n");
                std::fflush(stdout);
            }
        }
    };

    class Capture final : public IIncidentObserver
    {
    public:
        explicit Capture(IRHIDevice& device) : m_device(device) {}

        uint64 CaptureBytes(const RenderPassRecordContext& ctx) const noexcept override
        {
            return ctx.renderScene &&
                   ctx.renderScene->GetCaptureRequest().kind == RenderFrameCaptureKind::Color ? GridBytes : 0;
        }

        bool Register(RenderFeatureGraphBuilder& graph, const RenderPassRecordContext& ctx,
                      RGBufferHandle counters) override
        {
            struct JournalFields
            {
                Mat4 inverseVP;
                Vec4 eyeAndDistance;
                std::array<uint32,4> settings;
            };
            static_assert(sizeof(JournalFields)==96 && offsetof(JournalFields,settings)==80);
            const auto& view = ctx.view;
            const uint64 sequence = ctx.identity.frameSequence;
            const auto tick = ctx.effectTime.simulationTick;
            const auto size = ctx.featureFrameIdentity;
            const auto* desc = graph.GetGraph().GetTextureDesc(view.depthTarget);
            if (!ctx.renderScene || !desc || desc->width!=2560u || desc->height!=1440u || m_offer ||
                size.frameSequence != sequence || ctx.diffuseGISamplesPerPixel!=4)
                return false;
            const JournalFields data{
                view.inverseJitteredViewProjectionMatrix, Vec4(view.cameraPosition,1000.0f),
                {desc->width,desc->height,ctx.diffuseGISamplesPerPixel,
                 uint32(tick) ^ (ctx.effectTime.deterministicSeed * 0x9e3779b9u)}};
            if (!m_camera.Append(sequence,tick,&view.jitteredViewProjectionMatrix,&data))
                return false;
            if (!CaptureBytes(ctx))
                return true;

            const auto& request = ctx.renderScene->GetCaptureRequest();
            const auto* source = graph.GetGraph().GetBufferDesc(counters);
            if (!request.requestId || !source || source->size!=HeaderBytes+GridBytes)
                return false;
            auto snapshot = std::make_shared<Snapshot>();
            snapshot->sequence = sequence;
            snapshot->request = request.requestId;
            RHIBufferDesc buffer;
            buffer.size = source->size;
            buffer.usage = RHIBufferUsage::CopyDst;
            buffer.memoryType = RHIMemoryType::Readback;
            buffer.debugName = "CoatValidationReadback";
            snapshot->readback = m_device.CreateBuffer(buffer);
            if (!snapshot->readback || !ctx.identity.graph->ObserveExecution(snapshot))
                return false;
            const auto target = graph.ImportBuffer(snapshot->readback, RHIResourceState::CopyDest);
            if (!target.IsValid())
                return false;
            graph.SetExportState(target, RHIResourceState::CopyDest);
            struct Data { std::shared_ptr<Snapshot> snapshot; RGBufferHandle src{},dst{}; };
            m_offer = snapshot;
            return graph.AddPass<Data>("CoatReadback", RenderGraphPassType::Copy,
                [snapshot,counters,target](RenderGraphBuilder& b, Data& d)
                {
                    d = {snapshot,b.Read(counters,RHIResourceState::CopySource),
                         b.Write(target,RHIResourceState::CopyDest)};
                },
                [](const Data& d, RenderGraphPassContext& c)
                {
                    auto* src = c.GetBuffer(d.src);
                    auto* dst = c.GetBuffer(d.dst);
                    if (!src || dst!=d.snapshot->readback.Get() ||
                        !c.RetainSubmissionResource(Ref<RefCounted>(d.snapshot->readback)))
                    {
                        c.MarkExecutionFailed("Coat validation readback binding failed");
                        return;
                    }
                    c.Commands().CopyBuffer(src,dst,0,0,HeaderBytes+GridBytes);
                    d.snapshot->copied = true;
                });
        }

        void Presented(const RenderViewHistoryIdentity& view) noexcept override
        {
            if (m_offer)
            {
                m_offer->Present(view.previousFrame.frameSequence);
                m_offer.reset();
            }
        }

        void Abandoned(uint64) noexcept override
        {
            if (m_offer) m_offer->Cancel();
            m_offer.reset();
        }

    private:
        IRHIDevice& m_device;
        RoomRetrace::CameraJournal m_camera;
        std::shared_ptr<Snapshot> m_offer;
    };
}
