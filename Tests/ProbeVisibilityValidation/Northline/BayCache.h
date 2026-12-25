#pragma once

// Isolated DX12 Bay experiment. Only the Graphics command stream touches
// the persistent cache. Per-frame diagnostic data can cross other queues
// through ordinary RenderGraph edges.
#include "Render/Renderer/RenderScene.h"
#include "RHI/RHIQuery.h"

#define RVX_BAY_RENDER_OWNER 1
#include "BayLamp.h"
#undef RVX_BAY_RENDER_OWNER

#include <array>
#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

namespace RVX::Bay
{
    constexpr uint32 RVX_SIDE = 9;
    constexpr uint32 RVX_ROW = 9;
    constexpr uint32 RVX_FIELD_OFFSET = 512;
    constexpr uint32 RVX_FIELD_BYTES = RVX_SIDE * RVX_SIDE * 16;
    constexpr uint32 RVX_AUDIT = RVX_FIELD_OFFSET + RVX_FIELD_BYTES + 64 * 64 * 64;
    constexpr uint32 RVX_TOTAL = RVX_AUDIT + RVX_ROW * 256 * 16;
    static_assert(RVX_TOTAL == 300816);

    struct Constants
    {
        Vec4 positionRange{}, colorPower{}, axisInner{}, centerOuter{};
        std::array<uint32,4> job{}, meta{};
    };
    static_assert(sizeof(Constants)==96);

    struct Generation
    {
        RHIBufferRef field;
        uint32 serial = 0;
        uint32 scheduled = 0;
        uint32 confirmed = 0;
        bool failed = false;
        bool Ready() const { return !failed && confirmed == (1u<<RVX_SIDE)-1; }
    };

    struct Receipt final : IRenderGraphExecutionTerminalObserver
    {
        GPUCompletionPoint point{};
        void OnRenderGraphSubmitted(const GPUCompletionToken& t) noexcept override
        {
            if (t.count == 1) point=t.points[0];
        }
        void OnRenderGraphAborted() noexcept override { point={}; }
        void OnRenderGraphDeviceLost() noexcept override { point={}; }
        void OnRenderGraphRetired() noexcept override {}
    };

    struct Frame
    {
        std::shared_ptr<Generation> generation;
        std::shared_ptr<Receipt> receipt;
        RGBufferHandle resident;
        Constants constants{};
        Mat4 view{};
        std::array<uint64,12> audit{};
        RHIQueryPoolRef timestamps;
        RHIBufferRef timing;
        bool timed = false;
        uint32 readbackBytes = RVX_AUDIT;

        bool Updating() const { return constants.job[1]!=0; }
        bool Warm() const { return constants.job[2]==1; }

        bool Submit(const GPUCompletionToken& token)
        {
            if (!receipt || token.count!=1 || token.points[0].domain!=GPUQueueDomain::Graphics ||
                token.points[0].value==0 || token.points[0]!=receipt->point || !timed)
                return false;
            audit[8]=token.points[0].value;
            if (Updating())
            {
                if (generation->scheduled != constants.job[0]) return false;
                generation->scheduled+=RVX_ROW;
            }
            return true;
        }

        void Abandon()
        {
            if (generation && Updating()) generation->failed=true;
        }

        bool Dispatch(RHICommandContext& commands, RHIShaderTable* table, uint32 w, uint32 h)
        {
            if (!commands.TryWriteTimestamp(timestamps.Get(),0)) return false;
            commands.DispatchRays({table,w,h,1});
            timed = commands.TryWriteTimestamp(timestamps.Get(),1) &&
                    commands.TryResolveQueries(timestamps.Get(),0,2,timing.Get(),0);
            return timed;
        }
    };

    struct Key
    {
        uint64 scene{}, structure{}, surface{}, camera{}, cut{}, lamp{}, objects{};
        Vec3 position{}, direction{}, color{};
        float32 range{}, inner{}, outer{};
        bool operator==(const Key&) const = default;

        bool Matches(const Key& other) const
        {
            // Compare to the original build direction, never the last query.
            // Repeated sub-tolerance changes cannot drift this anchor.
            Key aligned = other;
            aligned.direction = direction;
            return *this == aligned && glm::length(direction-other.direction) <= 1.0e-6f;
        }
    };

    inline std::wstring Setting(const wchar_t* key)
    {
        wchar_t value[2048]{};
        size_t length=0;
        return !_wgetenv_s(&length,value,std::size(value),key) && length ? value : L"";
    }

    // Pinned immutable cooked meshes/materials. TLAS compaction and rebuilds
    // may change backing storage, not the receiver or its transport.
    inline uint64 Geometry(const RenderScene& scene)
    {
        uint64 hash = 14695981039346656037ull;
        const auto mix = [&hash](uint64 word) { hash = (hash ^ word) * 1099511628211ull; };
        for (const auto& obj : scene.GetObjects())
        {
            if (obj.HasSkinningData()) return 0;
            mix(obj.entityId); mix(obj.objectRevision); mix(obj.meshContentRevision);
            mix(obj.visible); mix(obj.drawable); mix(obj.layerMask);
            for (uint32 i=0; i<4; ++i)
                for (uint32 j=0; j<4; ++j)
                    mix(std::bit_cast<uint32>(obj.worldMatrix[i][j]));
        }
        return hash;
    }

    struct Session
    {
        const void* owner=nullptr;
        uint32 seed=0;
        bool useCache=false;
        bool keepPrevious=false;
        bool compactAudit=false;
        bool noAdd=false;
        uint32 serial=0;
        Key key{};
        std::shared_ptr<Generation> active;
        Key previousKey{};
        std::shared_ptr<Generation> previous;
        std::ofstream out;

        bool Begin(const void* renderer)
        {
            namespace fs=std::filesystem;
            auto home=fs::canonical(fs::path(__FILE__).parent_path().parent_path().parent_path().parent_path()/"build/G28");
            fs::path dest=Setting(L"RVX_G28_OUTPUT");
            auto variant=Setting(L"RVX_G28_VARIANT");
            if ((variant!=L"cache" && variant!=L"reference" && variant!=L"single" &&
                 variant!=L"lean" && variant!=L"baseline") ||
                !dest.is_absolute() || fs::canonical(dest).parent_path()!=home ||
                fs::exists(dest/"frames.bin"))
                return false;
            compactAudit = variant == L"lean";
            noAdd = variant == L"baseline";
            keepPrevious = variant == L"cache" || compactAudit;
            useCache = keepPrevious || variant == L"single";
            for (uint32 s : {2603u,9457u,17389u,42131u})
                if (std::to_wstring(s)==Setting(L"RVX_G28_SEED")) seed=s;
            if (!seed) return false;
            out.open(dest/"frames.bin",std::ios::binary);
            owner=renderer;
            return bool(out);
        }

        bool Prepare(Frame& frame, IRHIDevice& device, const RenderPassRecordContext& ctx,
                     const LightingLightCandidate& light)
        {
            const auto& id=ctx.featureFrameIdentity;
            const auto& view=ctx.featureViewIdentity;
            if (!ctx.renderScene || !id.IsValid() || !view.IsValid() ||
                ctx.view.viewportWidth!=2560 || ctx.view.viewportHeight!=1440 ||
                ctx.litReflections || ctx.pointBounceProbe || !ctx.identity.graph ||
                device.GetBackendType()!=RHIBackendType::DX12) return false;
            const auto& rt=ctx.rayTracingScene;
            const Key requested{view.sceneRuntimeId,rt.structuralHash,id.surfaceGeneration,
                view.cameraEntityPacked,ctx.renderScene->GetView().cameraCutRevision,
                light.lightId,Geometry(*ctx.renderScene),light.position,light.direction,
                light.color,light.range,light.innerConeRadians,light.outerConeRadians};
            if (!requested.objects || !requested.structure) return false;

            auto& c=frame.constants;
            c.positionRange=Vec4(light.position,light.range);
            c.colorPower=Vec4(light.color,light.normalizedIntensity);
            c.axisInner=Vec4(glm::normalize(light.direction),std::cos(light.innerConeRadians));
            c.centerOuter=Vec4(-0.75f,1.9f,-4.8745f,std::cos(light.outerConeRadians));
            c.job={0,0,noAdd ? 3u : 0u,seed};
            if (compactAudit) frame.readbackBytes=224;
            RenderGraph& graph=*ctx.identity.graph;
            frame.receipt=std::make_shared<Receipt>();
            if (!graph.ObserveExecution(frame.receipt)) return false;
            if (useCache)
            {
                if ((!active || !key.Matches(requested) || active->failed) &&
                    previous && previous->Ready() && previousKey.Matches(requested))
                {
                    std::swap(active, previous);
                    std::swap(key, previousKey);
                    if (!previous || !previous->Ready())
                        previous.reset();
                }
                if (!active || !key.Matches(requested) || active->failed)
                {
                    auto gen=std::make_shared<Generation>();
                    RHIBufferDesc desc;
                    desc.size=RVX_FIELD_BYTES;
                    desc.usage=RHIBufferUsage::CopySrc | RHIBufferUsage::CopyDst;
                    desc.memoryType=RHIMemoryType::Default;
                    desc.debugName="NorthlineRGBField";
                    gen->field=device.CreateBuffer(desc);
                    if (!gen->field) return false;
                    gen->serial=++serial;
                    if (keepPrevious && active && active->Ready())
                    {
                        previous=active;
                        previousKey=key;
                    }
                    key=requested;
                    active=std::move(gen);
                }
                frame.generation=active;
                uint32 count = active->scheduled < RVX_SIDE*RVX_SIDE &&
                               light.normalizedIntensity>0 ? RVX_ROW : 0;
                c.job={active->scheduled,count,active->Ready()?1u:2u,seed};
                if (frame.Warm() || count)
                {
                    const auto initial = active->scheduled ? RHIResourceState::CopySource
                                                           : RHIResourceState::Common;
                    frame.resident=graph.ImportBuffer(active->field,initial,
                        {"BayResidentRGB",RGImportedResourceClass::Persistent});
                    if (!frame.resident.IsValid()) return false;
                    graph.SetExportState(frame.resident,RHIResourceState::CopySource);
                }
            }
            const auto seq=id.frameSequence;
            const uint32 current=active ? active->serial : 0;
            c.meta={uint32(seq),uint32(seq>>32),current,uint32(ctx.effectTime.simulationTick)};
            frame.audit={seq,ctx.effectTime.simulationTick,view.sceneRuntimeId,light.lightId,
                requested.structure,rt.storageResourceId.value,current,
                active ? active->field->GetResourceInstanceId().value : 0,0,0,requested.cut,requested.objects};
            frame.view=ctx.view.jitteredViewProjectionMatrix;
            RHIQueryPoolDesc q;
            q.type=RHIQueryType::Timestamp;
            q.queueType=RHICommandQueueType::Graphics;
            q.count=2;
            frame.timestamps=device.CreateQueryPool(q);
            RHIBufferDesc rb;
            rb.usage=RHIBufferUsage::CopyDst;
            rb.memoryType=RHIMemoryType::Readback;
            rb.size=16;
            frame.timing=device.CreateBuffer(rb);
            return frame.timing && frame.timestamps && frame.timestamps->GetTimestampFrequency()!=0 &&
                   ValidateRHIQueryPoolMetadata(*frame.timestamps,q.type,q.queueType);
        }

        bool Complete(Frame& f, const void* bytes)
        {
            std::array<uint32,56> words{};
            std::memcpy(words.data(),bytes,sizeof(words));
            if (words[1] || words[4] || !words[8])
            {
                // Preserve the raw rejected sample, never confirm the generation.
                out.write(reinterpret_cast<const char*>(f.audit.data()),sizeof(f.audit));
                out.write(reinterpret_cast<const char*>(&f.view),64);
                out.write(static_cast<const char*>(bytes),f.readbackBytes);
                out.flush();
            }
            if (words[1] || words[4] || words[52]!=0x42323831 || !words[8] ||
                !std::equal(f.constants.meta.begin(),f.constants.meta.end(),words.begin()+12) ||
                !std::equal(f.constants.job.begin(),f.constants.job.end(),words.begin()+16) ||
                words[54]!=f.constants.job[1]) return false;
            if (f.Warm() && (words[32] || words[40] || !f.generation->Ready())) return false;
            const void* mapped=f.timing->Map();
            if (!mapped) return false;
            uint64 times[2]{};
            std::memcpy(times,mapped,sizeof(times));
            f.timing->Unmap();
            const uint64 ticks=CalculateRHITimestampElapsedDelta(times[0],times[1],
                f.timestamps->GetTimestampValidBits());
            if (!ticks) return false;
            f.audit[9]=uint64(1.e9*double(ticks)/double(f.timestamps->GetTimestampFrequency()));
            out.write(reinterpret_cast<const char*>(f.audit.data()),sizeof(f.audit));
            out.write(reinterpret_cast<const char*>(&f.view),64);
            out.write(static_cast<const char*>(bytes),f.readbackBytes);
            if (out && f.Updating() && !f.generation->failed)
                f.generation->confirmed |= 1u << (f.constants.job[0]/RVX_ROW);
            return bool(out);
        }
    };

    static std::unique_ptr<Session> session;
}
