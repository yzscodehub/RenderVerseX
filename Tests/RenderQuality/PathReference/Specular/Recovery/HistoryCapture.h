#pragma once

#include "Core/Hash/SHA256.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Graph/RenderGraphExecution.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/PostProcess/TAA.h"
#include "Render/Renderer/RenderScene.h"
#include "Resources/RenderSubmissionTracker.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <vector>

namespace RVX::RecoveryStudy
{
    inline bool enabled = false;
    constexpr uint32 Width = 2560, Height = 1440;
    constexpr uint64 Pixels = uint64(Width)*Height;
    constexpr std::array<uint32,4> Stride{8,4,8,8};
    constexpr std::array<uint64,4> Offset{0,8*Pixels,12*Pixels,20*Pixels};
    constexpr uint64 BeforeOffset = 28*Pixels;
    constexpr uint64 BufferBytes = BeforeOffset + 20*Pixels;
    static_assert(std::endian::native == std::endian::little && Width*4 % 256 == 0 && Pixels % 512 == 0);

    struct Shot;
    // Only the one requested Color capture owns a pending presentation.
    // The graph retains its own reference until the terminal notification.
    inline std::atomic<std::shared_ptr<Shot>> pending{};
    struct CopyData
    {
        std::shared_ptr<Shot> shot;
        std::array<RGTextureHandle,4> sources{};
        RGBufferHandle target{};
        bool before = false;
    };

    struct Shot final : IRenderGraphExecutionTerminalObserver
    {
        RenderPassRecordIdentity record{};
        RenderFrameIdentity frame{};
        RenderViewIdentity view{};
        RenderViewHistoryIdentity identity{};
        uint64 request = 0, tick = 0, completion = 0, producer = 0, presentation = 0;
        uint32 seed = 0, age = 0, index = 0, reset = 0;
        Vec2 jitter{}, previous{};
        const TAA* owner = nullptr;
        RHITextureRef candidate, depth;
        RHIBufferRef readback;
        RGBufferHandle destination{};
        std::array<RGTextureHandle,4> inputs{};
        std::array<std::array<RHITexture*,3>,2> physicalInputs{};
        size_t firstPass = 0, lastPass = 0;
        uint32 beforeSerial = 0, afterSerial = 0;
        std::mutex guard;
        bool applied = false, sampled = false, vulkan = false;
        bool failed = false, copied = false, beforeCopied = false, ordered = false;
        bool committed = false, presented = false, retired = false, attempted = false;

        bool Bind(IRHIDevice& device, const RenderGraph& graph, const TAA* taa,
                  const RenderViewHistoryIdentity& id, RGTextureHandle colorWrite, RGTextureHandle depthWrite,
                  RGTextureHandle resolved, uint32 writeIndex, const RHITextureRef& colorTexture,
                  const RHITextureRef& depthTexture, bool useHistory)
        {
            if (owner || !record.Matches(graph) || !id.IsValid() || id.previousFrame != frame || id.view != view ||
                id.extent.width != Width || id.extent.height != Height || writeIndex > 1 ||
                !colorTexture || !depthTexture || colorTexture.Get() == depthTexture.Get()) return false;
            vulkan = device.GetBackendType() == RHIBackendType::Vulkan;
            if (!vulkan && device.GetBackendType() != RHIBackendType::DX12) return false;
            owner = taa;
            identity = id;
            inputs = {colorWrite,depthWrite,resolved,{}};
            candidate = colorTexture;
            depth = depthTexture;
            index = writeIndex;
            sampled = useHistory;
            RHIBufferDesc desc;
            desc.size = BufferBytes;
            desc.memoryType = RHIMemoryType::Readback;
            desc.usage = RHIBufferUsage::CopyDst;
            desc.debugName = "IrradianceRecoveryReadback";
            readback = device.CreateBuffer(desc);
            return readback && readback->GetSize() >= desc.size;
        }

        static void Copy(const CopyData& data, RenderGraphPassContext& c)
        {
            auto& s = *data.shot;
            auto* dst = c.GetBuffer(data.target);
            if (c.Commands().GetQueueType()!=RHICommandQueueType::Graphics || dst!=s.readback.Get() ||
                !c.RetainSubmissionResource(Ref<RefCounted>(s.readback)))
            {
                c.MarkExecutionFailed("Recovery readback lost its Graphics destination");
                return;
            }
            std::array<RHITexture*,4> physical{};
            for (uint32 i=0; i<(!data.before && s.applied ? 4u : 3u); ++i)
            {
                auto* src = c.GetTexture(data.sources[i]);
                bool distinct = true;
                for (uint32 j=0; j<i; ++j) distinct = distinct && src != physical[j];
                if (!src || !distinct || (i==0 && src!=s.candidate.Get()) || (i==1 && src!=s.depth.Get()))
                {
                    c.MarkExecutionFailed("Recovery readback source identity mismatch");
                    return;
                }
                physical[i] = src;
                RHIBufferTextureCopyDesc copy{};
                copy.bufferOffset = (data.before ? BeforeOffset : 0) + Offset[i];
                copy.bufferRowPitch = Width*Stride[i];
                copy.bufferImageHeight = Height;
                copy.textureRegion = {0,0,Width,Height};
                c.Commands().CopyTextureToBuffer(src,dst,copy);
            }
            const std::lock_guard lock(s.guard);
            bool& done = data.before ? s.beforeCopied : s.copied;
            if (done) s.failed = true;
            done = true;
            s.physicalInputs[data.before ? 0 : 1] = {physical[0],physical[1],physical[2]};
        }

        // Called after graph recording on the render owner, while the graph is
        // still current. CPU callback order alone is not GPU execution order.
        bool CheckOrder()
        {
            if (!record.graph || !record.Matches(*record.graph) || lastPass <= firstPass) return false;
            const auto info = record.graph->GetDiagnostics();
            using Queue = RenderGraph::DiagnosticExecutionQueue;
            if (lastPass >= info.passes.size() ||
                info.passes[firstPass].name != "IrradianceRecoveryBefore" ||
                info.passes[lastPass].name != "IrradianceRecoveryReadback" ||
                (lastPass > firstPass+1) != applied) return false;
            const auto batchFor = [&](size_t pass)
            {
                for (const auto& b : info.plannedQueueBatches)
                    if (std::find(b.passIndices.begin(),b.passIndices.end(),pass)!=b.passIndices.end())
                        return b.batchIndex;
                return RVX_INVALID_INDEX;
            };
            for (size_t i=firstPass; i<=lastPass; ++i)
            {
                const auto& p = info.passes[i];
                if (!p.executedLastRun || p.culled || !p.semanticExecutionSucceededLastRun ||
                    p.executionSerial == RVX_INVALID_INDEX || p.executionQueue == Queue::Unknown) return false;
                if (i==firstPass || i==lastPass)
                {
                    if (p.executionQueue!=Queue::Graphics) return false;
                }
                else if (p.type!=RenderGraphPassType::Compute || !p.name.starts_with("IrradianceRecovery"))
                    return false;
                if (i==firstPass) continue;
                const auto& prior = info.passes[i-1];
                if (prior.executionSerial >= p.executionSerial) return false;
                if (prior.executionQueue!=p.executionQueue)
                {
                    const auto src = batchFor(i-1), dst = batchFor(i);
                    if (src==RVX_INVALID_INDEX || dst==RVX_INVALID_INDEX ||
                        std::none_of(info.plannedQueueSyncs.begin(),info.plannedQueueSyncs.end(),
                            [&](const auto& edge)
                            {
                                return edge.sourceBatchIndex==src && edge.targetBatchIndex==dst &&
                                    edge.sourceQueue==prior.executionQueue && edge.targetQueue==p.executionQueue;
                            })) return false;
                }
            }
            beforeSerial = info.passes[firstPass].executionSerial;
            afterSerial = info.passes[lastPass].executionSerial;
            return true;
        }

        void Finalize(bool accepted) noexcept
        {
            const std::lock_guard lock(guard);
            try { ordered = accepted && !ordered && CheckOrder(); }
            catch (...) { ordered = false; }
            if (!ordered) failed = true;
        }

        void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
        {
            const std::lock_guard lock(guard);
            if (completion || !beforeCopied || !copied || physicalInputs[0]!=physicalInputs[1] ||
                token.count!=1 || token.points[0].domain!=GPUQueueDomain::Graphics ||
                !token.points[0].value) failed = true;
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
            if (id.previousFrame != frame || id.view != view || stats.historyIdentity != id ||
                !stats.executed || !stats.historyCommitted || stats.historyAbandoned ||
                !stats.historyCandidatePrepared || !stats.exposureStateContentHash)
            {
                failed = true;
                return;
            }
            if (purpose == TemporalResolvePurpose::Presentation)
            {
                if (presentation) failed = true;
                presentation = stats.exposureStateContentHash;
                return;
            }
            if (purpose != TemporalResolvePurpose::DiffuseGI || committed || owner!=taa || id!=identity ||
                index!=slot || color.Get()!=candidate.Get() || z.Get()!=depth.Get() ||
                stats.historySampled!=sampled || stats.historyConsumed!=sampled ||
                stats.exposureStateContentHash!=producer)
            {
                failed = true;
                return;
            }
            reset = static_cast<uint32>(stats.historyResetReasons);
            jitter = stats.currentJitterPixels;
            previous = stats.previousJitterPixels;
            committed = true;
        }
        void Present(const RenderViewHistoryIdentity& id) noexcept
        {
            const std::lock_guard lock(guard);
            if (presented || id!=identity || !committed || !presentation || !completion) failed = true;
            presented = true;
            Save();
        }
        static bool Write(const char* path, const void* bytes, size_t size)
        {
            std::FILE* file = nullptr;
            if (fopen_s(&file,path,"wbx")!=0 || !file) return false;
            const bool ok = std::fwrite(bytes,1,size,file)==size;
            return std::fclose(file)==0 && ok;
        }
        void Save() noexcept
        {
            if (failed || attempted || !retired || !presented || !committed || !ordered ||
                !beforeCopied || !copied || !completion) return;
            attempted = true;
            try
            {
                std::vector<uint8> samples(28*Pixels/16);
                std::array<Hash::SHA256Digest,4> hashes{};
                std::array<Hash::SHA256Digest,3> before{};
                {
                    const auto* bytes = static_cast<const uint8*>(readback->Map());
                    if (!bytes) return;
                    struct Unmap { RHIBuffer* p; ~Unmap() { p->Unmap(); } } unmap{readback.Get()};
                    size_t cursor = 0;
                    for (size_t i=0; i<4; ++i)
                    {
                        const auto* source = bytes + Offset[i==3 && !applied ? 2 : i];
                        const auto step = Stride[i];
                        hashes[i] = Hash::ComputeSHA256(source,Pixels*step);
                        if (i<3)
                        {
                            const auto* prior = bytes + BeforeOffset + Offset[i];
                            before[i] = Hash::ComputeSHA256(prior,Pixels*step);
                            if (std::memcmp(prior,source,Pixels*step)!=0 || before[i]!=hashes[i])
                            {
                                std::fprintf(stderr,"[error] GI recovery changed full plane %zu\n",i);
                                failed = true;
                                return;
                            }
                        }
                        for (uint32 y=2; y<Height; y+=4)
                            for (uint32 x=2; x<Width; x+=4)
                            {
                                std::memcpy(samples.data()+cursor,source+(y*Width+x)*step,step);
                                cursor += step;
                            }
                    }
                    if (cursor!=samples.size()) return;
                }
                std::ostringstream out;
                out.imbue(std::locale::classic());
                out << std::setprecision(9) << std::boolalpha
                    << R"({"schema":"RVX.Irradiance.Recovery.v2","backend":")" << (vulkan?"vulkan":"dx12")
                    << R"(","frame":)" << frame.frameSequence << R"(,"request":)" << request
                    << R"(,"completion":)" << completion << R"(,"tick":)" << tick << R"(,"seed":)" << seed
                    << R"(,"enabled":)" << enabled << R"(,"applied":)" << applied << R"(,"age":)" << age
                    << R"(,"sceneRevision":)" << frame.sceneRevision << R"(,"surfaceGeneration":)" << frame.surfaceGeneration
                    << R"(,"configurationRevision":)" << frame.configurationRevision
                    << R"(,"sceneRuntimeId":)" << view.sceneRuntimeId << R"(,"cameraEntityPacked":)" << view.cameraEntityPacked
                    << R"(,"temporalEpoch":)" << identity.temporalEpoch << R"(,"cameraCutRevision":)" << identity.cameraCutRevision
                    << R"(,"graph":)" << record.graphIdentity << R"(,"recordingGeneration":)" << record.graphRecordingGeneration
                    << R"(,"recordEpoch":)" << record.recordEpoch << R"(,"committedIndex":)" << index
                    << R"(,"beforeSerial":)" << beforeSerial << R"(,"afterSerial":)" << afterSerial
                    << R"(,"historySampled":)" << sampled << R"(,"historyResetReasons":)" << reset
                    << R"(,"historyCommitted":true,"presented":true,"retired":true,"domain":"graphics")"
                    << R"(,"producerExposureHash":)" << producer << R"(,"presentationExposureHash":)" << presentation
                    << R"(,"currentJitterPixels":[)" << jitter.x << ',' << jitter.y
                    << R"(],"previousJitterPixels":[)" << previous.x << ',' << previous.y
                    << R"(],"bytes":)" << samples.size() << R"(,"sha256":")"
                    << Hash::FormatSHA256Digest(Hash::ComputeSHA256(samples.data(),samples.size()))
                    << R"(","beforeHashes":{"candidate":")" << Hash::FormatSHA256Digest(before[0])
                    << R"(","depth":")" << Hash::FormatSHA256Digest(before[1])
                    << R"(","input":")" << Hash::FormatSHA256Digest(before[2])
                    << R"("},"fullHashes":{"candidate":")" << Hash::FormatSHA256Digest(hashes[0])
                    << R"(","depth":")" << Hash::FormatSHA256Digest(hashes[1])
                    << R"(","input":")" << Hash::FormatSHA256Digest(hashes[2])
                    << R"(","output":")" << Hash::FormatSHA256Digest(hashes[3]) << "\"}}\n";
                const auto text = out.str();
                if (out && Write("recovery.bin",samples.data(),samples.size()) &&
                    Write("recovery.json",text.data(),text.size()))
                {
                    std::printf("RVX_RECOVERY %llu %llu %llu\n",frame.frameSequence,request,completion);
                    std::fflush(stdout);
                }
            }
            catch (...) { failed = true; }
        }
    };

    inline bool Arm(const RenderPassRecordContext& ctx)
    {
        if (!ctx.renderScene || pending.load()) return false;
        const auto& request = ctx.renderScene->GetCaptureRequest();
        if (request.kind!=RenderFrameCaptureKind::Color) return true;
        if (!request.requestId || !ctx.identity.IsValid() || !ctx.featureFrameIdentity.IsValid() ||
            ctx.identity.frameSequence!=ctx.featureFrameIdentity.frameSequence || !ctx.featureViewIdentity.IsValid() ||
            ctx.featureViewIdentity.role!=ViewRole::Main || ctx.featureViewIdentity.subViewIndex ||
            !ctx.view.exposureStateContentHash || !ctx.effectTime.deterministicSeed || ctx.enableSplitPointLightGIHistory ||
            ctx.enablePointLightDiffuseGI || ctx.pointBounceProbe || ctx.litReflections) return false;
        auto shot = std::make_shared<Shot>();
        shot->frame = ctx.featureFrameIdentity;
        shot->view = ctx.featureViewIdentity;
        shot->record = ctx.identity;
        shot->request = request.requestId;
        shot->producer = ctx.view.exposureStateContentHash;
        shot->tick = ctx.effectTime.simulationTick;
        shot->seed = ctx.effectTime.deterministicSeed;
        std::shared_ptr<Shot> empty;
        return pending.compare_exchange_strong(empty,shot);
    }

    inline bool Record(RenderFeatureGraphBuilder& builder, const RenderPassRecordContext& ctx,
                       RGTextureHandle filtered, RGTextureHandle compositeInput, uint32 age, bool before = false)
    {
        auto s = pending.load();
        if (!s) return true;
        if (!s->owner || !s->record.Matches(builder.GetGraph()) || ctx.featureFrameIdentity!=s->frame ||
            ctx.featureViewIdentity!=s->view || !AreSameGraphTextureHandle(filtered,s->inputs[2]) ||
            age<1 || age>17) return false;
        if (before)
        {
            if (s->destination.IsValid() || !AreSameGraphTextureHandle(filtered,compositeInput)) return false;
            s->age = age;
            s->firstPass = builder.GetGraph().GetRecordedPassCount();
        }
        else
        {
            if (!s->destination.IsValid() || s->age!=age || s->inputs[3].IsValid()) return false;
            s->lastPass = builder.GetGraph().GetRecordedPassCount();
            s->applied = !AreSameGraphTextureHandle(filtered,compositeInput);
            if (s->applied && !enabled) return false;
            s->inputs[3] = compositeInput;
        }
        const size_t count = !before && s->applied ? 4 : 3;
        for (size_t i=0; i<count; ++i)
        {
            const auto h = s->inputs[i];
            if (!h.IsValid() || h.hasSubresourceRange || !HasCurrentGraphProvenance(h,s->record)) return false;
            for (size_t j=0; j<i; ++j)
                if (h.index==s->inputs[j].index) return false;
            const auto* d = builder.GetGraph().GetTextureDesc(h);
            if (!d || d->width!=Width || d->height!=Height || d->arraySize!=1 || d->mipLevels!=1 ||
                d->depth!=1 || d->sampleCount!=RHISampleCount::Count1 ||
                d->format!=(i==1 ? RHIFormat::R32_FLOAT : RHIFormat::RGBA16_FLOAT) ||
                !HasFlag(d->usage,RHITextureUsage::CopySrc)) return false;
        }
        if (before)
        {
            if (!ctx.identity.graph->ObserveExecution(s)) return false;
            s->destination = builder.ImportBuffer(s->readback,RHIResourceState::CopyDest);
            if (!s->destination.IsValid()) return false;
            builder.SetExportState(s->destination,RHIResourceState::CopyDest);
        }
        // Both writes name the same whole imported resource (WAW). Their
        // physical byte ranges are disjoint, even in the bypass case.
        const char* name = before ? "IrradianceRecoveryBefore" : "IrradianceRecoveryReadback";
        return builder.AddGraphCallback(name,ctx,[s,name,before,count](RenderGraph& graph)
        {
            graph.AddPass<CopyData>(name,RenderGraphPassType::Copy,
                RenderGraphQueueAffinity::Graphics,
                [s,before,count](RenderGraphBuilder& b, CopyData& d)
                {
                    d.shot = s;
                    d.before = before;
                    for (size_t i=0; i<count; ++i)
                        d.sources[i] = b.Read(s->inputs[i],RHIResourceState::CopySource);
                    d.target = b.Write(s->destination,RHIResourceState::CopyDest);
                },Shot::Copy);
        });
    }
}
