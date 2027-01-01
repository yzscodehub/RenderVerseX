#pragma once

#include "LiveReplay.h"

#include <iomanip>

namespace RVX::GorgeLab::Live
{
    inline void Array(std::ostream& out, const std::vector<uint32>& ids)
    {
        out << '[';
        for (size_t i = 0; i < ids.size(); ++i)
            out << (i ? "," : "") << ids[i];
        out << ']';
    }

    inline void Matrix(std::ostream& out, const Mat4& m)
    {
        out << '[' << std::setprecision(std::numeric_limits<float>::max_digits10);
        for (int row = 0; row < 4; ++row)
            for (int column = 0; column < 4; ++column)
                out << (row || column ? "," : "") << m[column][row];
        out << ']';
    }

    inline void WriteEvent(std::ostream& out, const Event& event)
    {
        const auto& req = event.request;
        const auto& data = event.traffic;
        out << "{\"generation\":" << req.generation << ",\"issueFrame\":" << req.sequence
            << ",\"tick\":" << req.tick << ",\"epoch\":" << req.epoch << ",\"visible\":[";
        for (size_t i = 0; i < req.visible.size(); ++i)
            out << (i ? "," : "") << req.visible[i].node;
        out << "],\"projection\":";
        Matrix(out,req.projection);
        out << ",\"worlds\":[";
        for (size_t i = 0; i < req.visible.size(); ++i)
        {
            if (i)
                out << ',';
            Matrix(out,req.visible[i].world);
        }
        out << "],\"settledFrame\":" << event.settled << ",\"status\":\"" << event.status << "\",\"demand\":";
        Array(out,data.demand);
        out << ",\"reads\":";
        Array(out,data.reads);
        out << ",\"hits\":";
        Array(out,data.hits);
        out << ",\"failed\":";
        Array(out,data.failed);
        out << ",\"readBytes\":" << data.readBytes << ",\"cacheBytes\":" << data.cacheBytes
            << ",\"bytes\":" << event.bytes << ",\"buffer\":" << event.buffer
            << ",\"bufferSha256\":\"" << event.digest << "\",\"ranges\":[";
        for (size_t i = 0; i < event.ranges.size(); ++i)
        {
            const auto& range = event.ranges[i];
            out << (i ? "," : "") << "{\"node\":" << range.node << ",\"firstIndex\":" << range.first
                << ",\"indexCount\":" << range.count << ",\"omissions\":\"" << range.omissions << "\"}";
        }
        out << "]}";
    }

    inline void Flush(bool healthy)
    {
        if (!adopted.load())
            return;
        controller.Stop();
        Require(!Walk::active.load() && !Walk::history.empty() && healthy && !IndexDetail::error.load() &&
                IndexDetail::published.load(std::memory_order_acquire), "Unverified live shutdown");
        const auto& mesh = IndexDetail::evidence;
        const auto path = IndexDetail::AbsoluteEnvironmentPath(L"RVX_LIVE_REPORT");
        auto draws = Walk::NewFile(path);
        auto frames = Walk::NewFile(path.parent_path() / "frames.csv");
        auto info = Walk::NewFile(path.parent_path() / "live.json");
        auto views = Walk::NewFile(path.parent_path() / "cameras.bin");
        static_assert(sizeof(float)==4 && std::endian::native==std::endian::little);
        for (const auto& camera : cameras)
        {
            views.write(reinterpret_cast<const char*>(&camera.sequence),sizeof(camera.sequence));
            views.write(reinterpret_cast<const char*>(&camera.tick),sizeof(camera.tick));
            views.write(reinterpret_cast<const char*>(camera.values.data()),sizeof(float)*camera.values.size());
        }
        views.close();
        frames << "frame,tick,completion,qualified,requested,resident,buffer,draws,selected\n";
        draws << "frame,completion,node,mesh,materialSlot,meshSlot,meshGeneration,inputCount,submittedCount,"
                 "firstIndex,originalBuffer,boundBuffer,decision,qualified,tick,page\n";
        size_t total = 0;
        for (const auto& frame : Walk::history)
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
        info << "{\"schema\":\"RVX.Gorge.Live.v1\",\"valid\":" << (pool.invalid ? "false" : "true")
             << ",\"mode\":\"" << (source ? "stream" : "source") << "\",\"meshSha256\":\"" << SourceSha
             << "\",\"directorySha256\":\"" << DirectorySha << "\",\"meshSlot\":" << mesh.mesh.slot
             << ",\"meshGeneration\":" << mesh.mesh.generation << ",\"sourceRevision\":" << mesh.sourceRevision
             << ",\"contentRevision\":" << mesh.revision << ",\"uploadCompletion\":" << mesh.completion.value
             << ",\"originalBuffer\":" << mesh.original->GetResourceInstanceId().value
             << ",\"frames\":" << Walk::history.size() << ",\"draws\":" << total << ",\"uploads\":" << pool.uploads
             << ",\"uploadedBytes\":" << pool.uploadedBytes << ",\"peakAllocatedBytes\":" << pool.allocated
             << ",\"peakCacheBytes\":" << controller.peakCache
             << ",\"pageBudget\":" << (source ? source->pageBudget : 0u) << ",\"requests\":[";
        for (size_t i = 0; i < controller.events.size(); ++i)
        {
            if (i)
                info << ',';
            WriteEvent(info,controller.events[i]);
        }
        info << "]}\n";
        info.close();
    }
}
