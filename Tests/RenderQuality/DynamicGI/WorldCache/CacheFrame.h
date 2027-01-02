#pragma once

#include "Render/Features/RenderFeatureGraphBuilder.h"
#include "RHI/RHIDevice.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>

namespace RVX::WorldCache
{
    constexpr uint32 HeaderBytes = 256;
    constexpr uint32 TableBytes = 262144 * 20;
    constexpr uint32 MaxLag = 8;
    constexpr uint32 HostTag = 0x35585256;
    constexpr uint32 ShaderTag = 0x35494853;
    using Header = std::array<uint32, HeaderBytes / sizeof(uint32)>;

    struct Key
    {
        uint32 frame = 0;
        uint32 epoch = 0;
        uint32 seed = 0;
        uint64 tick = 0;
        bool proof = false;
    };

    struct State
    {
        const void* history = nullptr;
        const IRHIDevice* device = nullptr;
        Key prepared{};
        Key presented{};
        Key completed{};
        RHIBufferRef table;
        RHIBufferRef clear;
    };

    // Single-view lab. "Presented" advances on the real two-resolve commit.
    // "Completed" advances independently, only on validated readback. A
    // failed/restarted frame therefore cannot authorize a stale table.
    inline State state;
    inline std::mutex lock;

    inline uint32 Mode()
    {
        static const uint32 mode = []() -> uint32
        {
            char text[16]{};
            size_t length = 0;
            if (getenv_s(&length, text, sizeof(text), "RENDERVERSE_G5_MODE") == 0)
            {
                const std::string_view value(text);
                if (value == "source") return 0;
                if (value == "fill") return 1;
                if (value == "reuse") return 2;
            }
            std::abort();
        }();
        return mode;
    }

    inline bool Plan(const void* owner, uint64 sequence, uint64 tick, uint32 seed, bool eligible)
    {
        const std::lock_guard guard(lock);
        if ((state.history && owner != state.history) || !owner || sequence == 0 ||
            sequence > (std::numeric_limits<uint32>::max)() || state.prepared.frame >= sequence)
            return false;
        const auto& last = state.presented;
        const bool proof = eligible && last.frame && last.frame + 1u == sequence &&
            tick && last.tick == tick - 1u && last.seed == seed;
        state.history = owner;
        const auto epoch = proof ? last.epoch : state.prepared.epoch + 1u;
        if (!proof)
        {
            state.completed = {};
            state.table = {};
        }
        state.prepared = {static_cast<uint32>(sequence), epoch, seed, tick, proof};
        return epoch != 0;
    }

    inline void Presented(const void* owner, uint64 sequence, bool environment)
    {
        const std::lock_guard guard(lock);
        if (state.history != owner || state.prepared.frame != sequence ||
            (state.prepared.proof && !environment))
            std::abort();
        state.presented = state.prepared;
    }

    inline void Shutdown(IRHIDevice* device)
    {
        const std::lock_guard guard(lock);
        if (state.device == device)
            state = {};
    }

    struct Frame
    {
        Key key{};
        uint32 prior = 0;
        RHIBufferRef previous;
        RHIBufferRef clear;
        RGBufferHandle previousHandle{};
        RGBufferHandle clearHandle{};

        [[nodiscard]] uint32 Bytes() const
        {
            return HeaderBytes + (Mode() ? 2u * TableBytes : 0u);
        }

        [[nodiscard]] bool Begin(IRHIDevice& device, uint64 sequence, Header& header)
        {
            const std::lock_guard guard(lock);
            if ((state.device && state.device != &device) || !state.history || sequence != state.prepared.frame)
                return false;
            state.device = &device;
            key = state.prepared;
            if (Mode())
            {
                if (!state.clear)
                {
                    RHIBufferDesc desc;
                    desc.size = TableBytes;
                    desc.memoryType = RHIMemoryType::Upload;
                    desc.usage = RHIBufferUsage::CopySrc;
                    desc.debugName = "WorldGridZeros";
                    auto zero = device.CreateBuffer(desc);
                    if (!zero)
                        return false;
                    auto access = zero->MapWriteRange(0, desc.size);
                    if (!access.IsValid())
                        return false;
                    std::memset(access.GetData(), 0, TableBytes);
                    if (!zero->CommitMappedWriteRange(std::move(access)).IsPublished())
                        return false;
                    state.clear = zero;
                }
                clear = state.clear;
            }
            const auto& ready = state.completed;
            if (Mode() == 2 && key.proof && state.table && ready.epoch == key.epoch &&
                ready.seed == key.seed && ready.frame < key.frame && key.frame - ready.frame <= MaxLag &&
                ready.tick < key.tick && key.tick - ready.tick == key.frame - ready.frame)
            {
                previous = state.table;
                prior = ready.frame;
            }
            header[18] = HostTag;
            header[19] = Mode();
            header[20] = prior != 0;
            header[21] = key.epoch;
            header[22] = key.frame;
            header[23] = prior;
            return true;
        }

        [[nodiscard]] bool Import(RenderFeatureGraphBuilder& graph, RGBufferHandle current)
        {
            if (!current.IsValid())
                return false;
            // The last use is a copy. Every subsequent, completed-only
            // reference has the same state and performs no writes.
            graph.SetExportState(current, RHIResourceState::CopySource);
            if (clear)
                clearHandle = graph.ImportBuffer(clear, RHIResourceState::CopySource);
            if (previous)
                previousHandle = graph.ImportBuffer(previous, RHIResourceState::CopySource);
            return (!clear || clearHandle.IsValid()) && (!previous || previousHandle.IsValid());
        }

        void Declare(RenderGraphBuilder& builder) const
        {
            if (clear)
                builder.Read(clearHandle, RHIResourceState::CopySource);
            if (previous)
                builder.Read(previousHandle, RHIResourceState::CopySource);
        }

        void Initialize(RenderGraphPassContext& context, RHIBuffer* destination) const
        {
            if (!clear)
                return;
            auto& commands = context.Commands();
            commands.CopyBuffer(clear.Get(), destination, 0, HeaderBytes, TableBytes);
            commands.CopyBuffer(previous ? previous.Get() : clear.Get(), destination,
                                previous ? HeaderBytes : 0, HeaderBytes + TableBytes, TableBytes);
        }

        [[nodiscard]] bool Complete(const void* data, RHIBufferRef table) const
        {
            Header h{};
            std::memcpy(h.data(), data, HeaderBytes);
            const uint32 mode = Mode();
            const uint32 eligible = h[24], probes = h[25], hits = h[26];
            const uint64 accounted = uint64(hits) + h[27] + h[28] + h[29] + h[30] + h[31];
            if (h[1] || h[4] || h[17] || !table || table->GetSize() != Bytes() ||
                h[18] != HostTag || h[19] != mode || h[20] != (prior != 0) ||
                h[21] != key.epoch || h[22] != key.frame || h[23] != prior ||
                h[32] != ShaderTag || h[33] != mode || h[34] != (prior != 0) || h[35] != key.frame ||
                h[30] || hits > probes || probes > eligible || eligible != accounted ||
                (!prior && probes) || (prior && (!key.proof || mode != 2)) || (!mode && eligible))
                return false;

            const std::lock_guard guard(lock);
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            static std::FILE* const log = std::fopen("cache.csv", "wx");
            if (!log || std::fprintf(log, "%u,%llu,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%lld\n",
                key.frame, static_cast<unsigned long long>(key.tick), key.seed, mode, key.epoch,
                prior, unsigned(key.proof), eligible, probes, hits, h[27], h[28], h[29], h[30], h[31],
                h[0], h[2], h[16], h[17], static_cast<long long>(ns)) < 0)
                return false;
            if (mode == 2 && key.epoch == state.prepared.epoch && key.frame > state.completed.frame)
            {
                state.completed = key;
                state.table = std::move(table);
            }
            return true;
        }
    };
}
