#pragma once

#include "NativePlan.h"
#include "Render/RayTracing/DiffuseGI.h"
#include "Resources/RenderSubmissionTracker.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace RVX::GorgePack
{
    // stdout and stderr may be directed to the same log by the sample
    // launcher. Keep exact token records on an exclusive, buffered stream.
    class Journal final
    {
    public:
        Journal()
        {
            wchar_t value[4096]{};
            size_t length=0;
            if (_wgetenv_s(&length,value,4096,L"RVX_LIVE_REPORT")!=0 || !length)
                return;
            const std::filesystem::path path(value);
            if (!path.is_absolute() || path.filename()!=L"draws.csv")
                return;
            const auto output=path.parent_path()/L"packing.txt";
            if (_wfopen_s(&m_file,output.c_str(),L"wbx")!=0) m_file=nullptr;
        }

        Journal(const Journal&)=delete;
        Journal& operator=(const Journal&)=delete;
        ~Journal()
        {
            bool closed=false;
            if (m_file)
            {
                const bool written=std::fprintf(m_file,"RVX_PACK_END %llu\n",m_count)>0;
                closed=std::fclose(m_file)==0 && written;
            }
            if (!closed || m_failed)
                std::fputs("[RENDER] [error] Packed geometry journal unavailable\n",stderr);
        }

        void Append(uint64 sequence,uint64 tick,uint64 completion,uint64 origin,uint64 published,
                    uint64 bytes,bool reused)
        {
            using Number=unsigned long long;
            std::lock_guard lock(m_mutex);
            if (m_file && std::fprintf(m_file,"RVX_PACK_USE %llu %llu %llu %llu %llu %llu %d\n",
                Number(sequence),Number(tick),Number(completion),Number(origin),
                Number(published),Number(bytes),reused ? 1 : 0)>0)
                ++m_count;
            else
                m_failed=true;
        }

    private:
        std::mutex m_mutex;
        std::FILE* m_file=nullptr;
        unsigned long long m_count=0;
        bool m_failed=false;
    };

    // Private experiment. One completed snapshot per owner; no mutable
    // descriptor sets or graph handles survive between graphics submissions.
    struct Snapshot final
    {
        IRHIDevice* device = nullptr;
        RayTracingTLASStructuralSignature topology;
        std::array<std::vector<Piece>,4> parts;
        std::array<RHIBufferRef,4> targets;
        std::vector<RHIBufferRef> sources;
        uint64 bytes = 0;
        uint64 sequence = 0;
        uint64 completion = 0;

        [[nodiscard]] bool Matches(IRHIDevice* candidate, const Plan& plan,
                                   const RayTracingTLASStructuralSignature& current) const
        {
            if (device!=candidate || !completion || !sequence || !(topology==current))
                return false;
            for (size_t t=0; t<4; ++t)
            {
                if (!targets[t] || plan.bytes[t]!=targets[t]->GetSize() ||
                    parts[t].size()!=plan.parts[t].size())
                    return false;
                for (size_t i=0; i<parts[t].size(); ++i)
                {
                    const auto& saved=parts[t][i];
                    const auto& now=plan.parts[t][i];
                    if (saved.source!=now.source || saved.offset!=now.offset || saved.size!=now.size)
                        return false;
                }
            }
            return true;
        }
    };

    // A reader retains a shared immutable snapshot even across replacement.
    // This host does not alter the public DiffuseGI class layout.
    class CompletedPacks final
    {
        inline static std::mutex s_mutex;
        inline static std::unordered_map<const DiffuseGI*,std::shared_ptr<const Snapshot>> s_entries;
    public:
        static int Mode()
        {
            char text[8]{};
            size_t length=0;
            if (getenv_s(&length,text,sizeof(text),"RVX_GORGE_REUSE")!=0) return -1;
            if (!length) return 0;
            if (std::strcmp(text,"cold")==0) return 1;
            if (std::strcmp(text,"retain")==0) return 2;
            return -1;
        }

        static void Clear(const DiffuseGI* owner)
        {
            std::shared_ptr<const Snapshot> release;
            {
                std::lock_guard lock(s_mutex);
                const auto it=s_entries.find(owner);
                if (it!=s_entries.end())
                {
                    release=std::move(it->second);
                    s_entries.erase(it);
                }
            }
        }

        static std::shared_ptr<const Snapshot> Lookup(const DiffuseGI* owner, IRHIDevice* device,
                                                     const Plan& plan, const RayTracingSceneManager& scene)
        {
            std::shared_ptr<const Snapshot> saved;
            {
                std::lock_guard lock(s_mutex);
                const auto it=s_entries.find(owner);
                if (it!=s_entries.end()) saved=it->second;
            }
            if (saved && saved->Matches(device,plan,scene.GetPreparedTLASStructuralSignature()))
                return saved;
            return {};
        }

        static void Publish(const DiffuseGI* owner, const std::shared_ptr<Snapshot>& pack)
        {
            std::shared_ptr<const Snapshot> release;
            {
                std::lock_guard lock(s_mutex);
                auto& entry=s_entries[owner];
                if (!entry || entry->sequence<pack->sequence)
                {
                    release=std::move(entry);
                    entry=pack;
                }
            }
        }
    };

    struct Observation final
    {
        std::shared_ptr<const Snapshot> hit;
        std::shared_ptr<Snapshot> pending;
        uint64 tick=0;
        int mode=0;

        void Observe(const DiffuseGI* owner, IRHIDevice* device, const Plan& plan,
                     const RayTracingSceneManager& scene, uint64 logicalTick)
        {
            tick=logicalTick;
            mode=CompletedPacks::Mode();
            if (mode==2) hit=CompletedPacks::Lookup(owner,device,plan,scene);
            if (mode>0 && !hit)
            {
                pending=std::make_shared<Snapshot>();
                pending->device=device;
                pending->parts=plan.parts;
                pending->topology=scene.GetPreparedTLASStructuralSignature();
                pending->sources.reserve(4*267);
                for (const auto& table : plan.parts)
                    for (const auto& piece : table)
                    {
                        if (piece.source) pending->sources.emplace_back(piece.source);
                        pending->bytes+=piece.size;
                    }
            }
        }

        // Called only by DiffuseGI::Poll, after completion, presentation,
        // counter validation and a valid transport result.
        void Finish(const DiffuseGI* owner, uint64 frame, const GPUCompletionToken& token, bool valid)
        {
            if (mode<=0) return;
            if (!valid || token.count!=1 || token.points[0].domain!=GPUQueueDomain::Graphics ||
                !token.points[0].value || !frame || (!hit && !pending))
            {
                CompletedPacks::Clear(owner);
                std::fprintf(stderr,"[RENDER] [error] RVX_PACK_REJECT %llu\n",static_cast<unsigned long long>(frame));
                return;
            }
            const uint64 point=token.points[0].value;
            if (pending)
            {
                pending->completion=point;
                pending->sequence=frame;
                if (mode==2) CompletedPacks::Publish(owner,pending);
            }
            const auto& snapshot=hit ? *hit : *pending;
            static Journal output;
            output.Append(frame,tick,point,snapshot.sequence,snapshot.completion,snapshot.bytes,bool(hit));
        }
    };
}
