#pragma once

#include "Core/Hash/SHA256.h"
#include "RHI/RHIBuffer.h"
#include "Render/Graph/RenderGraph.h"
#include "Render/RayTracing/RayTracingSceneManager.h"
#include "Resources/RenderSubmissionTracker.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <locale>
#include <memory>
#include <sstream>
#include <utility>
#include <vector>

namespace RVX::GorgePack
{
    inline bool Enabled()
    {
        char value[8]{};
        size_t count = 0;
        return getenv_s(&count,value,sizeof(value),"RVX_GORGE_PACK") == 0 && count != 0 &&
               std::strcmp(value,"1")==0;
    }

    struct CheckRange
    {
        uint64 offset = 0;
        uint64 size = 0;
        bool hole = false;
    };

    struct Readback final : IRenderGraphExecutionTerminalObserver
    {
        std::array<RHIBufferRef,4> output;
        std::array<std::vector<CheckRange>,4> ranges;
        RHIBufferRef metadata;
        std::vector<RayTracingInstanceAlphaMetadata> expected;
        std::vector<std::array<uint64,3>> originals;
        std::atomic<uint64> submitted{0};
        std::atomic<bool> failed{false};
        std::atomic<bool> assembled{false};
        std::atomic<bool> traced{false};
        std::atomic<bool> copied{false};

        void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
        {
            if (token.count != 1 || token.points[0].domain != GPUQueueDomain::Graphics ||
                !token.points[0].value || submitted.exchange(token.points[0].value))
                failed = true;
        }
        void OnRenderGraphAborted() noexcept override { failed = true; }
        void OnRenderGraphDeviceLost() noexcept override { failed = true; }
        void OnRenderGraphRetired() noexcept override {}

        bool WriteTable(size_t index, std::ostringstream& row) const
        {
            if (!output[index] || ranges[index].empty())
                return false;
            auto& buffer = *output[index].Get();
            const auto* bytes = static_cast<const uint8*>(buffer.Map());
            if (!bytes)
                return false;
            struct ScopedMap { RHIBuffer& value; ~ScopedMap() { value.Unmap(); } } mapping{buffer};
            uint64 offset = 0;
            row << '[';
            for (const auto& part : ranges[index])
            {
                if (!part.size || part.offset != offset || part.size > buffer.GetSize()-offset)
                    return false;
                if (part.hole && std::any_of(bytes+offset,bytes+offset+part.size,[](uint8 v) { return v != 0; }))
                    return false;
                Hash::SHA256Hasher hash;
                hash.Update(bytes+offset,static_cast<size_t>(part.size));
                if (offset)
                    row << ',';
                row << '[' << offset << ',' << part.size << ',' << part.hole << ",\"" << hash.FinalizeHex() << "\"]";
                offset += part.size;
            }
            row << ']';
            return offset == buffer.GetSize();
        }
    };

    struct Capture;
    inline thread_local Capture* current = nullptr;

    struct Capture final
    {
        uint64 frame = 0;
        uint64 request = 0;
        std::shared_ptr<Readback> readback;
        bool installed = false;

        Capture(uint64 frameSequence, uint64 id) : frame(frameSequence), request(id)
        {
            if (id && Enabled() && !current)
            {
                current = this;
                installed = true;
            }
        }
        Capture(const Capture&) = delete;
        Capture& operator=(const Capture&) = delete;
        ~Capture() { if (installed) current = nullptr; }

        bool Publish(GPUCompletionPoint point) const
        {
            if (!installed || current!=this || !readback || !readback->assembled || !readback->traced ||
                !readback->copied || readback->failed || !point.value || point.domain!=GPUQueueDomain::Graphics ||
                point.value!=readback->submitted || readback->expected.size()!=887 ||
                readback->originals.size()!=887 || !readback->metadata)
                return false;
            std::ostringstream out;
            out.imbue(std::locale::classic());
            out << "RVX_GORGE_PACK {\"sequence\":" << frame << ",\"request\":" << request
                << ",\"completion\":" << point.value << ",\"tables\":[";
            for (size_t t=0; t<4; ++t)
            {
                if (t) out << ',';
                if (!readback->WriteTable(t,out)) return false;
            }
            std::vector<RayTracingInstanceAlphaMetadata> actual(readback->expected.size());
            const size_t size = sizeof(actual[0])*actual.size();
            if (readback->metadata->GetSize()!=size) return false;
            const auto* raw = readback->metadata->Map();
            if (!raw) return false;
            std::memcpy(actual.data(),raw,size);
            readback->metadata->Unmap();
            if (std::memcmp(actual.data(),readback->expected.data(),size)!=0) return false;
            Hash::SHA256Hasher hash;
            hash.Update(reinterpret_cast<const uint8*>(actual.data()),size);
            out << "],\"metadata\":\"" << hash.FinalizeHex() << "\",\"originals\":[";
            for (size_t i=0; i<actual.size(); ++i)
            {
                const auto& a = readback->originals[i];
                if (i) out << ',';
                out << '[' << a[0] << ',' << a[1] << ',' << a[2] << ']';
            }
            out << "],\"addresses\":[";
            for (size_t i=0; i<actual.size(); ++i)
            {
                const auto& a = actual[i];
                if (i) out << ',';
                out << '[' << a.indexElementOffset << ',' << a.baseVertex << ',' << a.flags << ','
                    << a.tangentBufferTableIndex << ']';
            }
            out << "]}\n";
            const auto line = out.str();
            return std::fwrite(line.data(),1,line.size(),stdout)==line.size() && std::fflush(stdout)==0;
        }
    };
}
