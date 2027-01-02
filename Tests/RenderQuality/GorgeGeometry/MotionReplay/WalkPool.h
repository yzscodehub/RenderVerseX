#pragma once

#include "WalkSource.h"

#include "RHI/RHIDevice.h"
#include "Resources/RenderSubmissionTracker.h"

#include <chrono>
#include <future>
#include <optional>

namespace RVX::GorgeLab::Walk
{
    struct Slot
    {
        RHIBufferRef buffer;
        GPUCompletionPoint last{};
        bool reserved = false;
    };

    struct Publication
    {
        int page = -1;
        uint64 buffer = 0;
        size_t bytes = 0;
        std::string digest;
    };

    // One request, one current proof set, at most one decoded successor, and
    // three mapped IBs. All device interactions are on the graph owner.
    struct Pool
    {
        Route route;
        std::array<Slot, 3> slots;
        std::vector<Publication> publications;
        std::array<bool, Pages> rejected{};
        size_t reads = 0;
        size_t uploads = 0;
        uint64 readBytes = 0;
        uint64 uploadedBytes = 0;
        uint64 allocated = 0;
        uint64 epoch = 0;
        uint64 requestEpoch = 0;
        uint64 lastTick = Ticks;
        int pending = -1;
        bool initialized = false;
        bool invalid = false;
        std::future<Payload> job;
        std::optional<Payload> ready;
        Payload current;
        Slot* bound = nullptr;

        void Begin()
        {
            if (initialized)
                return;
            initialized = true;
            try
            {
                route = ReadIndex();
            }
            catch (const std::exception&)
            {
                // Keep rendering the original draws. The run cannot qualify.
                invalid = true;
            }
        }

        void Poll()
        {
            if (pending < 0 || job.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                return;
            const int page = std::exchange(pending, -1);
            try
            {
                auto result = job.get();
                if (epoch == requestEpoch && result.page == page)
                    ready = std::move(result);
            }
            catch (const std::exception&)
            {
                // A failed read can never authorize a draw. Quarantine the
                // addressed page for the rest of this run, including rewinds.
                rejected[page] = true;
            }
        }

        void Request(int page)
        {
            if (pending >= 0 || ready || page < 0 || page >= Pages || rejected[page])
                return;
            try
            {
                const Entry entry = route.entries[page];
                job = std::async(std::launch::async, ReadPage, route.path, entry, page);
                pending = page;
                requestEpoch = epoch;
                ++reads;
                readBytes += entry.bytes;
            }
            catch (const std::exception&)
            {
                invalid = true;
            }
        }

        Slot* Upload(IRHIDevice& device, RenderSubmissionTracker& tracker, std::span<const uint8> indices)
        {
            for (auto& slot : slots)
            {
                if (slot.reserved || (slot.last.value &&
                    tracker.Query(slot.last) != GPUCompletionStatus::Completed))
                    continue;
                if (!slot.buffer)
                {
                    RHIBufferDesc desc;
                    desc.size = Capacity;
                    desc.stride = sizeof(uint32);
                    desc.usage = RHIBufferUsage::Index;
                    desc.memoryType = RHIMemoryType::Upload;
                    desc.debugName = "GorgeWalkIndex";
                    slot.buffer = device.CreateBuffer(desc);
                    if (!slot.buffer || slot.buffer->GetSize() != Capacity ||
                        slot.buffer->GetMemoryType() != desc.memoryType || slot.buffer->GetUsage() != desc.usage ||
                        slot.buffer->GetStride() != desc.stride || !slot.buffer->GetResourceInstanceId().value)
                    {
                        invalid = true;
                        return nullptr;
                    }
                    allocated += Capacity;
                }
                auto access = slot.buffer->MapWriteRange(0, indices.size());
                if (!access.IsValid())
                {
                    invalid = true;
                    return nullptr;
                }
                std::memcpy(access.GetData(), indices.data(), indices.size());
                if (!slot.buffer->CommitMappedWriteRange(std::move(access)).IsPublished())
                {
                    invalid = true;
                    return nullptr;
                }
                ++uploads;
                uploadedBytes += indices.size();
                return &slot;
            }
            // All slots still in flight. Keep the decoded page until the
            // next poll, but never block or use a previous segment's bytes.
            return nullptr;
        }

        void Advance(IRHIDevice& device, RenderSubmissionTracker& tracker, uint64 tick, int target)
        {
            if (!route.stream || invalid)
                return;
            if (tick < lastTick || tick > lastTick + 1)
            {
                ++epoch;
                ready.reset();
                current = {};
                bound = nullptr;
            }
            lastTick = tick;
            if (current.page != target)
            {
                current = {};
                bound = nullptr;
            }
            Poll();
            if (ready && ready->page != target && ready->page != target + 1)
                ready.reset();
            if (ready && ready->page == target)
            {
                if (!ready->buffer.empty())
                {
                    bound = Upload(device, tracker, ready->buffer);
                    if (!bound)
                        return;
                }
                publications.push_back({target, bound ? bound->buffer->GetResourceInstanceId().value : 0u,
                                        ready->buffer.size(), ready->digest});
                std::vector<uint8>().swap(ready->buffer);
                current = std::move(*ready);
                ready.reset();
            }
            Request(current.page == target || rejected[target] ? target + 1 : target);
        }

        void Stop()
        {
            if (job.valid())
            {
                job.wait();
                Poll();
            }
            ready.reset();
            current = {};
            bound = nullptr;
            slots = {};
        }
    };

    inline Pool pool;
}
