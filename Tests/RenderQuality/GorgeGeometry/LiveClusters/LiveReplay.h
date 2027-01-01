#pragma once

#include "LivePlan.h"
#include "LiveWorker.h"
#include "WalkReplay.h"

#include <algorithm>
#include <chrono>
#include <future>
#include <utility>

namespace RVX::GorgeLab::Live
{
    using IndexDetail::Require;
    using Walk::pool;

    struct Range
    {
        uint32 node = 0;
        uint32 first = 0;
        uint32 count = 0;
        std::string omissions;
    };

    struct Event
    {
        Request request;
        uint64 settled = 0;
        const char* status = "pending";
        uint64 buffer = 0;
        size_t bytes = 0;
        std::string digest;
        std::vector<Range> ranges;
        Result traffic;
    };

    // One outstanding CPU transaction. Neither the worker nor the cooked
    // archive sees an RHI pointer. Only Poll can publish to a graphics slot.
    class Controller
    {
    public:
        void Observe(uint32 node, const Mat4& projection, const Mat4& world)
        {
            if (!m_view.visible.empty())
                Require(projection == m_view.projection, "Mixed raster projections in one view");
            m_view.projection = projection;
            m_view.visible.push_back({node,world});
        }

        void BeginFrame()
        {
            Require(!m_stopped, "Live session already stopped");
            if (m_session != source)
            {
                // Never close an adapter still in use by a previous job.
                // Its strong capture keeps it alive through the final read.
                if (m_session || m_lastTick)
                    ++m_epoch;
                m_session = source;
                m_lastTick.reset();
                m_requested = -1;
                Drop();
            }
            m_view = {};
        }

        void Advance(IRHIDevice& device, uint64 sequence, uint64 tick)
        {
            if (m_lastTick && (tick < *m_lastTick || tick - *m_lastTick > 1u))
            {
                ++m_epoch;
                m_requested = -1;
                Drop();
            }
            m_lastTick = tick;
            Poll(device,sequence);
        }

        void Schedule(const Walk::Frame& frame)
        {
            if (m_stopped || !frame.qualified || !m_session || m_session != source ||
                m_view.visible.empty() || m_job.valid() || m_ready || pool.invalid)
                return;
            const auto count = std::count_if(frame.draws.begin(),frame.draws.begin()+frame.count,
                [](const Walk::Decision& d) { return d.draw.mesh == 211; });
            Require(static_cast<size_t>(count) == m_view.visible.size(), "Incomplete visible rock set");
            std::sort(m_view.visible.begin(),m_view.visible.end(),
                      [](const auto& a, const auto& b) { return a.node < b.node; });
            if (m_requested >= 0)
            {
                const auto& prior = events.back().request;
                const bool changed = !std::equal(prior.visible.begin(),prior.visible.end(),
                    m_view.visible.begin(),m_view.visible.end(),
                    [](const auto& a,const auto& b) { return a.node == b.node && a.world == b.world; });
                if (prior.tick == frame.tick || (!changed && frame.tick - prior.tick < 12u))
                    return;
            }
            Require(events.size() < 8192, "View stream exceeded the experiment limit");
            m_view.sequence = frame.sequence;
            m_view.tick = frame.tick;
            m_view.epoch = m_epoch;
            m_view.generation = static_cast<int>(events.size()+1);
            auto& event = events.emplace_back();
            event.request = std::move(m_view);
            m_requested = event.request.generation;
            Drop();
            try
            {
                m_job = std::async(std::launch::async, [input=m_session,request=event.request]()
                {
                    return Worker{}.Run(*input,request);
                });
            }
            catch (const std::exception&)
            {
                event.status = "stopped";
                pool.invalid = true;
            }
        }

        int Requested() const { return m_requested; }

        [[nodiscard]] bool IsCurrent(const Request& request) const
        {
            return !m_stopped && m_session && m_session == source &&
                   request.epoch == m_epoch && request.generation == m_requested;
        }

        void Stop()
        {
            m_stopped = true;
            if (m_job.valid())
            {
                m_job.wait();
                Receive();
            }
            if (m_ready)
                Finish(events.back(),"stopped",0);
            if (m_session)
                m_session->Close();
            m_session.reset();
            m_requested = -1;
            pool.Stop();
        }

        std::vector<Event> events;
        uint64 peakCache = 0;

    private:
        void Drop()
        {
            pool.current = {};
            pool.bound = nullptr;
        }

        void Receive()
        {
            try
            {
                m_ready = m_job.get();
                peakCache = (std::max)(peakCache,m_ready->cacheBytes);
            }
            catch (const std::exception& error)
            {
                std::fprintf(stderr, "Live geometry planning failed: %s\n", error.what());
                events.back().status = "stopped";
                pool.invalid = true;
            }
        }

        void Finish(Event& event, const char* status, uint64 frame)
        {
            event.status = status;
            event.settled = frame;
            m_ready->payload = {};
            m_ready->omissions.clear();
            event.traffic = std::move(*m_ready);
            m_ready.reset();
        }

        void Poll(IRHIDevice& device, uint64 sequence)
        {
            if (m_job.valid() && m_job.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
                Receive();
            if (!m_ready)
                return;
            auto& event = events.back();
            if (!IsCurrent(event.request))
            {
                Finish(event,"stale",sequence);
                return;
            }
            if (!m_ready->failed.empty())
            {
                Finish(event,"failed",sequence);
                return;
            }
            auto& payload = m_ready->payload;
            Require(payload.page == m_requested && payload.cuts.size()==m_ready->omissions.size() &&
                    payload.buffer.size() <= Walk::Capacity && payload.cuts.empty() == payload.buffer.empty(),
                    "Unbound dynamic geometry payload");
            if (!payload.buffer.empty())
            {
                auto* slot = pool.Upload(device,*Walk::tracker,payload.buffer);
                if (!slot)
                    return;
                pool.bound = slot;
                event.buffer = slot->buffer->GetResourceInstanceId().value;
            }
            event.bytes = payload.buffer.size();
            event.digest = payload.digest;
            for (size_t i = 0; i < payload.cuts.size(); ++i)
            {
                const auto& cut = payload.cuts[i];
                event.ranges.push_back({cut.node,cut.first,cut.count,std::move(m_ready->omissions[i])});
            }
            pool.publications.push_back({payload.page,event.buffer,event.bytes,payload.digest});
            std::vector<uint8>().swap(payload.buffer);
            pool.current = std::move(payload);
            Finish(event,"ready",sequence);
        }

        std::shared_ptr<ISource> m_session;
        bool m_stopped = false;
        std::future<Result> m_job;
        std::optional<Result> m_ready;
        std::optional<uint64> m_lastTick;
        Request m_view;
        int m_requested = -1;
        uint64 m_epoch = 1;
    };

    inline Controller controller;

    struct Camera
    {
        uint64 sequence = 0;
        uint64 tick = 0;
        std::array<float,32> values{};
    };

    inline Camera currentCamera{};
    inline std::vector<Camera> cameras;

    inline void CaptureView(const Walk::Frame& frame, const ViewData& view)
    {
        Require(currentCamera.sequence == 0, "Duplicate live camera for a single view");
        currentCamera.sequence = frame.sequence;
        currentCamera.tick = frame.tick;
        const auto& raster = IsValidRenderTemporalJitter(view.currentTemporalJitter)
            ? view.jitteredViewProjectionMatrix : view.viewProjectionMatrix;
        for (int row=0; row<4; ++row)
            for (int col=0; col<4; ++col)
            {
                currentCamera.values[4*row+col] = view.viewProjectionMatrix[col][row];
                currentCamera.values[16+4*row+col] = raster[col][row];
            }
    }

    class FrameGuard
    {
    public:
        FrameGuard(uint64 sequence, RenderSubmissionTracker* owner)
        {
            if (!adopted.load())
                return;
            // Reuse only the slot allocator and per-draw safety checks.
            // The authored-camera index and 29-tick route are never opened.
            pool.initialized = true;
            pool.route.stream = source != nullptr;
            if (cameras.empty())
                cameras.reserve(4096);
            currentCamera = {};
            controller.BeginFrame();
            m_frame.emplace(sequence,owner);
        }

        void Presented(GPUCompletionPoint point, bool qualified)
        {
            if (!m_frame)
                return;
            m_frame->Presented(point,qualified);
            if (currentCamera.sequence)
                cameras.push_back(currentCamera);
            controller.Schedule(*Walk::active.load());
        }
    private:
        std::optional<Walk::FrameGuard> m_frame;
    };

    inline RGBufferHandle Import(RenderGraph& graph, bool eligible, const ViewData& view,
                                 uint64 tick, IRHIDevice* device)
    {
        auto* frame = Walk::active.load();
        if (!eligible || !frame || !IndexDetail::published.load(std::memory_order_acquire))
            return {};
        Require(!Walk::imported && Walk::tracker && device, "Invalid live view graph");
        frame->tick = tick;
        CaptureView(*frame,view);
        if (!source || IndexDetail::error.load() || pool.invalid)
            return {};
        controller.Advance(*device,frame->sequence,tick);
        frame->requested = controller.Requested();
        if (frame->requested < 0 || pool.current.page != frame->requested || pool.invalid)
            return {};
        frame->resident = frame->requested;
        if (!pool.bound)
            return {};
        Walk::imported = pool.bound;
        Walk::imported->reserved = true;
        frame->buffer = Walk::imported->buffer->GetResourceInstanceId().value;
        const auto input = graph.ImportBuffer(Walk::imported->buffer,RHIResourceState::IndexBuffer);
        Require(input.IsValid(), "Live view buffer unavailable");
        return input;
    }

    template<typename Packet>
    Walk::Choice Select(const Packet& item, RHIBuffer* original, const RenderScene& scene,
                        uint64 sequence, bool instanced, bool skinned)
    {
        auto result = Walk::Select(item,original,scene,sequence,instanced,skinned);
        // source is published by the sample before the release to adopted.
        // Unrelated opaque packets may execute during scene preparation.
        if (result.draw.mesh == 211 && adopted.load(std::memory_order_acquire) && source)
        {
            const auto& view = Cluster::current->view;
            const auto& projection = IsValidRenderTemporalJitter(view.currentTemporalJitter)
                ? view.jitteredViewProjectionMatrix : view.viewProjectionMatrix;
            controller.Observe(result.draw.node,projection,scene.FindObject(item.packet.objectId)->worldMatrix);
        }
        return result;
    }
}
