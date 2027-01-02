#pragma once

#include "ClusterReplay.h"
#include "WalkPool.h"

namespace RVX::GorgeLab::Walk
{
    using IndexDetail::evidence;

    struct Decision
    {
        Cluster::Draw draw;
        const char* status = "source";
    };

    struct Choice : Decision
    {
        RHIBuffer* buffer = nullptr;
    };

    struct Frame
    {
        uint64 sequence = 0;
        uint64 tick = 0;
        uint64 completion = 0;
        uint64 buffer = 0;
        int requested = -1;
        int resident = -1;
        uint32 count = 0;
        uint32 selected = 0;
        bool qualified = false;
        std::array<Decision, 24> draws{};
    };

    inline std::vector<Frame> history;
    inline std::atomic<Frame*> active{nullptr};
    inline RenderSubmissionTracker* tracker = nullptr;
    inline Slot* imported = nullptr;

    class FrameGuard
    {
    public:
        FrameGuard(uint64 sequence, RenderSubmissionTracker* owner)
        {
            if (!adopted.load())
                return;
            Require(!active.load() && sequence && owner && history.size() < 8192, "Invalid walk frame owner");
            if (history.empty())
                history.reserve(4096);
            pool.Begin();
            tracker = owner;
            imported = nullptr;
            m_frame = &history.emplace_back();
            m_frame->sequence = sequence;
            active.store(m_frame);
        }

        FrameGuard(const FrameGuard&) = delete;
        FrameGuard& operator=(const FrameGuard&) = delete;

        ~FrameGuard()
        {
            if (!m_frame)
                return;
            active.store(nullptr);
            // Never recycle an acquired slot without a real final completion.
            if (!m_frame->completion)
            {
                if (imported)
                    pool.invalid = true;
                history.pop_back();
            }
            imported = nullptr;
            tracker = nullptr;
        }

        void Presented(GPUCompletionPoint point, bool qualified)
        {
            if (!m_frame)
                return;
            Require(point.value && point.domain == GPUQueueDomain::Graphics && !m_frame->completion,
                    "Invalid walk completion");
            m_frame->completion = point.value;
            m_frame->qualified = qualified;
            if (imported)
            {
                imported->last = point;
                imported->reserved = false;
            }
        }

    private:
        Frame* m_frame = nullptr;
    };

    inline RGBufferHandle Import(RenderGraph& graph, bool eligible, uint64 tick, IRHIDevice* device)
    {
        auto* frame = active.load();
        if (!eligible || !frame || !IndexDetail::published.load(std::memory_order_acquire))
            return {};
        Require(!imported && frame->requested < 0 && tracker && device, "Repeated walk import");
        frame->tick = tick;
        if (tick >= Ticks || IndexDetail::error.load())
            return {};
        const int target = static_cast<int>(tick / Step);
        frame->requested = target;
        pool.Advance(*device, *tracker, tick, target);
        if (pool.invalid || pool.current.page != target)
            return {};
        frame->resident = target;
        if (!pool.bound)
            return {};
        imported = pool.bound;
        imported->reserved = true;
        frame->buffer = imported->buffer->GetResourceInstanceId().value;
        const auto result = graph.ImportBuffer(imported->buffer, RHIResourceState::IndexBuffer);
        Require(result.IsValid(), "Walk IB was not imported");
        return result;
    }

    inline RGBufferHandle Declare(RenderGraphBuilder& builder, RGBufferHandle buffer)
    {
        if (!buffer.IsValid())
            return {};
        const auto read = builder.Read(buffer, RHIResourceState::IndexBuffer);
        Require(read.IsValid(), "Cannot declare streamed IB");
        return read;
    }

    inline bool Retain(RenderGraphPassContext& context, RHIBuffer* buffer)
    {
        return imported && imported->buffer.Get() == buffer &&
               context.RetainSubmissionResource(Ref<RefCounted>(imported->buffer));
    }

    template<typename Packet>
    Choice Select(const Packet& item, RHIBuffer* original, const RenderScene& scene,
                  uint64 sequence, bool instanced, bool skinned)
    {
        const auto& packet = item.packet;
        const auto& args = packet.arguments;
        Choice choice;
        choice.buffer = original;
        auto& d = choice.draw;
        d.inputCount = d.submittedCount = args.indexCount;
        d.firstIndex = args.firstIndex;
        const Frame* frame = active.load();
        const auto* raster = Cluster::current;
        const uint64 asset = item.geometryAssetId.value;
        if (!frame || !raster || (asset != sources.wallAsset && asset != sources.controlAsset))
            return choice;

        const auto rock = sources.Find(asset, packet.objectId);
        const auto* object = scene.FindObject(packet.objectId);
        Require(frame->sequence == sequence && rock.node >= 66 && rock.node <= 89 &&
                original && object && !instanced && !skinned && !object->HasSkinningData() &&
                !packet.pipelineKey.requiresUV1 && packet.geometryKey.mesh == object->mesh &&
                packet.submeshIndex == 0 && packet.geometryKey.submeshIndex == 0 &&
                packet.geometryKey.indexType == MeshUploadIndexType::UInt32 &&
                packet.materialKey.material.IsValid() && packet.materialKey.materialMode == RenderMaterialMode::Opaque &&
                args.instanceCount == 1 && !args.firstIndex && !args.vertexOffset && !args.firstInstance &&
                args.indexCount == (rock.index == 211 ? IndexDetail::IndexCount : 60522u), "Wrong Direct rock shape");
        d.mesh = rock.index;
        d.node = static_cast<uint32>(rock.node);
        d.materialSlot = packet.materialKey.material.slot;
        d.meshSlot = packet.geometryKey.mesh.slot;
        d.meshGeneration = packet.geometryKey.mesh.generation;
        d.original = d.bound = original->GetResourceInstanceId().value;
        if (d.mesh == 212)
        {
            choice.status = "control";
            return choice;
        }
        if (!pool.route.stream)
            return choice;
        if (!IndexDetail::published.load(std::memory_order_acquire) || IndexDetail::error.load() ||
            !d.original || original != evidence.original.Get() || packet.geometryKey.mesh != evidence.mesh ||
            object->meshContentRevision != evidence.revision)
        {
            choice.status = "identity-fallback";
            return choice;
        }
        if (frame->resident < 0 || frame->resident != frame->requested || frame->resident != pool.current.page)
        {
            choice.status = "missing";
            return choice;
        }
        const auto& cuts = pool.current.cuts;
        const auto cut = std::find_if(cuts.begin(), cuts.end(), [&](const auto& c) { return c.node == d.node; });
        if (cut == cuts.end())
        {
            choice.status = "full-range";
            return choice;
        }
        if (!Cluster::SameTransform(object->worldMatrix, cut->transform))
        {
            choice.status = "transform-fallback";
            return choice;
        }
        const auto& view = raster->view;
        const auto& projection = IsValidRenderTemporalJitter(view.currentTemporalJitter)
            ? view.jitteredViewProjectionMatrix : view.viewProjectionMatrix;
        const Cluster::ClipPlanes proof(projection, object->worldMatrix);
        if (!std::all_of(cut->omitted.begin(), cut->omitted.end(),
                         [&](const auto& box) { return proof.Excludes(box); }))
        {
            choice.status = "projection-fallback";
            return choice;
        }
        Require(imported && imported->reserved && raster->candidate &&
                imported->buffer.Get() == raster->candidate && frame->buffer != d.original &&
                frame->buffer == raster->candidate->GetResourceInstanceId().value &&
                uint64(cut->first + cut->count) * sizeof(uint32) <= pool.publications.back().bytes,
                "Missing or stale walk IB");
        choice.buffer = raster->candidate;
        d.submittedCount = cut->count;
        d.firstIndex = cut->first;
        d.bound = frame->buffer;
        choice.status = "selected";
        return choice;
    }

    inline void Recorded(const Choice& choice, uint32 count, uint32 firstIndex)
    {
        const auto& d = choice.draw;
        if (!d.node)
            return;
        Frame* frame = active.load();
        Require(frame && frame->count < frame->draws.size() && count == d.submittedCount &&
                firstIndex == d.firstIndex && choice.buffer->GetResourceInstanceId().value == d.bound &&
                std::none_of(frame->draws.begin(), frame->draws.begin() + frame->count,
                             [&](const Decision& prior) { return prior.draw.node == d.node; }),
                "Duplicate or changed walk draw");
        frame->draws[frame->count++] = choice;
        frame->selected += d.submittedCount < d.inputCount;
    }

    inline std::ofstream NewFile(const std::filesystem::path& path)
    {
        Require(!std::filesystem::exists(path), "Walk evidence must use fresh paths");
        std::ofstream out(path, std::ios::binary);
        out.exceptions(std::ios::failbit | std::ios::badbit);
        out.imbue(std::locale::classic());
        return out;
    }

    inline void Flush(bool healthy)
    {
        if (!adopted.load())
            return;
        pool.Stop();
        Require(!active.load() && !history.empty() && healthy && !IndexDetail::error.load() &&
                IndexDetail::published.load(std::memory_order_acquire), "Incomplete walk shutdown");
        const auto path = AbsoluteEnvironmentPath(L"RVX_WALK_REPORT");
        auto draws = NewFile(path);
        auto frames = NewFile(path.parent_path() / "frames.csv");
        auto info = NewFile(path.parent_path() / "walk.json");
        frames << "frame,tick,completion,qualified,requested,resident,buffer,draws,selected\n";
        draws << "frame,completion,node,mesh,materialSlot,meshSlot,meshGeneration,inputCount,submittedCount,"
                 "firstIndex,originalBuffer,boundBuffer,decision,qualified,tick,page\n";
        size_t total = 0;
        for (const auto& frame : history)
        {
            frames << frame.sequence << ',' << frame.tick << ',' << frame.completion << ',' << frame.qualified
                   << ',' << frame.requested << ',' << frame.resident << ',' << frame.buffer << ','
                   << frame.count << ',' << frame.selected << '\n';
            for (uint32 i = 0; i < frame.count; ++i)
            {
                const auto& d = frame.draws[i].draw;
                draws << frame.sequence << ',' << frame.completion << ',' << d.node << ',' << d.mesh << ','
                      << d.materialSlot << ',' << d.meshSlot << ',' << d.meshGeneration << ',' << d.inputCount
                      << ',' << d.submittedCount << ',' << d.firstIndex << ',' << d.original << ',' << d.bound
                      << ',' << frame.draws[i].status << ',' << frame.qualified << ',' << frame.tick << ','
                      << frame.requested << '\n';
                ++total;
            }
        }
        frames.close();
        draws.close();
        info << "{\"schema\":\"RVX.Gorge.Walk.v1\",\"valid\":" << (pool.invalid ? "false" : "true")
             << ",\"mode\":\"" << (pool.route.stream ? "stream" : "source")
             << "\",\"indexSha256\":\"" << IndexSha << "\",\"meshSlot\":" << evidence.mesh.slot
             << ",\"meshGeneration\":" << evidence.mesh.generation << ",\"sourceRevision\":" << evidence.sourceRevision
             << ",\"contentRevision\":" << evidence.revision << ",\"uploadCompletion\":" << evidence.completion.value
             << ",\"originalBuffer\":" << evidence.original->GetResourceInstanceId().value
             << ",\"frames\":" << history.size() << ",\"draws\":" << total << ",\"reads\":" << pool.reads
             << ",\"readBytes\":" << pool.readBytes << ",\"uploads\":" << pool.uploads
             << ",\"uploadedBytes\":" << pool.uploadedBytes << ",\"peakAllocatedBytes\":" << pool.allocated
             << ",\"errors\":" << std::count(pool.rejected.begin(), pool.rejected.end(), true)
             << ",\"rejectedPages\":[";
        bool first = true;
        for (int page = 0; page < Pages; ++page)
            if (pool.rejected[page])
            {
                info << (first ? "" : ",") << page;
                first = false;
            }
        info << "],\"pages\":[";
        first = true;
        for (const auto& entry : pool.publications)
        {
            info << (first ? "" : ",") << "{\"page\":" << entry.page << ",\"buffer\":" << entry.buffer
                 << ",\"bytes\":" << entry.bytes << ",\"bufferSha256\":\"" << entry.digest << "\"}";
            first = false;
        }
        info << "]}\n";
        info.close();
    }
}
