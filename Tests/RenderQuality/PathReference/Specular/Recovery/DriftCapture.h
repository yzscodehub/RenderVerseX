#pragma once

#include <atomic>

namespace RVX::DriftStudy
{
    // The host waits for the exact presented startup frame before resetting
    // the simulation. The same numeric simulation ticks also occur in warmup.
    inline std::atomic<bool> epoch{false};
}

#ifndef RVX_DRIFT_EPOCH_ONLY
#include "Core/Hash/SHA256.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Graph/RenderGraphExecution.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/PostProcess/TAA.h"
#include "Render/Renderer/RenderScene.h"
#include "Resources/RenderSubmissionTracker.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>

namespace RVX::DriftStudy
{
    constexpr uint32 Count = 120, Width = 2560, Height = 1440;
    constexpr uint64 Pixels = uint64(Width)*Height, Bytes = 28*Pixels;
    static_assert(std::endian::native == std::endian::little && Width*4%256==0 && Pixels%512==0);
    constexpr std::array<uint64,5> Offsets{0,8*Pixels,16*Pixels,24*Pixels,Bytes};
    inline bool enabled = false, reset119 = false;
    inline std::atomic<uint32> allocated{0};

    inline bool Configure()
    {
        char value[16]{};
        size_t size = 0;
        if (getenv_s(&size,value,sizeof(value),"RVX_ROOM_ISOLATE")!=0) return false;
        reset119 = std::strcmp(value,"reset119")==0;
        return reset119 || !size || std::strcmp(value,"normal")==0;
    }

    // Only CPU summaries live beyond retirement. A missing, duplicate,
    // abandoned or foreign observation cannot complete the report.
    struct Report
    {
        std::array<std::string,Count> rows;
        std::array<uint64,Count> sequences{}, signals{};
        uint32 received = 0;
        std::mutex guard;

        void Add(uint32 tick, uint64 frame, uint64 signal, bool vulkan, std::string row)
        {
            const std::lock_guard lock(guard);
            const uint32 i = tick-1;
            if (row.empty() || !rows[i].empty()) return;
            rows[i] = std::move(row);
            sequences[i] = frame;
            signals[i] = signal;
            if (++received != Count) return;
            std::ostringstream out;
            out.imbue(std::locale::classic());
            out << R"({"schema":"RVX.Irradiance.Drift.v1","backend":")" << (vulkan?"vulkan":"dx12")
                << R"(","isolate":")" << (reset119?"reset119":"normal") << R"(","enabled":)"
                << std::boolalpha << enabled << R"(,"domain":"graphics","rows":[)";
            for (uint32 k=0; k<Count; ++k)
            {
                if (k && (sequences[k]!=sequences[k-1]+1 || signals[k]<=signals[k-1])) return;
                if (k) out << ',';
                out << rows[k];
            }
            out << "]}\n";
            if (!out) return;
            const auto text = out.str();
            std::FILE* file = nullptr;
            if (fopen_s(&file,"drift.json","wbx")!=0 || !file) return;
            const bool ok = std::fwrite(text.data(),1,text.size(),file)==text.size();
            if (std::fclose(file)==0 && ok)
            {
                std::printf("RVX_DRIFT %u %llu %llu\n",Count,sequences.back(),signals.back());
                std::fflush(stdout);
            }
        }
    };
    inline Report report;
    struct Shot;
    inline std::atomic<std::shared_ptr<Shot>> pending{};
    struct CopyData
    {
        std::shared_ptr<Shot> shot;
        std::array<RGTextureHandle,4> textures{};
        RGBufferHandle buffer{};
    };

    struct Shot final : IRenderGraphExecutionTerminalObserver
    {
        RenderPassRecordIdentity record{};
        RenderFrameIdentity frame{};
        RenderViewIdentity view{};
        RenderViewHistoryIdentity identity{};
        const TAA* owner = nullptr;
        uint32 tick = 0, age = 0, index = 0, reset = 0;
        uint64 completion = 0, producer = 0, presentation = 0, request = 0;
        bool vulkan = false, forced = false, sampled = false, counted = false;
        std::array<RGTextureHandle,4> handles{};
        RGBufferHandle target{};
        RHIBufferRef readback;
        RHITextureRef candidate, depth;
        std::array<uint8,176> constants{};
        std::array<uint32,5> serial{};
        std::mutex guard;
        bool failed = false, copied = false, bound = false, executed = false;
        bool committed = false, presented = false, retired = false, attempted = false;

        ~Shot() override { if (counted) --allocated; }

        bool Bind(IRHIDevice& device, const RenderGraph& graph, const TAA* taa,
                  const RenderViewHistoryIdentity& id, RGTextureHandle colorWrite, RGTextureHandle depthWrite,
                  RGTextureHandle output, uint32 writeIndex, const RHITextureRef& colorTexture,
                  const RHITextureRef& depthTexture, bool useHistory)
        {
            if (owner || !record.Matches(graph) || !id.IsValid() || id.previousFrame!=frame || id.view!=view ||
                id.extent.width!=Width || id.extent.height!=Height || writeIndex>1 || !output.IsValid() ||
                !colorTexture || !depthTexture || useHistory!=(tick!=1 && !forced)) return false;
            vulkan = device.GetBackendType()==RHIBackendType::Vulkan;
            if (!vulkan && device.GetBackendType()!=RHIBackendType::DX12) return false;
            owner = taa;
            identity = id;
            handles[2] = colorWrite;
            handles[3] = depthWrite;
            candidate = colorTexture;
            depth = depthTexture;
            index = writeIndex;
            sampled = useHistory;
            // Reject pressure instead of waiting or wrapping a live allocation.
            counted = true;
            if (allocated.fetch_add(1)>=4) return false;
            RHIBufferDesc desc;
            desc.size = Bytes;
            desc.memoryType = RHIMemoryType::Readback;
            desc.usage = RHIBufferUsage::CopyDst;
            desc.debugName = "IrradianceDrift";
            readback = device.CreateBuffer(desc);
            return readback && readback->GetSize()>=Bytes;
        }

        template<class Constants>
        bool Upload(const TAA* taa, const RenderViewHistoryIdentity& id, RGTextureHandle input,
                    const Constants& value)
        {
            static_assert(sizeof(Constants)==176);
            const std::lock_guard lock(guard);
            if (bound || owner!=taa || identity!=id || !AreSameGraphTextureHandle(input,handles[1]) ||
                value.resolveParams[3]!=(sampled?1.0f:0.0f) || value.resolvePolicy[2]!=1.0f) return false;
            std::memcpy(constants.data(),&value,sizeof(value));
            bound = true;
            return true;
        }

        static void Copy(const CopyData& data, RenderGraphPassContext& c)
        {
            auto& s = *data.shot;
            auto* dst = c.GetBuffer(data.buffer);
            if (c.Commands().GetQueueType()!=RHICommandQueueType::Graphics || dst!=s.readback.Get() ||
                !c.RetainSubmissionResource(Ref<RefCounted>(s.readback)))
            {
                c.MarkExecutionFailed("Unbound GI drift destination");
                return;
            }
            std::array<RHITexture*,4> images{};
            for (uint32 i=0; i<4; ++i)
            {
                auto* src = c.GetTexture(data.textures[i]);
                if (!src || std::find(images.begin(),images.begin()+i,src)!=images.begin()+i ||
                    (i==2 && src!=s.candidate.Get()) || (i==3 && src!=s.depth.Get()))
                {
                    c.MarkExecutionFailed("Foreign or aliased GI drift image");
                    return;
                }
                images[i] = src;
                RHIBufferTextureCopyDesc copy{};
                copy.bufferOffset = Offsets[i];
                copy.bufferRowPitch = Width*(i==3?4u:8u);
                copy.bufferImageHeight = Height;
                copy.textureRegion = {0,0,Width,Height};
                c.Commands().CopyTextureToBuffer(src,dst,copy);
            }
            const std::lock_guard lock(s.guard);
            if (s.copied) s.failed = true;
            s.copied = true;
        }

        bool Inspect()
        {
            if (!record.graph || !record.Matches(*record.graph)) return false;
            const auto info = record.graph->GetDiagnostics();
            if (std::none_of(info.resources.begin(),info.resources.end(),[&](const auto& resource)
                { return resource.type==RenderGraph::DiagnosticResourceType::Buffer &&
                         resource.index==target.index && resource.imported && resource.hasExportState &&
                         resource.exportState==RHIResourceState::CopyDest && resource.bufferSize==Bytes; }))
                return false;
            constexpr const char* names[]{"RayTracedDiffuseGI","DiffuseGISpatial1","DiffuseGISpatial2",
                                         "DiffuseGITemporalResolve","IrradianceDriftReadback"};
            size_t next = 0;
            for (const auto& p : info.passes)
            {
                if (next==serial.size() || p.name!=names[next]) continue;
                if (p.culled || !p.executedLastRun || !p.semanticExecutionSucceededLastRun ||
                    p.executionSerial==RVX_INVALID_INDEX || (next && p.executionSerial<=serial[next-1]) ||
                    (next==4 && p.executionQueue!=RenderGraph::DiagnosticExecutionQueue::Graphics)) return false;
                serial[next++] = p.executionSerial;
            }
            return next==serial.size();
        }

        void Finalize(bool accepted) noexcept
        {
            const std::lock_guard lock(guard);
            try { executed = accepted && !executed && Inspect(); }
            catch (...) { executed = false; }
            if (!executed) failed = true;
        }
        void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
        {
            const std::lock_guard lock(guard);
            if (completion || !copied || !bound || token.count!=1 ||
                token.points[0].domain!=GPUQueueDomain::Graphics || !token.points[0].value) failed = true;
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
        void Commit(const TAA* taa, TemporalResolvePurpose purpose, const RenderViewHistoryIdentity& id,
                    uint32 slot, const RHITextureRef& color, const RHITextureRef& z, const TAAResolveStats& stats)
        {
            const std::lock_guard lock(guard);
            if (id.previousFrame!=frame || id.view!=view || stats.historyIdentity!=id || !stats.executed ||
                !stats.historyCommitted || stats.historyAbandoned || !stats.historyCandidatePrepared ||
                !stats.exposureStateContentHash) { failed = true; return; }
            if (purpose==TemporalResolvePurpose::Presentation)
            {
                if (presentation || stats.historySampled!=(tick!=1)) failed = true;
                presentation = stats.exposureStateContentHash;
                return;
            }
            if (purpose!=TemporalResolvePurpose::DiffuseGI || committed || owner!=taa || id!=identity ||
                index!=slot || color.Get()!=candidate.Get() || z.Get()!=depth.Get() ||
                stats.historySampled!=sampled || stats.historyConsumed!=sampled ||
                stats.exposureStateContentHash!=producer) { failed = true; return; }
            reset = static_cast<uint32>(stats.historyResetReasons);
            committed = true;
        }
        void Present(const RenderViewHistoryIdentity& id) noexcept
        {
            const std::lock_guard lock(guard);
            if (presented || id!=identity || !committed || !presentation || !completion) failed = true;
            presented = true;
            Save();
        }

        void Save() noexcept
        {
            if (failed || attempted || !retired || !presented || !executed || !committed || !completion) return;
            attempted = true;
            try
            {
                std::array<Hash::SHA256Digest,4> hashes{};
                {
                    const auto* bytes = static_cast<const uint8*>(readback->Map());
                    if (!bytes) return;
                    struct Unmap { RHIBuffer* buffer; ~Unmap(){buffer->Unmap();} } unmap{readback.Get()};
                    for (size_t i=0; i<4; ++i)
                        hashes[i] = Hash::ComputeSHA256(bytes+Offsets[i],Offsets[i+1]-Offsets[i]);
                }
                std::ostringstream out;
                out.imbue(std::locale::classic());
                out << std::boolalpha << R"({"tick":)" << tick << R"(,"frame":)" << frame.frameSequence
                    << R"(,"request":)" << request << R"(,"completion":)" << completion
                    << R"(,"sceneRevision":)" << frame.sceneRevision << R"(,"surfaceGeneration":)" << frame.surfaceGeneration
                    << R"(,"configurationRevision":)" << frame.configurationRevision
                    << R"(,"cameraCutRevision":)" << identity.cameraCutRevision
                    << R"(,"temporalEpoch":)" << identity.temporalEpoch << R"(,"graph":)" << record.graphIdentity
                    << R"(,"recordingGeneration":)" << record.graphRecordingGeneration
                    << R"(,"producerExposureHash":)" << producer << R"(,"presentationExposureHash":)" << presentation
                    << R"(,"committedIndex":)" << index << R"(,"historySampled":)" << sampled
                    << R"(,"resetReasons":)" << reset << R"(,"forced":)" << forced << R"(,"age":)" << age
                    << R"(,"retired":true,"presented":true,"serial":[)" << serial[0] << ',' << serial[1] << ','
                    << serial[2] << ',' << serial[3] << ',' << serial[4] << R"(],"hashes":{"raw":")"
                    << Hash::FormatSHA256Digest(hashes[0]) << R"(","spatial2":")" << Hash::FormatSHA256Digest(hashes[1])
                    << R"(","candidate":")" << Hash::FormatSHA256Digest(hashes[2])
                    << R"(","depth":")" << Hash::FormatSHA256Digest(hashes[3])
                    << R"(","constants":")" << Hash::FormatSHA256Digest(Hash::ComputeSHA256(constants.data(),constants.size()))
                    << R"("},"constantBytes":")" << std::hex << std::setfill('0');
                for (uint8 byte : constants) out << std::setw(2) << unsigned(byte);
                out << R"("})";
                if (out) report.Add(tick,frame.frameSequence,completion,vulkan,out.str());
            }
            catch (...) { failed = true; }
        }
    };

    inline bool Arm(const RenderPassRecordContext& ctx, RGTextureHandle raw, RGTextureHandle spatial)
    {
        if (!epoch.load()) return true;
        if (!ctx.renderScene || !ctx.identity.IsValid() || !ctx.featureFrameIdentity.IsValid() ||
            !ctx.featureViewIdentity.IsValid() || ctx.featureViewIdentity.role!=ViewRole::Main ||
            ctx.featureViewIdentity.subViewIndex || ctx.identity.frameSequence!=ctx.featureFrameIdentity.frameSequence ||
            ctx.effectTime.simulationTick>=Count || ctx.effectTime.deterministicSeed!=2603 ||
            !ctx.view.exposureStateContentHash || ctx.enableSplitPointLightGIHistory ||
            ctx.enablePointLightDiffuseGI || ctx.pointBounceProbe || ctx.litReflections) return false;
        const auto& request = ctx.renderScene->GetCaptureRequest();
        auto shot = std::make_shared<Shot>();
        shot->frame = ctx.featureFrameIdentity;
        shot->view = ctx.featureViewIdentity;
        shot->record = ctx.identity;
        shot->producer = ctx.view.exposureStateContentHash;
        shot->handles[0] = raw;
        shot->handles[1] = spatial;
        shot->tick = static_cast<uint32>(ctx.effectTime.simulationTick)+1;
        if (request.kind==RenderFrameCaptureKind::Color) shot->request = request.requestId;
        if ((shot->request!=0)!=(shot->tick==Count)) return false;
        std::shared_ptr<Shot> empty;
        return pending.compare_exchange_strong(empty,shot);
    }

    inline bool Record(RenderFeatureGraphBuilder& builder, const RenderPassRecordContext& ctx, uint32 age)
    {
        auto s = pending.load();
        if (!s) return !epoch.load();
        if (!s->owner || !s->record.Matches(builder.GetGraph()) || s->frame!=ctx.featureFrameIdentity ||
            s->view!=ctx.featureViewIdentity || age<1 || age>17 || s->forced!=(reset119 && s->tick==119)) return false;
        s->age = age;
        for (size_t i=0; i<4; ++i)
        {
            const auto h = s->handles[i];
            if (!h.IsValid() || h.hasSubresourceRange || !HasCurrentGraphProvenance(h,s->record)) return false;
            for (size_t j=0; j<i; ++j) if (h.index==s->handles[j].index) return false;
            const auto* d = builder.GetGraph().GetTextureDesc(h);
            if (!d || d->width!=Width || d->height!=Height || d->arraySize!=1 || d->mipLevels!=1 ||
                d->depth!=1 || d->sampleCount!=RHISampleCount::Count1 ||
                d->format!=(i==3?RHIFormat::R32_FLOAT:RHIFormat::RGBA16_FLOAT) ||
                !HasFlag(d->usage,RHITextureUsage::CopySrc)) return false;
        }
        if (!ctx.identity.graph->ObserveExecution(s)) return false;
        s->target = builder.ImportBuffer(s->readback,RHIResourceState::CopyDest);
        if (!s->target.IsValid()) return false;
        builder.SetExportState(s->target,RHIResourceState::CopyDest);
        return builder.AddGraphCallback("IrradianceDriftReadback",ctx,[s](RenderGraph& graph)
        {
            graph.AddPass<CopyData>("IrradianceDriftReadback",RenderGraphPassType::Copy,
                RenderGraphQueueAffinity::Graphics,
                [s](RenderGraphBuilder& b, CopyData& data)
                {
                    data.shot = s;
                    for (size_t i=0; i<4; ++i)
                        data.textures[i] = b.Read(s->handles[i],RHIResourceState::CopySource);
                    data.buffer = b.Write(s->target,RHIResourceState::CopyDest);
                },Shot::Copy);
        });
    }
}
#endif
