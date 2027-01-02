#pragma once

#include "RHI/RHICommandContext.h"
#include "RHI/RHIDevice.h"
#include "RHI/RHIQuery.h"
#include "RayTracing/IncidentObserver.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/Graph/RenderGraphExecution.h"
#include "Render/Passes/RenderPassRecordContext.h"
#include "Resources/RenderSubmissionTracker.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <vector>

namespace RVX::CoatTiming
{
    // One private process per series. Each query range is written exactly
    // once, including during warmup. No wrap, slot reuse, or per-frame poll.
    constexpr uint32 Capacity = 16384;

    struct Storage
    {
        RHIQueryPoolRef pool;
        RHIBufferRef readback;
        bool vulkan = false;

        bool Initialize(IRHIDevice& device)
        {
            const auto& caps = device.GetCapabilities();
            vulkan = device.GetBackendType() == RHIBackendType::Vulkan;
            if ((!vulkan && device.GetBackendType() != RHIBackendType::DX12) ||
                !caps.supportsTimestampQueries || !caps.timestampFrequency)
                return false;
            RHIQueryPoolDesc queries;
            queries.type = RHIQueryType::Timestamp;
            queries.queueType = RHICommandQueueType::Graphics;
            queries.count = Capacity * 4;
            queries.debugName = "CoatDispatchTimestamps";
            pool = device.CreateQueryPool(queries);
            if (!pool || !ValidateRHIQueryPoolMetadata(*pool, queries.type, queries.queueType) ||
                pool->GetCount() != queries.count || pool->GetTimestampFrequency() != caps.timestampFrequency)
                return false;
            RHIBufferDesc desc;
            desc.size = uint64(queries.count) * sizeof(uint64);
            desc.usage = RHIBufferUsage::CopyDst;
            desc.memoryType = RHIMemoryType::Readback;
            desc.debugName = "CoatDispatchReadback";
            readback = device.CreateBuffer(desc);
            return readback && readback->GetSize() >= desc.size;
        }
    };

    // This observer, not a pointer to the render owner, accompanies each
    // recording to retirement. Parallel command recording has disjoint pairs.
    struct Row final : IRenderGraphExecutionTerminalObserver
    {
        std::shared_ptr<Storage> store;
        RenderFrameIdentity frame{};
        RenderViewIdentity view{};
        uint64 simulationTick = 0;
        uint32 first = 0;
        bool presented = false;
        std::array<RHICommandContext*,2> contexts{};
        std::atomic<uint64> submitted{0};
        std::atomic<uint32> started{0}, ended{0};
        std::atomic<bool> failed{false}, retired{false};

        bool Begin(RHICommandContext& cmd, uint32 pass)
        {
            const uint32 query = first + pass * 2;
            if (cmd.GetQueueType() != RHICommandQueueType::Graphics ||
                (started.fetch_or(1u << pass) & (1u << pass))) return false;
            contexts[pass] = &cmd;
            return cmd.TryResetQueries(store->pool.Get(), query, 2) &&
                cmd.TryWriteTimestamp(store->pool.Get(), query);
        }

        bool End(RHICommandContext& cmd, uint32 pass)
        {
            const uint32 query = first + pass * 2;
            if (contexts[pass] != &cmd || (ended.fetch_or(1u << pass) & (1u << pass))) return false;
            contexts[pass] = nullptr;
            return cmd.GetQueueType() == RHICommandQueueType::Graphics &&
                cmd.TryWriteTimestamp(store->pool.Get(), query + 1) &&
                cmd.TryResolveQueries(store->pool.Get(), query, 2, store->readback.Get(), uint64(query)*sizeof(uint64));
        }

        void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
        {
            if (token.count != 1 || token.points[0].domain != GPUQueueDomain::Graphics ||
                !token.points[0].value || submitted.exchange(token.points[0].value) ||
                started != 3 || ended != 3)
                failed = true;
        }
        void OnRenderGraphAborted() noexcept override { failed = true; }
        void OnRenderGraphDeviceLost() noexcept override { failed = true; }
        void OnRenderGraphRetired() noexcept override
        {
            if (!submitted || retired.exchange(true)) failed = true;
        }
    };

    inline int Mode()
    {
        char selector[4]{};
        size_t length = 0;
        if (getenv_s(&length,selector,sizeof(selector),"RVX_COAT_TIMING") != 0) return -1;
        if (!length) return 0;
        return std::strcmp(selector,"1") == 0 ? 1 : -1;
    }

    class Session final : public IIncidentObserver
    {
    public:
        explicit Session(IRHIDevice& device) : m_device(device) {}
        bool Matches(const IRHIDevice* device) const { return device == &m_device; }

        bool Register(RenderFeatureGraphBuilder& builder, const RenderPassRecordContext& ctx,
                      RGBufferHandle counters) override
        {
            const uint64 sequence = ctx.identity.frameSequence;
            const auto& graph = builder.GetGraph();
            const auto* desc = graph.GetTextureDesc(ctx.view.depthTarget);
            const auto* buffer = graph.GetBufferDesc(counters);
            if (!sequence || !ctx.MatchesTargetGraph(graph) || ctx.featureFrameIdentity.frameSequence != sequence ||
                !ctx.featureFrameIdentity.IsValid() || !ctx.featureViewIdentity.IsValid() ||
                ctx.featureViewIdentity.role != ViewRole::Main || ctx.featureViewIdentity.subViewIndex != 0 ||
                !desc || desc->width != 2560 || desc->height != 1440 || ctx.diffuseGISamplesPerPixel != 4 ||
                !buffer || buffer->size != 256 || m_failed || m_pending.load() || m_rows.size() >= Capacity ||
                (!m_rows.empty() && m_rows.back()->frame.frameSequence >= sequence))
                return false;
            if (!m_storage)
            {
                auto storage = std::make_shared<Storage>();
                if (!storage->Initialize(m_device)) return false;
                m_storage = std::move(storage);
            }
            auto row = std::make_shared<Row>();
            row->store = m_storage;
            row->frame = ctx.featureFrameIdentity;
            row->view = ctx.featureViewIdentity;
            row->simulationTick = ctx.effectTime.simulationTick;
            row->first = static_cast<uint32>(m_rows.size()) * 4u;
            if (!ctx.identity.graph || !ctx.identity.graph->ObserveExecution(row)) return false;
            m_rows.push_back(row);
            m_pending.store(row.get());
            return true;
        }

        bool Begin(RHICommandContext& cmd, uint64 sequence, IncidentStage stage) override
        {
            auto* row = m_pending.load();
            return row && row->frame.frameSequence == sequence && Valid(stage) &&
                row->Begin(cmd, stage == IncidentStage::Trace ? 0u : 1u);
        }

        bool End(RHICommandContext& cmd, uint64 sequence, IncidentStage stage) override
        {
            auto* row = m_pending.load();
            return row && row->frame.frameSequence == sequence && Valid(stage) &&
                row->End(cmd, stage == IncidentStage::Trace ? 0u : 1u);
        }

        void Presented(const RenderViewHistoryIdentity& id) noexcept override
        {
            auto* row = m_pending.exchange(nullptr);
            if (!row || !id.IsValid() || row->frame != id.previousFrame || row->view != id.view ||
                row->presented || !row->submitted || row->failed)
            {
                m_failed = true;
                return;
            }
            row->presented = true;
        }

        void Abandoned(uint64) noexcept override
        {
            m_failed = true;
            if (auto* row = m_pending.exchange(nullptr)) row->failed = true;
        }

        // Only called after RenderContext::DrainForShutdown has retired the
        // submitted graphs. Never touch mapped memory on lost/aborted queues.
        bool Finish(RenderSubmissionTracker* tracker, bool drained) noexcept
        {
            bool ok = false;
            try { ok = drained && tracker && !m_failed && !m_pending.load() && Publish(*tracker); }
            catch (...) { ok = false; }
            m_pending.store(nullptr);
            m_rows.clear();
            m_storage.reset();
            return ok;
        }

    private:
        static bool Valid(IncidentStage stage)
        {
            return stage == IncidentStage::Trace || stage == IncidentStage::Resolve;
        }

        bool Publish(RenderSubmissionTracker& tracker)
        {
            if (!m_storage || m_rows.empty()) return false;
            uint64 prior = 0;
            for (const auto& row : m_rows)
            {
                const GPUCompletionPoint point{GPUQueueDomain::Graphics,row->submitted.load()};
                if (!row->retired || row->failed || !row->presented || point.value <= prior ||
                    tracker.Query(point) != GPUCompletionStatus::Completed)
                    return false;
                prior = point.value;
            }
            std::vector<std::array<uint64,4>> values(m_rows.size());
            const auto* bytes = m_storage->readback->Map();
            if (!bytes) return false;
            std::memcpy(values.data(),bytes,values.size()*sizeof(values.front()));
            m_storage->readback->Unmap();
            const uint8 bits = m_storage->pool->GetTimestampValidBits();
            const uint64 hz = m_storage->pool->GetTimestampFrequency();
            std::ostringstream text;
            text.imbue(std::locale::classic());
            text << std::setprecision(17)
                 << R"({"schema":"RVX.Specular.Timestamps.v1","queuePolicy":"GraphicsOnly","backend":")"
                 << (m_storage->vulkan ? "vulkan" : "dx12") << R"(","frequency":)" << hz
                 << R"(,"validBits":)" << unsigned(bits) << R"(,"rows":[)";
            for (size_t i=0; i<values.size(); ++i)
            {
                const auto& v = values[i];
                const auto& row = *m_rows[i];
                const auto ray = CalculateRHITimestampElapsedDelta(v[0],v[1],bits);
                const auto filter = CalculateRHITimestampElapsedDelta(v[2],v[3],bits);
                const auto span = CalculateRHITimestampElapsedDelta(v[0],v[3],bits);
                const auto gap = CalculateRHITimestampElapsedDelta(v[1],v[2],bits);
                if (!ray || !filter || span > hz * 60ull || ray > span || filter > span-ray ||
                    gap != span-ray-filter) return false;
                if (i) text << ',';
                text << R"({"frameSequence":)" << row.frame.frameSequence << R"(,"completion":)" << row.submitted.load()
                     << R"(,"simulationTick":)" << row.simulationTick
                     << R"(,"rayBegin":)" << v[0] << R"(,"rayEnd":)" << v[1]
                     << R"(,"filterBegin":)" << v[2] << R"(,"filterEnd":)" << v[3]
                     << R"(,"rayMs":)" << double(ray)*1000.0/double(hz)
                     << R"(,"filterMs":)" << double(filter)*1000.0/double(hz) << '}';
            }
            text << "]}\n";
            if (!text) return false;
            const std::string payload = text.str();
            std::FILE* out = nullptr;
            if (fopen_s(&out,"coat-timing.json","wbx") != 0 || !out) return false;
            const bool written = std::fwrite(payload.data(),1,payload.size(),out) == payload.size();
            return std::fclose(out) == 0 && written;
        }
        IRHIDevice& m_device;
        bool m_failed = false;
        std::atomic<Row*> m_pending{nullptr};
        std::shared_ptr<Storage> m_storage;
        std::vector<std::shared_ptr<Row>> m_rows;
    };

    // The timing executable admits a single render device. Its executor owns
    // the session through shutdown. Composition only takes a shared reference
    // at initialization. Graph callbacks never consult this rendezvous.
    inline std::mutex registryMutex;
    inline std::weak_ptr<Session> registered;

    inline bool Configure(IRHIDevice& device, std::shared_ptr<Session>& owner)
    {
        const std::lock_guard lock(registryMutex);
        if (owner || !registered.expired() || Mode() < 0) return false;
        if (Mode() == 0) return true;
        owner = std::make_shared<Session>(device);
        registered = owner;
        return true;
    }

    inline std::shared_ptr<Session> Lookup(const IRHIDevice* device)
    {
        const std::lock_guard lock(registryMutex);
        auto owner = registered.lock();
        return owner && owner->Matches(device) ? owner : nullptr;
    }
}
