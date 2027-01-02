#pragma once

#include "RHI/RHIBuffer.h"
#include "RHI/RHIDevice.h"
#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "Render/Graph/RenderGraph.h"
#include "Resources/RenderSubmissionTracker.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <locale>
#include <memory>
#include <sstream>
#include <string>

namespace RVX::RoomRetrace
{
    inline constexpr uint64 CounterBytes = 256;
    inline constexpr uint64 MaskBytes = 2560ull * 1440ull / 2;
    using Counters = std::array<uint32,64>;
    static_assert(sizeof(Counters) == CounterBytes);

    inline int Mode()
    {
        static const int value = [] {
            char text[16]{};
            size_t length = 0;
            if (getenv_s(&length,text,sizeof(text),"RVX_ROOM_RETRACE") != 0)
                return -1;
            if (!length) return 0;
            if (std::strcmp(text,"copy") == 0) return 2;
            if (std::strcmp(text,"trace") == 0) return 3;
            return -1;
        }();
        return value;
    }

    // The graph owns this state independently of the host's presentation
    // scope. Never map on an aborted, lost or foreign submission.
    struct Evidence final : IRenderGraphExecutionTerminalObserver
    {
        RHIBufferRef readback;
        std::atomic<bool> dispatched{false};
        std::atomic<bool> copied{false};
        std::atomic<bool> failed{false};
        std::atomic<uint64> submitted{0};

        void OnRenderGraphSubmitted(const GPUCompletionToken& token) noexcept override
        {
            if (token.count != 1 || token.points[0].domain != GPUQueueDomain::Graphics ||
                !token.points[0].value || submitted.exchange(token.points[0].value))
                failed = true;
        }
        void OnRenderGraphAborted() noexcept override { failed = true; }
        void OnRenderGraphDeviceLost() noexcept override { failed = true; }
        void OnRenderGraphRetired() noexcept override {}
    };

    struct Frame;
    inline thread_local Frame* current = nullptr;

    // Both registrations are synchronous on the recording owner. The
    // deferred commands capture only retained resources, never this pointer.
    struct Frame final
    {
        using Schedule = std::function<bool(RenderFeatureGraphBuilder&,RGTextureHandle,
                                            RGTextureHandle,RGTextureHandle&)>;
        uint64 sequence;
        uint64 surface;
        uint64 request;
        Schedule schedule;
        std::shared_ptr<Evidence> evidence;
        bool installed = false;

        Frame(uint64 frame, uint64 generation, uint64 capture)
            : sequence(frame), surface(generation), request(capture)
        {
            if (Mode() > 0 && !current)
            {
                current = this;
                installed = true;
            }
        }
        Frame(const Frame&) = delete;
        Frame& operator=(const Frame&) = delete;
        ~Frame()
        {
            if (installed)
                current = nullptr;
        }

        bool Report(GPUCompletionPoint completion) const
        {
            if (!installed || !request || current != this || !sequence || !evidence ||
                !evidence->dispatched.load() || !evidence->copied.load() || evidence->failed.load() ||
                completion.domain != GPUQueueDomain::Graphics || !completion.value ||
                evidence->submitted.load() != completion.value || !evidence->readback ||
                evidence->readback->GetSize() != CounterBytes + MaskBytes)
                return false;
            auto& buffer = *evidence->readback.Get();
            const auto* bytes = buffer.Map();
            if (!bytes)
                return false;
            Counters words{};
            std::memcpy(words.data(),bytes,sizeof(words));
            // Bind the raw per-pixel observations to exactly this submission.
            // The launcher runs each capture in a fresh private directory.
            const std::array<uint64,3> header{sequence,request,completion.value};
            std::FILE* output = nullptr;
            bool valid = false;
            if (fopen_s(&output,"retrace.bin","wbx") == 0 && output)
            {
                valid = std::fwrite(header.data(),sizeof(uint64),header.size(),output)==header.size() &&
                        std::fwrite(bytes,1,CounterBytes+MaskBytes,output)==CounterBytes+MaskBytes;
                valid = std::fclose(output)==0 && valid;
            }
            buffer.Unmap();
            if (!valid)
                return false;
            std::ostringstream line;
            line.imbue(std::locale::classic());
            line << "RVX_RETRACE " << sequence << ' ' << request << ' ' << completion.value;
            for (const auto word : words)
                line << ' ' << word;
            line << '\n';
            const auto text = line.str();
            return std::fwrite(text.data(),1,text.size(),stdout) == text.size() && std::fflush(stdout) == 0;
        }
    };
}
