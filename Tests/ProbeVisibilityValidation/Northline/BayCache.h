#pragma once

// Isolated DX12 Bay experiment. Only the Graphics command stream touches
// the persistent cache. Per-frame diagnostic data can cross other queues
// through ordinary RenderGraph edges.
#include "Render/Renderer/RenderScene.h"
#include "RHI/RHIQuery.h"

#define RVX_BAY_RENDER_OWNER 1
#include "BayLamp.h"
#undef RVX_BAY_RENDER_OWNER
#if defined(RVX_BAY_CART)
#include "BayReturn.h"
#endif

#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

namespace RVX::Bay
{
#if defined(RVX_BAY_COVERAGE)
    constexpr uint32 RVX_SIDE = 16;
    constexpr uint32 RVX_ROW = 32;
    constexpr uint32 RVX_WINDOW_PIXELS = 30720; // 160x192, 320x96 or 240x128
    constexpr uint32 RVX_HEADER = 256;
    constexpr uint32 RVX_MAGIC = 0x47323931;
#if defined(RVX_BAY_BUDGET)
    constexpr auto RVX_OUTPUT = "build/G295";
#elif defined(RVX_BAY_LAYERS)
    constexpr auto RVX_OUTPUT = "build/G293";
#elif defined(RVX_BAY_CART)
    constexpr auto RVX_OUTPUT = "build/G292";
#else
    constexpr auto RVX_OUTPUT = "build/G291";
#endif
#else
    constexpr uint32 RVX_SIDE = 9;
    constexpr uint32 RVX_ROW = 9;
    constexpr uint32 RVX_WINDOW_PIXELS = 64 * 64;
    constexpr uint32 RVX_HEADER = 224;
    constexpr uint32 RVX_MAGIC = 0x42323831;
    constexpr auto RVX_OUTPUT = "build/G28";
#endif
    constexpr uint32 RVX_BATCHES = RVX_SIDE * RVX_SIDE / RVX_ROW;
    static_assert(RVX_BATCHES < 32 && RVX_BATCHES * RVX_ROW == RVX_SIDE * RVX_SIDE);
    constexpr uint32 RVX_FIELD_OFFSET = 512;
    constexpr uint32 RVX_FIELD_BYTES = RVX_SIDE * RVX_SIDE * 16;
    constexpr uint32 RVX_AUDIT = RVX_FIELD_OFFSET + RVX_FIELD_BYTES + RVX_WINDOW_PIXELS * 64;
    constexpr uint32 RVX_PARTIAL_END = RVX_AUDIT + RVX_ROW * 256 * 16;
#if defined(RVX_BAY_COVERAGE)
    constexpr uint32 RVX_QUERY_COUNT = 6;
    constexpr uint32 RVX_SPLIT_BYTES = RVX_WINDOW_PIXELS * 8 * 16;
    static_assert(RVX_AUDIT + 160 == 1970848);
#else
    constexpr uint32 RVX_QUERY_COUNT = 2;
    static_assert(RVX_PARTIAL_END == 300816);
#endif

    struct Constants
    {
        Vec4 positionRange{}, colorPower{}, axisInner{}, centerOuter{};
        std::array<uint32,4> job{}, meta{};
#if defined(RVX_BAY_COVERAGE)
        Vec4 clipX{}, clipY{}, clipW{};
#endif
    };

    struct Generation
    {
        RHIBufferRef field;
        uint32 serial = 0;
        uint32 scheduled = 0;
        uint32 confirmed = 0;
        bool failed = false;
        bool Ready() const { return !failed && confirmed == (1u<<RVX_BATCHES)-1; }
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
#if defined(RVX_BAY_CART)
        std::array<uint32,6> restoration{};
        void EndInputCheck(std::chrono::steady_clock::time_point start)
        {
            const auto elapsed = std::chrono::steady_clock::now()-start;
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
            // Low byte contains the decision bits. Saturation is explicit
            // and checked independently before reporting the measurements.
            restoration[1] |= uint32(ns < 0 || ns >= 0xffffff ? 0xffffff : ns) << 8;
        }
#endif
        RHIQueryPoolRef timestamps;
        RHIBufferRef timing;
        uint32 storageBytes = RVX_PARTIAL_END;
        bool traceRecorded = false;
#if defined(RVX_BAY_COVERAGE)
        bool composed = false;
        bool reductionPending = false;
        bool reduced = false;
        bool Split() const { return storageBytes != RVX_PARTIAL_END; }
#endif
        uint32 readbackBytes = RVX_AUDIT;

        bool Updating() const { return constants.job[1]!=0; }
        bool Warm() const { return constants.job[2]==1; }

        bool Submit(const GPUCompletionToken& token)
        {
            if (!receipt || token.count!=1 || token.points[0].domain!=GPUQueueDomain::Graphics ||
                token.points[0].value==0 || token.points[0]!=receipt->point || !traceRecorded)
                return false;
#if defined(RVX_BAY_COVERAGE)
            if (!composed || reduced != Split() || reductionPending) return false;
#endif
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
#if defined(RVX_BAY_BUDGET)
            commands.DispatchRays({table,w,h,1});
            traceRecorded = true;
#else
            if (!commands.TryWriteTimestamp(timestamps.Get(),0)) return false;
            commands.DispatchRays({table,w,h,1});
            traceRecorded = commands.TryWriteTimestamp(timestamps.Get(),1) &&
                            commands.TryResolveQueries(timestamps.Get(),0,2,timing.Get(),0);
#endif
            return traceRecorded;
        }

#if defined(RVX_BAY_COVERAGE)
        bool Compute(RHICommandContext& commands, uint32 w, uint32 h, bool reduction)
        {
            if (commands.GetQueueType()!=RHICommandQueueType::Graphics) return false;
#if !defined(RVX_BAY_BUDGET)
            const uint32 first = reduction ? 2 : 4;
            if (!commands.TryWriteTimestamp(timestamps.Get(),first)) return false;
#endif
            if (reduction)
                commands.Dispatch(30,16,1); // 240 x 128 threads, remapped to the audit window
            else
                commands.Dispatch((w+7)/8,(h+7)/8,1);
#if !defined(RVX_BAY_BUDGET)
            if (!commands.TryWriteTimestamp(timestamps.Get(),first+1) ||
                !commands.TryResolveQueries(timestamps.Get(),first,2,timing.Get(),first*sizeof(uint64)))
                return false;
#endif
            if (reduction) reduced = true;
            else composed = true;
            return true;
        }
#endif
    };

    struct Key
    {
        uint64 scene{}, structure{}, surface{}, camera{}, cut{}, lamp{}, objects{};
        Vec3 position{}, direction{}, color{};
        float32 range{}, inner{}, outer{};
#if defined(RVX_BAY_COVERAGE)
        uint64 materials{};
        uint32 panel{};
#endif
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
#if defined(RVX_BAY_COVERAGE)
        uint32 panel=0;
        bool split=false;
#endif
        bool useCache=false;
#if defined(RVX_BAY_CART)
        bool requireStableGeometry=false;
        bool haveObservation=false;
        Key observed{};
        bool reuseEndpoint=false;
        bool rejectEndpoint=false;
        std::shared_ptr<Generation> saved;
        Key savedKey{};
        ReturnInputs savedInputs;
#endif
        bool keepPrevious=false;
        bool compactAudit=false;
        bool noAdd=false;
        uint32 serial=0;
        Key key{};
        std::shared_ptr<Generation> active;
        Key previousKey{};
        std::shared_ptr<Generation> previous;
        std::ofstream out;
#if defined(RVX_BAY_BUDGET)
        struct Sample
        {
            std::array<uint64,12> meta{};
            std::array<uint32,64> header{};
            std::array<uint32,6> restoration{};
        };
        static_assert(sizeof(Sample)==376);
        std::array<Sample,180> samples{};
        uint32 completed=0;

        ~Session()
        {
            // The sample's exit path is outside the benchmark window.
            // A truncated or missing file will be rejected by the launcher.
            if (out && completed==WarmupTicks()+120u)
                out.write(reinterpret_cast<const char*>(samples.data()),completed*sizeof(Sample));
        }
#endif
#if defined(RVX_BAY_LAYERS)
        std::ofstream table;
#endif

        bool Begin(const void* renderer)
        {
            namespace fs=std::filesystem;
            auto home=fs::canonical(fs::path(__FILE__).parent_path().parent_path().parent_path().parent_path()/RVX_OUTPUT);
#if defined(RVX_BAY_COVERAGE)
            const auto slices = Setting(L"RVX_G291_SLICES");
            if (slices != L"8" && slices != L"1") return false;
            split = slices == L"8";
            const auto selected = Setting(L"RVX_G291_PANEL");
            if (selected==L"wall") panel=1;
            else if (selected==L"floor") panel=2;
            else if (selected==L"seam") panel=3;
            else return false;
#endif
            fs::path dest=Setting(L"RVX_G28_OUTPUT");
            auto variant=Setting(L"RVX_G28_VARIANT");
#if defined(RVX_BAY_BUDGET)
            if (WarmupTicks()>60 || !split || fs::exists(dest/"budget.bin")) return false;
#endif
#if defined(RVX_BAY_CART)
            rejectEndpoint = variant == L"reject";
            reuseEndpoint = variant == L"restore" || rejectEndpoint;
            requireStableGeometry = variant == L"settled" || reuseEndpoint;
            if (requireStableGeometry) variant = L"cache";
#endif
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
#if defined(RVX_BAY_LAYERS)
            if (!split || variant!=L"reference" || fs::exists(dest/"layers.bin"))
                return false;
            table.open(dest/"layers.bin",std::ios::binary);
            if (!table) return false;
#endif
#if defined(RVX_BAY_BUDGET)
            out.open(dest/"budget.bin",std::ios::binary);
#else
            out.open(dest/"frames.bin",std::ios::binary);
#endif
            owner=renderer;
            return bool(out);
        }

        bool Prepare(Frame& frame, IRHIDevice& device, const RenderPassRecordContext& ctx,
                     const LightingLightCandidate& light
#if defined(RVX_BAY_COVERAGE)
                     , const auto& materials
#endif
#if defined(RVX_BAY_CART)
                     , const RayTracingSceneManager& manager
#endif
                     )
        {
            const auto& id=ctx.featureFrameIdentity;
            const auto& view=ctx.featureViewIdentity;
            if (!ctx.renderScene || !id.IsValid() || !view.IsValid() ||
                ctx.view.viewportWidth!=2560 || ctx.view.viewportHeight!=1440 ||
                ctx.litReflections || ctx.pointBounceProbe || !ctx.identity.graph ||
                device.GetBackendType()!=RHIBackendType::DX12) return false;
            const auto& rt=ctx.rayTracingScene;
            Key requested{view.sceneRuntimeId,rt.structuralHash,id.surfaceGeneration,
                view.cameraEntityPacked,ctx.renderScene->GetView().cameraCutRevision,
                light.lightId,Geometry(*ctx.renderScene),light.position,light.direction,
                light.color,light.range,light.innerConeRadians,light.outerConeRadians};
            if (!requested.objects || !requested.structure) return false;
#if defined(RVX_BAY_COVERAGE)
            // GBuffer3 holds a slot only. Anchor reuse to the full (slot,
            // generation) list of this pinned, immutable scene as well.
            if (ctx.diffuseGIDiagnosticView != RenderDiffuseGIDiagnosticView::RawDiffuse) return false;
            if (split)
            {
                frame.storageBytes += RVX_SPLIT_BYTES;
                frame.reductionPending = true;
            }
            requested.panel = panel;
            requested.materials = 14695981039346656037ull;
            for (const auto& material : materials)
            {
                const uint64 materialId = (uint64(material.materialIdHigh) << 32) | material.materialIdLow;
                requested.materials = (requested.materials ^ materialId) * 1099511628211ull;
            }
#endif

            auto& c=frame.constants;
            c.positionRange=Vec4(light.position,light.range);
            c.colorPower=Vec4(light.color,light.normalizedIntensity);
            c.axisInner=Vec4(glm::normalize(light.direction),std::cos(light.innerConeRadians));
#if defined(RVX_BAY_COVERAGE)
            constexpr Vec3 centers[] = {{-0.77f,1.9f,-4.8745f},{-1.4f,0,-1.4f},{-2.125f,0,0.2f}};
            c.centerOuter=Vec4(centers[panel-1],std::cos(light.outerConeRadians));
            const Mat4 rows=glm::transpose(ctx.view.jitteredViewProjectionMatrix);
            c.clipX=rows[0]; c.clipY=rows[1]; c.clipW=rows[3];
#else
            c.centerOuter=Vec4(-0.75f,1.9f,-4.8745f,std::cos(light.outerConeRadians));
#endif
            c.job={0,0,noAdd ? 3u : 0u,seed};
            if (compactAudit) frame.readbackBytes=RVX_HEADER;
            RenderGraph& graph=*ctx.identity.graph;
            frame.receipt=std::make_shared<Receipt>();
            if (!graph.ObserveExecution(frame.receipt)) return false;
#if defined(RVX_BAY_BUDGET)
            // Keep all algorithms on the direct estimator during engine
            // warmup. Start every measured run with an empty resident field.
            frame.readbackBytes=RVX_HEADER;
            bool schedule=useCache && ctx.effectTime.simulationTick>=WarmupTicks();
#else
            bool schedule = useCache;
#endif
#if defined(RVX_BAY_CART)
            // Do not dispatch a new partial field on every changing pose.
            // Clear the old field immediately, including on the first change.
            // In-flight frames still own the generation they recorded.
            if (requireStableGeometry && schedule)
            {
                if (haveObservation && !observed.Matches(requested))
                {
                    schedule = false;
                    active.reset();
                    previous.reset();
                    c.job={0,0,2,seed};
                }
                observed=requested;
                haveObservation=true;
            }
#endif
#if defined(RVX_BAY_CART)
            if (reuseEndpoint && schedule && !active && saved && saved->Ready())
            {
                // Only the object-revision hash is replaceable. The exact
                // cart transform, everything else in the scene, light and
                // camera identity must still match. No evidence is forged:
                // reuse the original sealed generation and completion.
                const auto start=std::chrono::steady_clock::now();
                frame.restoration[1]=1;
                Key candidate=requested;
                candidate.objects=savedKey.objects;
                if (candidate==savedKey)
                {
                    frame.restoration[1]|=2;
                    const bool exact=savedInputs.Matches(ctx,manager,seed,light.normalizedIntensity,false);
                    if (exact) frame.restoration[1]|=4;
                    bool matches=exact;
                    if (exact && rejectEndpoint)
                    {
                        matches=savedInputs.Matches(ctx,manager,seed,light.normalizedIntensity,true);
                        if (!matches) frame.restoration[1]|=16;
                    }
                    if (matches)
                    {
                        frame.restoration[1]|=8;
                        active=saved;
                        key=requested;
                    }
                }
                frame.EndInputCheck(start);
            }
#endif
            if (schedule)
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
#if defined(RVX_BAY_CART)
                    if (reuseEndpoint && !saved)
                    {
                        const auto start=std::chrono::steady_clock::now();
                        saved=active;
                        savedKey=requested;
                        savedInputs.Capture(ctx,manager,seed,light.normalizedIntensity);
                        frame.EndInputCheck(start);
                    }
#endif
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
#if defined(RVX_BAY_CART)
            if (reuseEndpoint && saved)
            {
                const uint64 resource=saved->field->GetResourceInstanceId().value;
                frame.restoration[0]=0x47325231u;
                frame.restoration[2]=saved->Ready() ? saved->serial : 0;
                frame.restoration[3]=savedInputs.RetainedBytes();
                frame.restoration[4]=uint32(resource);
                frame.restoration[5]=uint32(resource>>32);
            }
#endif
            const auto seq=id.frameSequence;
#if defined(RVX_BAY_LAYERS)
            // The shader indexes the same material snapshot by InstanceID.
            // Keep physical sequence numbers to detect gaps and stale tables.
            static_assert(sizeof(seq)==8 && sizeof(materials[0])==288);
            if (!seq || materials.size()!=160) return false;
            table.write(reinterpret_cast<const char*>(&seq),sizeof(seq));
            table.write(reinterpret_cast<const char*>(materials.data()),
                        static_cast<std::streamsize>(sizeof(materials[0])*materials.size()));
            if (!table) return false;
#endif
            const uint32 current=active ? active->serial : 0;
            c.meta={uint32(seq),uint32(seq>>32),current,uint32(ctx.effectTime.simulationTick)};
            frame.audit={seq,ctx.effectTime.simulationTick,view.sceneRuntimeId,light.lightId,
                requested.structure,rt.storageResourceId.value,current,
                active ? active->field->GetResourceInstanceId().value : 0,0,0,requested.cut,requested.objects};
            frame.view=ctx.view.jitteredViewProjectionMatrix;
#if defined(RVX_BAY_BUDGET)
            // Plane and shutter identity can be compared without reading
            // the full per-pixel audit or allocating per-pass timer queries.
            uint64 digest=14695981039346656037ull;
            for (uint32 col=0; col<4; ++col)
                for (uint32 row=0; row<4; ++row)
                    digest=(digest ^ std::bit_cast<uint32>(frame.view[col][row]))*1099511628211ull;
            frame.audit[9]=digest;
            return true;
#else
            RHIQueryPoolDesc q;
            q.type=RHIQueryType::Timestamp;
            q.queueType=RHICommandQueueType::Graphics;
            q.count=RVX_QUERY_COUNT;
            frame.timestamps=device.CreateQueryPool(q);
            RHIBufferDesc rb;
            rb.usage=RHIBufferUsage::CopyDst;
            rb.memoryType=RHIMemoryType::Readback;
            rb.size=sizeof(uint64) * RVX_QUERY_COUNT;
            frame.timing=device.CreateBuffer(rb);
            return frame.timing && frame.timestamps && frame.timestamps->GetTimestampFrequency()!=0 &&
                   ValidateRHIQueryPoolMetadata(*frame.timestamps,q.type,q.queueType);
#endif
        }

        bool Complete(Frame& f, const void* bytes)
        {
            std::array<uint32,RVX_HEADER/4> words{};
            std::memcpy(words.data(),bytes,sizeof(words));
#if !defined(RVX_BAY_BUDGET)
            if (words[1] || words[4] || !words[8])
            {
                // Preserve the raw rejected sample, never confirm the generation.
                out.write(reinterpret_cast<const char*>(f.audit.data()),sizeof(f.audit));
                out.write(reinterpret_cast<const char*>(&f.view),64);
                out.write(static_cast<const char*>(bytes),f.readbackBytes);
                out.flush();
            }
#endif
            if (words[1] || words[4] || words[52]!=RVX_MAGIC || !words[8] ||
                !std::equal(f.constants.meta.begin(),f.constants.meta.end(),words.begin()+12) ||
                !std::equal(f.constants.job.begin(),f.constants.job.end(),words.begin()+16) ||
                words[54]!=f.constants.job[1]) return false;
#if defined(RVX_BAY_COVERAGE)
            // Out-of-window candidates invalidate the entire capture.
            if (words[11]!=(split ? 8u : 1u) || words[55] || words[56]!=panel || words[57]+words[58]!=words[8] ||
                words[61]*words[62]!=RVX_WINDOW_PIXELS || words[63]>words[54] ||
                (!f.Warm() && words[57]) || (f.Warm() && (!words[57] || words[40] ||
                 !f.generation->Ready()))) return false;
#else
            if (f.Warm() && (words[32] || words[40] || !f.generation->Ready())) return false;
#endif
#if defined(RVX_BAY_BUDGET)
            if (completed>=samples.size() || completed!=f.audit[1]) return false;
            samples[completed++]={f.audit,words,f.restoration};
#else
            const void* mapped=f.timing->Map();
            if (!mapped) return false;
            uint64 times[RVX_QUERY_COUNT]{};
            std::memcpy(times,mapped,2*sizeof(uint64));
#if defined(RVX_BAY_COVERAGE)
            auto ticksData=static_cast<const uint8*>(mapped);
            if (split) std::memcpy(times+2,ticksData+16,16);
            std::memcpy(times+4,ticksData+32,16);
#endif
            f.timing->Unmap();
            const uint64 ticks=CalculateRHITimestampElapsedDelta(times[0],times[1],
                f.timestamps->GetTimestampValidBits());
            if (!ticks) return false;
            f.audit[9]=uint64(1.e9*double(ticks)/double(f.timestamps->GetTimestampFrequency()));
#if defined(RVX_BAY_COVERAGE)
            // Only the on-disk envelope uses words 9/10 for compute timings.
            // Do not alter the mapped diagnostic readback consumed by GI.
            words[9]=0;
            for (uint32 i = split ? 2u : 4u; i<6; i+=2)
            {
                const uint64 delta=CalculateRHITimestampElapsedDelta(times[i],times[i+1],
                    f.timestamps->GetTimestampValidBits());
                const double ns=1.e9*double(delta)/double(f.timestamps->GetTimestampFrequency());
                if (!(ns >= 1.0 && ns < 4294967296.0)) return false;
                words[8+i/2]=uint32(ns);
            }
#endif
            out.write(reinterpret_cast<const char*>(f.audit.data()),sizeof(f.audit));
            out.write(reinterpret_cast<const char*>(&f.view),64);
#if defined(RVX_BAY_COVERAGE)
            out.write(reinterpret_cast<const char*>(words.data()),RVX_HEADER);
#if defined(RVX_BAY_CART)
            if (f.restoration[0] && f.readbackBytes>=RVX_FIELD_OFFSET)
            {
                // CPU provenance in the unused tail of the audit file only.
                constexpr uint32 offset=RVX_FIELD_OFFSET-sizeof(f.restoration);
                out.write(static_cast<const char*>(bytes)+RVX_HEADER,offset-RVX_HEADER);
                out.write(reinterpret_cast<const char*>(f.restoration.data()),sizeof(f.restoration));
                out.write(static_cast<const char*>(bytes)+RVX_FIELD_OFFSET,f.readbackBytes-RVX_FIELD_OFFSET);
            }
            else
#endif
                out.write(static_cast<const char*>(bytes)+RVX_HEADER,f.readbackBytes-RVX_HEADER);
#else
            out.write(static_cast<const char*>(bytes),f.readbackBytes);
#endif
#endif
            if (out && f.Updating() && !f.generation->failed)
                f.generation->confirmed |= 1u << (f.constants.job[0]/RVX_ROW);
            return bool(out);
        }
    };

    static std::unique_ptr<Session> session;
}
