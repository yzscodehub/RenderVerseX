#pragma once

#include "StreamTypes.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace RVX::Test::Grid
{
    enum class CutPolicy : uint8
    {
        Clear,
        RetainPublished
    };

    // The frame owner calls Complete in submission order, only after that
    // frame's exact GPU completion. A paired table stays locked through both.
    // The worker only reads and validates page payloads.
    class StreamCache final
    {
    public:
        StreamCache(const Archive& archive, PoolLayout pool, uint32 uploadsPerTick, bool prioritize,
                    CutPolicy cutPolicy = CutPolicy::Clear)
            : m_archive(archive), m_pool(pool), m_prioritize(prioritize), m_uploadLimit(uploadsPerTick),
              m_cutPolicy(cutPolicy)
        {
            if (archive.GroupCount() == 0 || pool.slots == 0 || pool.slots > RVX_MAX_SLOTS ||
                (pool.tiered && pool.slots != RVX_MAX_SLOTS) ||
                uploadsPerTick == 0 || uploadsPerTick > RVX_MAX_UPLOADS)
                throw std::runtime_error("Invalid streaming cache configuration");

            m_groups.resize(archive.GroupCount());
            m_slots.resize(pool.Capacity());
            m_worker = std::thread([this] { ReadRequests(); });
        }

        StreamCache(const StreamCache&) = delete;
        StreamCache& operator=(const StreamCache&) = delete;

        ~StreamCache()
        {
            {
                std::lock_guard lock(m_mutex);
                m_stopping = true;
                m_queue.clear();
            }
            m_ready.notify_one();
            m_worker.join();
        }

        // Optional, explicitly authored camera bookmark. It can request
        // spare residency but must not replace live demand.
        void Announce(uint32 tick, const std::array<float, 16>& camera, const std::vector<uint8>& levels)
        {
            std::lock_guard lock(m_mutex);
            if (m_prepared || tick <= m_tick || m_forecastTick || levels.size() != m_groups.size() ||
                !std::all_of(camera.begin(), camera.end(), [](float v) { return std::isfinite(v); }) ||
                std::any_of(levels.begin(), levels.end(), [](uint8 v) { return v > RVX_NO_LEVEL; }))
                throw std::runtime_error("Invalid streaming camera announcement");
            m_forecastTick = tick;
            m_forecastCamera = camera;
            for (size_t i = 0; i < levels.size(); ++i)
                m_groups[i].forecast = levels[i];
        }

        void Prepare(FrameInput& input)
        {
            std::lock_guard lock(m_mutex);
            CheckWorker();
            if (m_prepared || input.tick != m_tick + 1 || (m_tick == 0 && !input.cut) ||
                !std::all_of(input.clipRows.begin(), input.clipRows.end(),
                             [](float value) { return std::isfinite(value); }))
                throw std::runtime_error("Invalid streaming frame or unfinished GPU submission");

            m_tick = input.tick;
            input.groups.clear();
            input.uploads.clear();
            if (input.cut)
                StartEpoch(m_tick == m_forecastTick && input.clipRows == m_forecastCamera);
            else if (m_forecastTick && m_tick >= m_forecastTick)
            {
                for (auto& state : m_groups)
                    state.forecast = RVX_NO_LEVEL;
                m_forecastTick = 0;
            }

            if (m_tick == 1)
            {
                input.uploads.reserve(m_groups.size());
                for (uint32 group = 0; group < m_groups.size(); ++group)
                    input.uploads.push_back({group, RVX_ROOT_LEVEL, Root(group),
                                             m_archive.Load(group, RVX_ROOT_LEVEL)});
            }
            else
            {
                Publish(input.uploads);
            }

            input.groups.resize(m_groups.size());
            for (uint32 group = 0; group < m_groups.size(); ++group)
            {
                const auto& state = m_groups[group];
                auto& entry = input.groups[group];
                const Record& bounds = m_archive.Get(group, 0);
                entry.lower = bounds.lower;
                entry.upper = bounds.upper;
                entry.prior = state.wanted;
                for (uint32 level = 0; level < entry.errors.size(); ++level)
                {
                    const double error = m_archive.Get(group, level).error;
                    float rounded = static_cast<float>(error);
                    if (static_cast<double>(rounded) < error)
                        rounded = std::nextafter(rounded, std::numeric_limits<float>::infinity());
                    if (!std::isfinite(rounded))
                        throw std::runtime_error("Grid error exceeds GPU metadata range");
                    entry.errors[level] = rounded;
                    entry.ranges[level] = ResidentRange(group, level);
                }
            }
            m_prepared = true;
        }

        // Only the first member may publish. Both frames start with the same
        // completed demand, but compute their own selection from their camera.
        void AppendFollower(const FrameInput& first, FrameInput& next)
        {
            std::lock_guard lock(m_mutex);
            CheckWorker();
            if (!m_prepared || m_followerTick || m_forecastTick ||
                m_cutPolicy != CutPolicy::RetainPublished || !(m_tick & 1u) ||
                first.tick != m_tick || first.groups.size() != m_groups.size() ||
                next.tick != first.tick + 1 || next.cut || !next.uploads.empty() ||
                !std::all_of(next.clipRows.begin(), next.clipRows.end(), [](float v) { return std::isfinite(v); }))
                throw std::runtime_error("Invalid paired streaming camera or outstanding lease");
            next.groups = first.groups;
            m_followerTick = next.tick;
        }

        void Complete(const FrameInput& input, const FrameOutput& output)
        {
            std::lock_guard lock(m_mutex);
            CheckWorker();
            if (!m_prepared || input.tick != m_tick || output.completion <= m_completion ||
                input.groups.size() != m_groups.size() || output.feedback.size() != m_groups.size() ||
                output.depth.size() != (input.readDepth ? size_t(RVX_WIDTH) * RVX_HEIGHT : 0))
                throw std::runtime_error("Incomplete streaming GPU feedback");

            uint64 triangles = 0;
            for (uint32 group = 0; group < m_groups.size(); ++group)
            {
                const auto& feedback = output.feedback[group];
                if (feedback.wanted > RVX_NO_LEVEL)
                    throw std::runtime_error("Invalid wanted LOD in streaming feedback");
                uint32 expected = feedback.wanted;
                while (expected < RVX_NO_LEVEL && !ResidentRange(group, expected).indexCount)
                    ++expected;
                if (feedback.selected != expected)
                    throw std::runtime_error("GPU selected an invalid streaming range");
                if (expected < RVX_NO_LEVEL)
                    triangles += ResidentRange(group, expected).indexCount / 3;
            }
            if (triangles != output.triangles)
                throw std::runtime_error("GPU streaming feedback disagrees with recorded triangles");

            for (uint32 group = 0; group < m_groups.size(); ++group)
            {
                const auto& feedback = output.feedback[group];
                auto& state = m_groups[group];
                state.wanted = feedback.wanted;
                if (feedback.selected < RVX_ROOT_LEVEL)
                    m_slots[state.slots[feedback.selected]].lastUsed = m_tick;
            }
            m_completion = output.completion;
            if (m_followerTick)
            {
                m_tick = m_followerTick;
                m_followerTick = 0;
                return;
            }
            // Only the newest feedback in a batch can schedule the next upload.
            m_prepared = false;
            RequestPages(input, output);
        }

        [[nodiscard]] CacheStats Stats() const
        {
            std::lock_guard lock(m_mutex);
            CacheStats result = m_stats;
            result.queued = static_cast<uint32>(m_queue.size());
            result.inFlight = m_reading ? 1u : 0u;
            return result;
        }

    private:
        static constexpr uint32 RVX_ROOT_LEVEL = 3;
        static constexpr uint32 RVX_MAX_SLOTS = 2048;
        static constexpr uint32 RVX_MAX_UPLOADS = 128;
        static constexpr uint32 RVX_NO_SLOT = std::numeric_limits<uint32>::max();
        static constexpr uint32 RVX_NO_GROUP = std::numeric_limits<uint32>::max();

        struct GroupState
        {
            uint32 wanted = RVX_NO_LEVEL;
            uint32 forecast = RVX_NO_LEVEL;
            std::array<uint32, RVX_ROOT_LEVEL> slots{RVX_NO_SLOT, RVX_NO_SLOT, RVX_NO_SLOT};
            std::array<bool, RVX_ROOT_LEVEL> pending{};
            std::array<bool, RVX_ROOT_LEVEL> quarantined{};
        };

        struct Slot
        {
            uint32 group = RVX_NO_GROUP;
            uint32 level = RVX_NO_LEVEL;
            uint32 lastUsed = 0;
            uint32 assignmentTick = 0;
        };

        struct Request
        {
            uint32 group = 0;
            uint32 level = 0;
            uint32 epoch = 0;
        };

        struct Result
        {
            Request request{};
            Page page;
            bool rejected = false;
        };

        [[nodiscard]] static Range Root(uint32 group)
        {
            return {RVX_ROOT_INDICES, group * RVX_ROOT_INDICES, group * RVX_ROOT_VERTICES};
        }

        [[nodiscard]] Range ResidentRange(uint32 group, uint32 level) const
        {
            if (level == RVX_ROOT_LEVEL)
                return Root(group);
            const uint32 slot = m_groups[group].slots[level];
            if (slot == RVX_NO_SLOT)
                return {};
            return Detail(slot, m_archive.Get(group, level));
        }

        [[nodiscard]] Range Detail(uint32 slot, const Record& page) const
        {
            const auto pool = m_pool.Class(page.level);
            if (slot < pool.first || slot - pool.first >= pool.count ||
                page.vertices > pool.vertices || page.indices > pool.indices)
                throw std::runtime_error("Detail page exceeds its slot class");
            return {page.indices,
                    m_archive.GroupCount()*RVX_ROOT_INDICES + pool.indexStart + (slot-pool.first)*pool.indices,
                    m_archive.GroupCount()*RVX_ROOT_VERTICES + pool.vertexStart + (slot-pool.first)*pool.vertices};
        }

        [[nodiscard]] static uint32 BestDetail(const GroupState& state)
        {
            uint32 level = state.wanted;
            while (level < RVX_ROOT_LEVEL && state.quarantined[level])
                ++level;
            return level;
        }

        void CheckWorker() const
        {
            if (m_workerError)
                std::rethrow_exception(m_workerError);
        }

        void StartEpoch(bool keepForecast)
        {
            ++m_epoch;
            m_stats.stale += static_cast<uint32>(m_queue.size() + m_results.size());
            m_queue.clear();
            m_results.clear();
            for (auto& state : m_groups)
            {
                state.wanted = RVX_NO_LEVEL;
                for (uint32 level = 0; level < RVX_ROOT_LEVEL; ++level)
                {
                    auto& slot = state.slots[level];
                    // A camera epoch invalidates demand, not the contents of this
                    // immutable archive. Only keep mappings from completed frames.
                    // Retained slots remain subject to normal pressure eviction.
                    if (slot == RVX_NO_SLOT || m_cutPolicy == CutPolicy::RetainPublished ||
                        (keepForecast && state.forecast == level))
                        continue;
                    m_slots[slot] = {};
                    slot = RVX_NO_SLOT;
                    ++m_stats.evicted;
                    --m_stats.resident;
                }
                state.pending.fill(false);
                state.forecast = RVX_NO_LEVEL;
            }
            m_forecastTick = 0;
        }

        static bool Needed(const GroupState& state, uint32 level)
        {
            return level == BestDetail(state) || level == state.forecast;
        }

        [[nodiscard]] bool CanEvict(const Slot& slot, bool speculative) const
        {
            if (slot.group == RVX_NO_GROUP)
                return true;
            const auto& state = m_groups[slot.group];
            if (slot.level == BestDetail(state))
                return false;
            // A live miss may reclaim a forecast slot. Conversely, do not
            // sacrifice the current coarser fallback to a speculative upload.
            return !speculative || (slot.level != state.forecast && slot.level < state.wanted);
        }

        [[nodiscard]] uint32 FindSlot(uint32 targetGroup, uint32 level) const
        {
            uint32 best = RVX_NO_SLOT;
            uint32 bestRank = RVX_NO_LEVEL;
            uint32 oldest = 0;
            const auto pool = m_pool.Class(level);
            const bool speculative = BestDetail(m_groups[targetGroup]) != level;
            for (uint32 i = pool.first; i < pool.first + pool.count; ++i)
            {
                const auto& slot = m_slots[i];
                if (slot.assignmentTick == m_tick)
                    continue;
                if (slot.group == RVX_NO_GROUP)
                    return i;
                if (!CanEvict(slot, speculative))
                    continue;
                const auto& state = m_groups[slot.group];
                // Prefer invisible or too-fine detail. Preserve fallback
                // levels for other visible groups when a slot is available.
                const uint32 rank = state.wanted == RVX_NO_LEVEL || slot.level < state.wanted
                    ? 0u : (slot.group == targetGroup ? 1u : 2u);
                if (rank < bestRank || (rank == bestRank && slot.lastUsed < oldest))
                {
                    best = i;
                    bestRank = rank;
                    oldest = slot.lastUsed;
                }
            }
            return best;
        }

        void Publish(std::vector<Upload>& uploads)
        {
            uploads.reserve(std::min<size_t>(m_results.size(), m_uploadLimit));
            if (m_forecastTick)
                std::stable_partition(m_results.begin(), m_results.end(), [this](const Result& result) {
                    return BestDetail(m_groups[result.request.group]) == result.request.level;
                });
            while (!m_results.empty() && uploads.size() < m_uploadLimit)
            {
                Result result = std::move(m_results.front());
                m_results.pop_front();
                const Request request = result.request;
                if (request.epoch != m_epoch)
                {
                    ++m_stats.stale;
                    continue;
                }
                auto& state = m_groups[request.group];
                state.pending[request.level] = false;
                if (result.rejected)
                {
                    state.quarantined[request.level] = true;
                    ++m_stats.rejected;
                    continue;
                }
                if (!Needed(state, request.level) || state.slots[request.level] != RVX_NO_SLOT)
                {
                    ++m_stats.stale;
                    continue;
                }
                const uint32 index = FindSlot(request.group, request.level);
                if (index == RVX_NO_SLOT)
                {
                    ++m_stats.stale;
                    continue;
                }
                const Record& record = m_archive.Get(request.group, request.level);
                uploads.push_back({request.group, request.level, Detail(index, record),
                                   std::move(result.page), request.epoch});
                auto& slot = m_slots[index];
                if (slot.group == RVX_NO_GROUP)
                    ++m_stats.resident;
                else
                {
                    m_groups[slot.group].slots[slot.level] = RVX_NO_SLOT;
                    ++m_stats.evicted;
                }
                slot = {request.group, request.level, m_tick, m_tick};
                state.slots[request.level] = index;
                ++m_stats.published;
                m_stats.uploadedBytes += record.size;
                m_stats.peakResident = std::max(m_stats.peakResident, m_stats.resident);
            }
        }

        void RequestPages(const FrameInput& input, const FrameOutput& output)
        {
            // Cancel queued work if current feedback has already superseded
            // it. An in-flight read may finish, but must pass Publish checks.
            std::erase_if(m_queue, [this](const Request& request) {
                auto& state = m_groups[request.group];
                if (Needed(state, request.level))
                    return false;
                state.pending[request.level] = false;
                ++m_stats.stale;
                return true;
            });
            const size_t capacity = size_t(m_uploadLimit)*2;
            size_t outstanding = m_queue.size() + m_results.size() + (m_reading ? 1u : 0u);
            if (outstanding >= capacity)
                return;
            // A queue entry belonging to one slot class cannot occupy
            // another class. Reserve its eventual destination at admission.
            std::array<int32, 3> available{};
            std::array<int32, 3> spare{};
            const auto bucket = [this](uint32 level) { return m_pool.tiered ? level : 0u; };
            for (uint32 level = 0; level < (m_pool.tiered ? 3u : 1u); ++level)
            {
                const auto pool = m_pool.Class(level);
                for (uint32 i = pool.first; i < pool.first + pool.count; ++i)
                {
                    available[level] += CanEvict(m_slots[i], false) ? 1 : 0;
                    if (m_forecastTick)
                        spare[level] += CanEvict(m_slots[i], true) ? 1 : 0;
                }
            }
            const auto reserve = [&](uint32 level) {
                --available[bucket(level)];
                --spare[bucket(level)];
            };
            for (const auto& request : m_queue)
                reserve(request.level);
            for (const auto& result : m_results)
                reserve(result.request.level);
            if (m_reading)
                reserve(m_readingLevel);
            struct Candidate { uint32 group; uint32 level; float priority; };
            std::vector<Candidate> candidates;
            for (uint32 group = 0; group < m_groups.size(); ++group)
            {
                auto& state = m_groups[group];
                const uint32 level = BestDetail(state);
                if (level >= RVX_ROOT_LEVEL || state.pending[level] || state.slots[level] != RVX_NO_SLOT)
                    continue;
                // Approximate recoverable world error / nearest view depth.
                // This is scheduling only. GPU selection uses the full projection bound.
                const auto& metadata = input.groups[group];
                const auto& rows = input.clipRows;
                float nearest = rows[15];
                for (size_t axis = 0; axis < 3; ++axis)
                    nearest += rows[12+axis] * (rows[12+axis] >= 0 ? metadata.lower[axis] : metadata.upper[axis]);
                const float benefit = metadata.errors[output.feedback[group].selected] - metadata.errors[level];
                candidates.push_back({group, level, benefit / std::max(0.001f, nearest)});
            }
            if (m_prioritize)
                std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
                    return a.priority > b.priority;
                });
            if (m_forecastTick)
            {
                for (uint32 group = 0; group < m_groups.size(); ++group)
                {
                    const auto& state = m_groups[group];
                    const auto level = state.forecast;
                    if (level < RVX_ROOT_LEVEL && level != BestDetail(state) && !state.pending[level] &&
                        !state.quarantined[level] && state.slots[level] == RVX_NO_SLOT)
                        candidates.push_back({group, level, 0.0f});
                }
            }
            for (const auto& candidate : candidates)
            {
                if (outstanding >= capacity)
                    break;
                const auto group = candidate.group;
                auto& state = m_groups[group];
                const uint32 level = candidate.level;
                const bool speculative = BestDetail(state) != level;
                if (available[bucket(level)] <= 0 || (speculative && spare[bucket(level)] <= 0))
                    continue;
                reserve(level);
                m_queue.push_back({group, level, m_epoch});
                state.pending[level] = true;
                ++outstanding;
            }
            if (m_forecastTick)
                std::stable_partition(m_queue.begin(), m_queue.end(), [this](const Request& request) {
                    return BestDetail(m_groups[request.group]) == request.level;
                });
            m_ready.notify_one();
        }

        void ReadRequests() noexcept
        {
            try
            {
                std::unique_lock lock(m_mutex);
                for (;;)
                {
                    m_ready.wait(lock, [this] { return m_stopping || !m_queue.empty(); });
                    if (m_stopping)
                        return;
                    const Request request = m_queue.front();
                    m_queue.pop_front();
                    m_reading = true;
                    m_readingLevel = request.level;
                    lock.unlock();

                    Result result;
                    result.request = request;
                    try
                    {
                        result.page = m_archive.Load(request.group, request.level);
                    }
                    catch (const std::runtime_error&)
                    {
                        result.rejected = true;
                    }

                    lock.lock();
                    m_reading = false;
                    if (!result.rejected)
                        m_stats.readBytes += m_archive.Get(request.group, request.level).storedSize;
                    if (m_stopping)
                        return;
                    if (request.epoch != m_epoch)
                        ++m_stats.stale;
                    else
                        m_results.push_back(std::move(result));
                }
            }
            catch (...)
            {
                std::lock_guard lock(m_mutex);
                m_reading = false;
                m_workerError = std::current_exception();
            }
        }

        const Archive& m_archive;
        PoolLayout m_pool;
        bool m_prioritize = false;
        uint32 m_uploadLimit;
        CutPolicy m_cutPolicy;
        std::vector<GroupState> m_groups;
        std::vector<Slot> m_slots;
        uint32 m_tick = 0;
        uint32 m_followerTick = 0;
        uint32 m_epoch = 0;
        uint32 m_forecastTick = 0;
        std::array<float, 16> m_forecastCamera{};
        uint64 m_completion = 0;
        bool m_prepared = false;

        mutable std::mutex m_mutex;
        std::condition_variable m_ready;
        std::deque<Request> m_queue;
        std::deque<Result> m_results;
        CacheStats m_stats;
        bool m_stopping = false;
        bool m_reading = false;
        uint32 m_readingLevel = 0;
        std::exception_ptr m_workerError;
        std::thread m_worker;
    };
}
