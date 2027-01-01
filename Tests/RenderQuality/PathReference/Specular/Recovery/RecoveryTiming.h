#pragma once

#include "CoatTiming.h"
#include "RayTracing/IrradianceRecovery.h"

namespace RVX::RecoveryTiming
{
    // Reuse the validated Graphics query-pool allocation. Each recorded view
    // permanently owns six indices, even when some or all steps are absent.
    using CoatTiming::Storage;
    using CoatTiming::Mode;

    struct Camera
    {
        uint64 frame, tick;
        Mat4 projection, inverse;
        Vec4 eye;
        std::array<uint32, 4> settings;
    };
    static_assert(sizeof(Camera) == 176 && offsetof(Camera, settings) == 160);

    struct Row final : IRenderGraphExecutionTerminalObserver
    {
        std::shared_ptr<Storage> storage;
        RenderFrameIdentity frame{};
        RenderViewIdentity view{};
        Camera camera{};
        uint64 graph = 0, generation = 0, epoch = 0, cut = 0;
        uint32 first = 0, age = 0, count = 0;
        std::array<uint32, 3> control{};
        std::atomic<uint32> started{0}, ended{0}, coat{0};
        std::atomic<uint64> submitted{0};
        std::atomic<bool> failed{false}, retired{false};
        bool registered = false, presented = false;

        bool Add(const GISpatialStep& step)
        {
            if (count >= control.size() || registered || !step.name) return false;
            const auto expected = IrradianceRecovery::Steps(age)[count];
            if (!expected.name || step.spacing != expected.spacing || step.control != expected.control ||
                std::strcmp(step.name, expected.name) != 0)
                return false;
            control[count++] = step.control;
            return true;
        }

        // The two timestamps must surround exactly one Dispatch in a single
        // command context. A skipped, additional or duplicate step is fatal.
        bool Dispatch(RHICommandContext& cmd, uint32 pass, uint32 width, uint32 height)
        {
            if (cmd.GetQueueType() != RHICommandQueueType::Graphics || width != 2560 || height != 1440 ||
                pass >= count || (started.fetch_or(1u << pass) & (1u << pass)))
                return false;
            const uint32 query = first + pass*2;
            auto* pool = storage->pool.Get();
            if (!cmd.TryResetQueries(pool, query, 2) || !cmd.TryWriteTimestamp(pool, query))
                return false;
            cmd.Dispatch((width+7)/8, (height+7)/8, 1);
            if (!cmd.TryWriteTimestamp(pool, query+1) ||
                !cmd.TryResolveQueries(pool, query, 2, storage->readback.Get(), uint64(query)*sizeof(uint64)))
                return false;
            return !(ended.fetch_or(1u << pass) & (1u << pass));
        }

        void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
        {
            const uint32 mask = (1u << count)-1u;
            if (!registered || started != mask || ended != mask || coat != 3 ||
                token.count != 1 || token.points[0].domain != GPUQueueDomain::Graphics ||
                !token.points[0].value || submitted.exchange(token.points[0].value))
                failed = true;
        }
        void OnRenderGraphAborted() noexcept override { failed = true; }
        void OnRenderGraphDeviceLost() noexcept override { failed = true; }
        void OnRenderGraphRetired() noexcept override
        {
            if (!submitted || retired.exchange(true)) failed = true;
        }
    };

    class Session final : public IIncidentObserver
    {
    public:
        explicit Session(IRHIDevice& device) : m_device(device) {}
        bool Matches(const IRHIDevice* device) const { return device == &m_device; }

        std::shared_ptr<Row> Arm(RenderFeatureGraphBuilder& builder, const RenderPassRecordContext& ctx, uint32 age)
        {
            const auto& view = ctx.view;
            const auto* desc = builder.GetGraph().GetTextureDesc(view.depthTarget);
            const uint64 sequence = ctx.identity.frameSequence;
            if (!ctx.MatchesTargetGraph(builder.GetGraph()) || m_failed || m_pending.load() ||
                !age || age > IrradianceRecovery::RVX_STEADY || ctx.diffuseGISamplesPerPixel != 4 ||
                !desc || desc->width != 2560 || desc->height != 1440 ||
                !ctx.featureFrameIdentity.IsValid() || ctx.featureFrameIdentity.frameSequence != sequence ||
                !ctx.featureViewIdentity.IsValid() || ctx.featureViewIdentity.role != ViewRole::Main ||
                ctx.featureViewIdentity.subViewIndex || (!m_rows.empty() && m_rows.back()->frame.frameSequence >= sequence))
                return {};
            if (!m_storage)
            {
                m_storage = std::make_shared<Storage>();
                if (!m_storage->Initialize(m_device)) return {};
            }
            if (m_rows.size() >= m_storage->pool->GetCount()/6u) return {};
            auto row = std::make_shared<Row>();
            row->storage = m_storage;
            row->first = static_cast<uint32>(m_rows.size())*6u;
            row->age = age;
            row->frame = ctx.featureFrameIdentity;
            row->view = ctx.featureViewIdentity;
            row->graph = ctx.identity.graphIdentity;
            row->generation = ctx.identity.graphRecordingGeneration;
            row->epoch = ctx.identity.recordEpoch;
            const auto tick = ctx.effectTime.simulationTick;
            row->camera = {sequence, tick, view.jitteredViewProjectionMatrix, view.inverseJitteredViewProjectionMatrix,
                           Vec4(view.cameraPosition, 1000.0f), {2560,1440,4,
                           uint32(tick) ^ (ctx.effectTime.deterministicSeed * 0x9e3779b9u)}};
            if (!ctx.identity.graph->ObserveExecution(row)) return {};
            m_rows.push_back(row);
            m_pending.store(row.get());
            return row;
        }

        bool Register(RenderFeatureGraphBuilder& builder, const RenderPassRecordContext& ctx,
                      RGBufferHandle counters) override
        {
            auto* row = m_pending.load();
            const auto* buffer = builder.GetGraph().GetBufferDesc(counters);
            if (!row || row->registered || !buffer || buffer->size != 256 ||
                !ctx.MatchesTargetGraph(builder.GetGraph()) || row->graph != ctx.identity.graphIdentity ||
                row->generation != ctx.identity.graphRecordingGeneration || row->epoch != ctx.identity.recordEpoch ||
                row->frame != ctx.featureFrameIdentity || row->view != ctx.featureViewIdentity ||
                row->count != uint32(row->age<=16)+uint32(row->age<=8)+uint32(row->age<=4))
                return false;
            row->registered = true;
            return true;
        }

        bool End(RHICommandContext& cmd, uint64 sequence, IncidentStage stage) override
        {
            const uint32 bit = stage == IncidentStage::Trace ? 1u : stage == IncidentStage::Resolve ? 2u : 0u;
            auto* row = m_pending.load();
            return row && bit && cmd.GetQueueType() == RHICommandQueueType::Graphics &&
                   sequence == row->frame.frameSequence && !(row->coat.fetch_or(bit) & bit);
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
            row->cut = id.cameraCutRevision;
            row->presented = true;
        }

        void Abandoned(uint64) noexcept override
        {
            m_failed = true;
            if (auto* row = m_pending.exchange(nullptr)) row->failed = true;
        }

        bool Finish(RenderSubmissionTracker* tracker, bool drained) noexcept
        {
            bool success = false;
            try { success = drained && tracker && !m_failed && !m_pending.load() && Publish(*tracker); }
            catch (...) { success = false; }
            m_pending.store(nullptr);
            m_rows.clear();
            m_storage.reset();
            return success;
        }

    private:
        static bool Write(const char* path, const void* bytes, size_t size)
        {
            std::FILE* out = nullptr;
            if (fopen_s(&out, path, "wbx") != 0 || !out) return false;
            const bool ok = std::fwrite(bytes, 1, size, out) == size;
            return std::fclose(out) == 0 && ok;
        }

        bool Publish(RenderSubmissionTracker& tracker)
        {
            if (!m_storage || m_rows.empty()) return false;
            uint64 prior = 0;
            for (const auto& row : m_rows)
            {
                const GPUCompletionPoint point{GPUQueueDomain::Graphics, row->submitted.load()};
                if (!row->retired || row->failed || !row->presented || point.value <= prior ||
                    tracker.Query(point) != GPUCompletionStatus::Completed)
                    return false;
                prior = point.value;
            }
            std::vector<std::array<uint64,6>> times(m_rows.size());
            const auto* bytes = static_cast<const uint8*>(m_storage->readback->Map());
            if (!bytes) return false;
            for (size_t i=0; i<m_rows.size(); ++i)
            {
                const auto& row = *m_rows[i];
                if (row.count)
                    std::memcpy(times[i].data(), bytes+row.first*sizeof(uint64), row.count*2*sizeof(uint64));
            }
            m_storage->readback->Unmap();
            const uint8 bits = m_storage->pool->GetTimestampValidBits();
            const uint64 hz = m_storage->pool->GetTimestampFrequency();
            std::ostringstream text;
            text.imbue(std::locale::classic());
            text << R"({"schema":"RVX.Irradiance.Dispatch.v1","queuePolicy":"GraphicsOnly","backend":")"
                 << (m_storage->vulkan ? "vulkan" : "dx12") << R"(","frequency":)" << hz
                 << R"(,"validBits":)" << unsigned(bits) << R"(,"rows":[)";
            std::vector<Camera> cameras;
            for (size_t i=0; i<m_rows.size(); ++i)
            {
                const auto& row = *m_rows[i];
                cameras.push_back(row.camera);
                if (i) text << ',';
                text << R"({"frame":)" << row.frame.frameSequence << R"(,"tick":)" << row.camera.tick
                     << R"(,"scene":)" << row.frame.sceneRevision << R"(,"cut":)" << row.cut
                     << R"(,"surface":)" << row.frame.surfaceGeneration << R"(,"configuration":)" << row.frame.configurationRevision
                     << R"(,"runtime":)" << row.view.sceneRuntimeId << R"(,"camera":)" << row.view.cameraEntityPacked
                     << R"(,"graph":)" << row.graph << R"(,"generation":)" << row.generation << R"(,"epoch":)" << row.epoch
                     << R"(,"completion":)" << row.submitted.load() << R"(,"age":)" << row.age
                     << R"(,"query":)" << row.first << R"(,"passes":[)";
                for (uint32 j=0; j<row.count; ++j)
                {
                    const auto begin = times[i][j*2], end = times[i][j*2+1];
                    if (!CalculateRHITimestampElapsedDelta(begin, end, bits)) return false;
                    if (j) text << ',';
                    text << R"({"spacing":)" << (4u<<j) << R"(,"control":)" << row.control[j]
                         << R"(,"begin":)" << begin << R"(,"end":)" << end << '}';
                }
                text << "]}";
            }
            text << "]}\n";
            const std::string payload = text.str();
            return text && Write("camera.bin", cameras.data(), cameras.size()*sizeof(Camera)) &&
                   Write("recovery-timing.json", payload.data(), payload.size());
        }

        IRHIDevice& m_device;
        bool m_failed = false;
        std::atomic<Row*> m_pending{nullptr};
        std::shared_ptr<Storage> m_storage;
        std::vector<std::shared_ptr<Row>> m_rows;
    };

    inline std::mutex registryMutex;
    inline std::weak_ptr<Session> registered;

    inline bool Configure(IRHIDevice& device, std::shared_ptr<Session>& owner)
    {
        const std::lock_guard lock(registryMutex);
        if (owner || !registered.expired() || Mode() != 1) return false;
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
