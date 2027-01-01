#pragma once

#include "Core/Hash/SHA256.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Graph/RenderGraphExecution.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Render/Renderer/RenderScene.h"
#include "Resources/RenderSubmissionTracker.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <vector>

namespace RVX::GlassStudy
{
    constexpr uint32 Width = 2560, Height = 1440, Pitch = Width*8;
    constexpr uint64 Bytes = uint64(Pitch)*Height;
    static_assert(Pitch%256 == 0 && Bytes%512 == 0 && std::endian::native == std::endian::little);

    struct Shot;
    inline std::atomic<std::shared_ptr<Shot>> pending{};

    struct CopyData
    {
        std::shared_ptr<Shot> shot;
        RGTextureHandle color{};
        RGBufferHandle destination{};
        uint32 slot = 0;
    };

    struct Shot final : IRenderGraphExecutionTerminalObserver
    {
        RenderPassRecordIdentity recording{};
        RenderFrameIdentity frame{};
        RenderViewIdentity view{};
        RGTextureHandle color{};
        RGBufferHandle target{};
        RHIBufferRef buffer;
        std::array<RHITexture*,2> physical{};
        std::array<uint32,3> serial{};
        uint64 request = 0, completion = 0, exposureHash = 0, tick = 0;
        size_t first = 0;
        uint32 seed = 0;
        bool vulkan = false, failed = false, ordered = false, presented = false, retired = false, attempted = false;
        std::mutex guard;

        static void Copy(const CopyData& data, RenderGraphPassContext& ctx)
        {
            auto& shot = *data.shot;
            auto* color = ctx.GetTexture(data.color);
            auto* dst = ctx.GetBuffer(data.destination);
            if (ctx.Commands().GetQueueType()!=RHICommandQueueType::Graphics || !color ||
                dst!=shot.buffer.Get() || data.slot>1 ||
                !ctx.RetainSubmissionResource(Ref<RefCounted>(shot.buffer)))
            {
                ctx.MarkExecutionFailed("Glass HDR readback lost its Graphics bindings");
                return;
            }
            RHIBufferTextureCopyDesc desc{};
            desc.bufferOffset = Bytes*data.slot;
            desc.bufferRowPitch = Pitch;
            desc.bufferImageHeight = Height;
            desc.textureRegion = {0,0,Width,Height};
            ctx.Commands().CopyTextureToBuffer(color,dst,desc);
            const std::lock_guard lock(shot.guard);
            if (shot.physical[data.slot]) shot.failed = true;
            shot.physical[data.slot] = color;
        }

        // Inspect actual execution, not just the graph definition. The sorted
        // draw must take ownership of exactly the texture read by both copies.
        bool CheckOrder()
        {
            using Graph = RenderGraph;
            if (!recording.graph || !recording.Matches(*recording.graph) || !target.IsValid()) return false;
            const auto info = recording.graph->GetDiagnostics();
            constexpr const char* names[]{"GlassBefore","TransparentSortedAndAdditive","GlassAfter"};
            if (first+2 >= info.passes.size()) return false;
            for (size_t i=0; i<3; ++i)
            {
                const auto& pass = info.passes[first+i];
                if (pass.name!=names[i] || pass.culled || !pass.executedLastRun ||
                    !pass.semanticExecutionSucceededLastRun || pass.executionSerial==RVX_INVALID_INDEX ||
                    pass.executionQueue!=Graph::DiagnosticExecutionQueue::Graphics ||
                    pass.type!=(i==1 ? RenderGraphPassType::Graphics : RenderGraphPassType::Copy)) return false;
                serial[i] = pass.executionSerial;
                if (i && (serial[i-1]>=serial[i] ||
                    std::find(pass.dependencies.begin(),pass.dependencies.end(),first+i-1)==pass.dependencies.end()))
                    return false;
                const auto access = i==1 ? Graph::DiagnosticAccessType::ReadWrite : Graph::DiagnosticAccessType::Read;
                const auto state = i==1 ? RHIResourceState::RenderTarget : RHIResourceState::CopySource;
                if (std::none_of(pass.usages.begin(),pass.usages.end(),[&](const auto& u)
                    { return u.type==Graph::DiagnosticResourceType::Texture && u.resourceIndex==color.index &&
                             u.access==access && u.desiredState==state; })) return false;
            }
            // Independent passes may execute between the copies but no other
            // writer to this HDR attachment may contribute to the delta.
            for (const auto& pass : info.passes)
                if (pass.executedLastRun && pass.executionSerial>serial[0] && pass.executionSerial<serial[2] &&
                    pass.index!=first+1)
                    for (const auto& u : pass.usages)
                        if (u.type==Graph::DiagnosticResourceType::Texture && u.resourceIndex==color.index &&
                            u.access!=Graph::DiagnosticAccessType::Read) return false;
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
            if (token.count!=1 || token.points[0].domain!=GPUQueueDomain::Graphics ||
                !token.points[0].value || completion || !physical[0] || physical[0]!=physical[1])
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
        void Present(const RenderViewHistoryIdentity& id) noexcept
        {
            const std::lock_guard lock(guard);
            if (!id.IsValid() || id.previousFrame!=frame || id.view!=view || presented) failed = true;
            presented = true;
            Save();
        }

        static bool Write(const char* path, const void* data, size_t size)
        {
            std::FILE* f = nullptr;
            if (fopen_s(&f,path,"wbx")!=0 || !f) return false;
            const bool ok = std::fwrite(data,1,size,f)==size;
            return std::fclose(f)==0 && ok;
        }
        void Save() noexcept
        {
            if (failed || attempted || !presented || !retired || !completion || !ordered) return;
            attempted = true;
            try
            {
                std::array<Hash::SHA256Digest,2> hashes{};
                std::vector<uint8> samples(2*Bytes/16);
                uint32 rgb = 0, alpha = 0, changed = 0, sampledRGB = 0;
                {
                    const auto* raw = static_cast<const uint8*>(buffer->Map());
                    if (!raw) return;
                    struct Unmap { RHIBuffer* p; ~Unmap(){ p->Unmap(); } } unmap{buffer.Get()};
                    hashes[0] = Hash::ComputeSHA256(raw,Bytes);
                    hashes[1] = Hash::ComputeSHA256(raw+Bytes,Bytes);
                    size_t cursor = 0;
                    for (uint32 y=0; y<Height; ++y)
                        for (uint32 x=0; x<Width; ++x)
                        {
                            const auto* a = raw+y*Pitch+x*8;
                            const auto* b = a+Bytes;
                            for (uint32 k=1; k<8; k+=2)
                                if ((a[k]&0x7cu)==0x7cu || (b[k]&0x7cu)==0x7cu) return;
                            const bool colorDelta = std::memcmp(a,b,6)!=0;
                            const bool alphaDelta = std::memcmp(a+6,b+6,2)!=0;
                            rgb += colorDelta;
                            alpha += alphaDelta;
                            changed += colorDelta || alphaDelta;
                            if ((x&3u)==2u && (y&3u)==2u)
                            {
                                std::memcpy(samples.data()+cursor,a,8);
                                std::memcpy(samples.data()+Bytes/16+cursor,b,8);
                                cursor += 8;
                                sampledRGB += colorDelta;
                            }
                        }
                    if (cursor!=Bytes/16 || !rgb || !sampledRGB || hashes[0]==hashes[1]) return;
                }
                std::ostringstream out;
                out.imbue(std::locale::classic());
                out << R"({"schema":"RVX.Specular.Glass.v1","backend":")" << (vulkan?"vulkan":"dx12")
                    << R"(","frame":)" << frame.frameSequence << R"(,"request":)" << request
                    << R"(,"completion":)" << completion << R"(,"tick":)" << tick << R"(,"seed":)" << seed
                    << R"(,"graph":)" << recording.graphIdentity << R"(,"recordingGeneration":)" << recording.graphRecordingGeneration
                    << R"(,"recordEpoch":)" << recording.recordEpoch << R"(,"textureIndex":)" << color.index
                    << R"(,"sceneRevision":)" << frame.sceneRevision << R"(,"configurationRevision":)" << frame.configurationRevision
                    << R"(,"surfaceGeneration":)" << frame.surfaceGeneration << R"(,"sceneRuntimeId":)" << view.sceneRuntimeId
                    << R"(,"cameraEntityPacked":)" << view.cameraEntityPacked << R"(,"producerExposureHash":)" << exposureHash
                    << R"(,"beforeSerial":)" << serial[0] << R"(,"drawSerial":)" << serial[1] << R"(,"afterSerial":)" << serial[2]
                    << R"(,"width":2560,"height":1440,"format":"RGBA16_FLOAT","domain":"graphics","samePhysical":true)"
                    << R"(,"presented":true,"retired":true,"changed":)" << changed << R"(,"rgbChanged":)" << rgb
                    << R"(,"alphaChanged":)" << alpha << R"(,"sampledRgbChanged":)" << sampledRGB
                    << R"(,"bytes":)" << samples.size() << R"(,"sha256":")"
                    << Hash::FormatSHA256Digest(Hash::ComputeSHA256(samples.data(),samples.size()))
                    << R"(","fullHashes":{"before":")" << Hash::FormatSHA256Digest(hashes[0])
                    << R"(","after":")" << Hash::FormatSHA256Digest(hashes[1]) << "\"}}\n";
                const auto json = out.str();
                if (out && Write("glass.bin",samples.data(),samples.size()) && Write("glass.json",json.data(),json.size()))
                {
                    std::printf("RVX_GLASS %llu %llu %llu\n",frame.frameSequence,request,completion);
                    std::fflush(stdout);
                }
            }
            catch (...) { failed = true; }
        }
    };

    inline bool Arm(IRHIDevice& device, const RenderPassRecordContext& context)
    {
        char setting[4]{};
        size_t length = 0;
        if (getenv_s(&length,setting,sizeof(setting),"RVX_ROOM_GLASS")!=0 || pending.load()) return false;
        if (!length || std::strcmp(setting,"0")==0) return true;
        if (std::strcmp(setting,"1")!=0 || !context.renderScene) return false;
        const auto& request = context.renderScene->GetCaptureRequest();
        if (request.kind!=RenderFrameCaptureKind::Color) return true;
        if (!request.requestId || !context.identity.IsValid() || !context.featureFrameIdentity.IsValid() ||
            !context.featureViewIdentity.IsValid() || context.featureViewIdentity.role!=ViewRole::Main ||
            context.featureViewIdentity.subViewIndex || !context.view.exposureStateContentHash) return false;
        auto shot = std::make_shared<Shot>();
        shot->frame = context.featureFrameIdentity;
        shot->view = context.featureViewIdentity;
        shot->recording = context.identity;
        shot->tick = context.effectTime.simulationTick;
        shot->seed = context.effectTime.deterministicSeed;
        shot->request = request.requestId;
        shot->exposureHash = context.view.exposureStateContentHash;
        shot->vulkan = device.GetBackendType()==RHIBackendType::Vulkan;
        if (!shot->vulkan && device.GetBackendType()!=RHIBackendType::DX12) return false;
        RHIBufferDesc desc;
        desc.size = 2*Bytes;
        desc.usage = RHIBufferUsage::CopyDst;
        desc.memoryType = RHIMemoryType::Readback;
        desc.debugName = "GlassPair";
        shot->buffer = device.CreateBuffer(desc);
        if (!shot->buffer || shot->buffer->GetSize()<desc.size) return false;
        std::shared_ptr<Shot> empty;
        return pending.compare_exchange_strong(empty,shot);
    }

    inline bool Record(RenderFeatureGraphBuilder& builder, const RenderPassRecordContext& ctx,
                       RGTextureHandle color, bool after)
    {
        auto s = pending.load();
        if (!s) return true;
        if (!ctx.MatchesTargetGraph(builder.GetGraph()) || !s->recording.Matches(builder.GetGraph()) ||
            s->frame!=ctx.featureFrameIdentity || s->view!=ctx.featureViewIdentity ||
            !AreSameGraphTextureHandle(color,s->color) || !color.IsValid() || color.hasSubresourceRange ||
            !HasCurrentGraphProvenance(color,ctx.identity)) return false;
        const auto* desc = builder.GetGraph().GetTextureDesc(color);
        if (!desc || desc->width!=Width || desc->height!=Height || desc->format!=RHIFormat::RGBA16_FLOAT ||
            desc->sampleCount!=RHISampleCount::Count1 || desc->mipLevels!=1 || desc->arraySize!=1 ||
            !HasFlag(desc->usage,RHITextureUsage::CopySrc)) return false;
        if (!after)
        {
            if (s->target.IsValid() || !ctx.identity.graph->ObserveExecution(s)) return false;
            s->first = builder.GetGraph().GetRecordedPassCount();
            s->target = builder.ImportBuffer(s->buffer,RHIResourceState::CopyDest);
            if (!s->target.IsValid()) return false;
            builder.SetExportState(s->target,RHIResourceState::CopyDest);
        }
        else if (!s->target.IsValid() || builder.GetGraph().GetRecordedPassCount()!=s->first+2) return false;
        const char* name = after ? "GlassAfter" : "GlassBefore";
        return builder.AddGraphCallback(name,ctx,[s,color,after,name](RenderGraph& graph)
        {
            graph.AddPass<CopyData>(name,RenderGraphPassType::Copy,RenderGraphQueueAffinity::Graphics,
                [s,color,after](RenderGraphBuilder& b, CopyData& data)
                {
                    data = {s,b.Read(color,RHIResourceState::CopySource),
                            b.Write(s->target,RHIResourceState::CopyDest),after?1u:0u};
                },Shot::Copy);
        });
    }
}
