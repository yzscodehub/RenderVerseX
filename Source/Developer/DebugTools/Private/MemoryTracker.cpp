/**
 * @file MemoryTracker.cpp
 * @brief Memory tracking implementation
 */

#include "Debug/MemoryTracker.h"

#include "Core/Log.h"

#include <algorithm>
#include <utility>

namespace RVX
{
    namespace
    {
        void PrintLeak(const AllocationInfo& info)
        {
            RVX_CORE_WARN("  LEAK: {} bytes at {} [{}]",
                          info.size, info.address, GetMemoryCategoryName(info.category));
            if (!info.file.empty())
                RVX_CORE_WARN("    Location: {}:{}", info.file, info.line);
            if (!info.function.empty())
                RVX_CORE_WARN("    Function: {}", info.function);
        }
    }

    // =========================================================================
    // Category Names
    // =========================================================================

    const char* GetMemoryCategoryName(MemoryCategory category)
    {
        static const char* names[] = {
            "General",
            "Render",
            "Scene",
            "Physics",
            "Audio",
            "Resource",
            "Scripting",
            "UI",
            "Debug",
            "Temp"
        };

        static_assert(sizeof(names) / sizeof(names[0]) == static_cast<size_t>(MemoryCategory::Count),
            "Memory category names array size mismatch");

        return names[static_cast<size_t>(category)];
    }

    // =========================================================================
    // Singleton
    // =========================================================================

    MemoryTracker& MemoryTracker::Get()
    {
        static MemoryTracker instance;
        return instance;
    }

    // =========================================================================
    // Lifecycle
    // =========================================================================

    void MemoryTracker::Initialize(bool trackCallStack)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_initialized)
                return;

            m_trackCallStack = trackCallStack;
            m_allocations.reserve(1024);
            m_initialized = true;
        }
        RVX_CORE_INFO("MemoryTracker initialized (callstack tracking: {})", trackCallStack);
    }

    void MemoryTracker::Shutdown()
    {
        decltype(m_allocations) leaks;
        CallbackSnapshot retiredCallbacks;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_initialized)
                return;

            m_initialized = false;
            leaks.swap(m_allocations);
            m_snapshots.clear();
            retiredCallbacks.swap(m_callbacks);
            // Lifetime totals and peaks survive, while live records are gone.
            m_currentBytes = 0;
            for (auto& stats : m_categoryStats)
                stats.currentBytes = 0;
        }

        if (Log::GetCoreLogger())
        {
            if (!leaks.empty())
            {
                RVX_CORE_WARN("MemoryTracker: {} memory leaks detected!", leaks.size());
                for (const auto& [ptr, info] : leaks)
                    PrintLeak(info);
            }
            RVX_CORE_INFO("MemoryTracker shutdown");
        }
        // Callback targets may run user code on destruction.
    }

    bool MemoryTracker::IsInitialized() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_initialized;
    }

    // =========================================================================
    // Allocation Tracking
    // =========================================================================

    void MemoryTracker::TrackAllocation(
        void* ptr,
        size_t size,
        const char* file,
        int32 line,
        MemoryCategory category,
        const char* function)
    {
        if (!ptr)
            return;
        if (category >= MemoryCategory::Count)
            category = MemoryCategory::General;

        AllocationInfo notification;
        CallbackSnapshot callbacks;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            if (!m_initialized || !m_enabled)
                return;
            if (m_allocations.contains(ptr))
            {
                lock.unlock();
                RVX_CORE_WARN("MemoryTracker: Duplicate allocation tracking for ptr {}", ptr);
                return;
            }

            AllocationInfo info;
            info.address = ptr;
            info.size = size;
            if (file)
                info.file = file;
            info.line = line;
            if (function)
                info.function = function;
            info.category = category;
            info.frameIndex = m_currentFrame;
            info.allocationIndex = m_nextAllocationIndex;
            info.threadId = std::this_thread::get_id();

            // Snapshot the selected callbacks without copying user callables.
            // Prepare all potentially throwing copies before committing counts.
            if (m_callbacks)
            {
                callbacks = m_callbacks;
                notification = info;
            }
            m_allocations.emplace(ptr, std::move(info));
            ++m_nextAllocationIndex;

            m_currentBytes += size;
            m_peakBytes = std::max(m_peakBytes, m_currentBytes);
            auto& stats = m_categoryStats[static_cast<size_t>(category)];
            stats.currentBytes += size;
            stats.peakBytes = std::max(stats.peakBytes, stats.currentBytes);
            stats.totalAllocated += size;
            ++stats.allocationCount;
        }
        NotifyCallbacks(callbacks, notification, true);
    }

    bool MemoryTracker::TrackDeallocation(void* ptr)
    {
        if (!ptr)
            return false;

        AllocationInfo notification;
        CallbackSnapshot callbacks;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_initialized)
                return false;

            const auto it = m_allocations.find(ptr);
            if (it == m_allocations.end())
                return false;

            callbacks = m_callbacks;
            notification = std::move(it->second);
            m_allocations.erase(it);

            m_currentBytes -= notification.size;
            auto& stats = m_categoryStats[static_cast<size_t>(notification.category)];
            stats.currentBytes -= notification.size;
            stats.totalFreed += notification.size;
            ++stats.freeCount;
        }
        NotifyCallbacks(callbacks, notification, false);
        return true;
    }

    void MemoryTracker::TrackReallocation(
        void* oldPtr,
        void* newPtr,
        size_t newSize,
        const char* file,
        int32 line,
        MemoryCategory category)
    {
        if (newPtr == nullptr && newSize != 0)
            return;

        if (oldPtr != nullptr)
        {
            TrackDeallocation(oldPtr);
        }

        if (newPtr != nullptr)
        {
            TrackAllocation(newPtr, newSize, file, line, category, nullptr);
        }
    }

    // =========================================================================
    // Queries
    // =========================================================================

    std::optional<AllocationInfo> MemoryTracker::GetAllocationInfo(void* ptr) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (const auto it = m_allocations.find(ptr); it != m_allocations.end())
            return it->second;
        return std::nullopt;
    }

    std::vector<AllocationInfo> MemoryTracker::GetActiveAllocations() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        std::vector<AllocationInfo> result;
        result.reserve(m_allocations.size());

        for (const auto& [ptr, info] : m_allocations)
        {
            result.push_back(info);
        }

        // Sort by allocation index for consistent ordering
        std::sort(result.begin(), result.end(),
            [](const AllocationInfo& a, const AllocationInfo& b) {
                return a.allocationIndex < b.allocationIndex;
            });

        return result;
    }

    MemorySummary MemoryTracker::GetSummary() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        MemorySummary summary;
        summary.totalCurrentBytes = m_currentBytes;
        summary.totalPeakBytes = m_peakBytes;
        summary.totalAllocations = m_nextAllocationIndex;
        summary.activeAllocations = m_allocations.size();

        for (size_t i = 0; i < static_cast<size_t>(MemoryCategory::Count); ++i)
        {
            summary.categories[i] = m_categoryStats[i];
        }

        return summary;
    }

    MemoryCategoryStats MemoryTracker::GetCategoryStats(MemoryCategory category) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return category < MemoryCategory::Count
            ? m_categoryStats[static_cast<size_t>(category)] : MemoryCategoryStats{};
    }

    // =========================================================================
    // Analysis
    // =========================================================================

    bool MemoryTracker::HasLeaks() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return !m_allocations.empty();
    }

    uint64 MemoryTracker::GetActiveAllocationCount() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_allocations.size();
    }

    size_t MemoryTracker::GetTotalAllocatedBytes() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_currentBytes;
    }

    size_t MemoryTracker::GetPeakAllocatedBytes() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_peakBytes;
    }

    void MemoryTracker::PrintSummary() const
    {
        auto summary = GetSummary();

        RVX_CORE_INFO("=== Memory Summary ===");
        RVX_CORE_INFO("  Current: {} bytes ({:.2f} MB)",
            summary.totalCurrentBytes,
            summary.totalCurrentBytes / (1024.0 * 1024.0));
        RVX_CORE_INFO("  Peak: {} bytes ({:.2f} MB)",
            summary.totalPeakBytes,
            summary.totalPeakBytes / (1024.0 * 1024.0));
        RVX_CORE_INFO("  Total Allocations: {}", summary.totalAllocations);
        RVX_CORE_INFO("  Active Allocations: {}", summary.activeAllocations);

        RVX_CORE_INFO("  By Category:");
        for (size_t i = 0; i < static_cast<size_t>(MemoryCategory::Count); ++i)
        {
            const auto& cat = summary.categories[i];
            if (cat.allocationCount > 0)
            {
                RVX_CORE_INFO("    {}: {} bytes ({} allocs)",
                    GetMemoryCategoryName(static_cast<MemoryCategory>(i)),
                    cat.currentBytes,
                    cat.allocationCount - cat.freeCount);
            }
        }
    }

    void MemoryTracker::PrintAllocations() const
    {
        auto allocations = GetActiveAllocations();

        RVX_CORE_INFO("=== Active Allocations ({}) ===", allocations.size());
        for (const auto& info : allocations)
        {
            RVX_CORE_INFO("  {} bytes at {} [{}] {}:{}",
                info.size,
                info.address,
                GetMemoryCategoryName(info.category),
                info.file.empty() ? "unknown" : info.file,
                info.line);
        }
    }

    void MemoryTracker::PrintLeaks() const
    {
        auto leaks = GetLeaks();

        RVX_CORE_WARN("=== Memory Leaks ({}) ===", leaks.size());
        for (const auto& info : leaks)
            PrintLeak(info);
    }

    // =========================================================================
    // Configuration and callbacks
    // =========================================================================

    void MemoryTracker::SetEnabled(bool enabled)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_enabled = enabled;
    }

    bool MemoryTracker::IsEnabled() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_enabled;
    }

    void MemoryTracker::SetFrameIndex(uint64 frame)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_currentFrame = frame;
    }

    void MemoryTracker::RegisterCallback(MemoryEventCallback callback)
    {
        if (!callback)
            return;

        const auto owned = std::make_shared<const MemoryEventCallback>(std::move(callback));
        CallbackSnapshot retiredCallbacks;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto updated = m_callbacks ? std::make_shared<CallbackList>(*m_callbacks)
                                       : std::make_shared<CallbackList>();
            updated->push_back(owned);
            retiredCallbacks = std::exchange(m_callbacks, std::move(updated));
        }
    }

    void MemoryTracker::ClearCallbacks()
    {
        CallbackSnapshot retiredCallbacks;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            retiredCallbacks.swap(m_callbacks);
        }
    }

    void MemoryTracker::NotifyCallbacks(const CallbackSnapshot& callbacks,
                                        const AllocationInfo& info, bool isAllocation) noexcept
    {
        if (!callbacks)
            return;

        for (const auto& callback : *callbacks)
        {
            try
            {
                (*callback)(info, isAllocation);
            }
            catch (...)
            {
                try
                {
                    if (const auto& logger = Log::GetCoreLogger())
                        logger->warn("MemoryTracker: memory-event callback threw");
                }
                catch (...)
                {
                    // Notification failure must never prevent tracked delete.
                }
            }
        }
    }

    // =========================================================================
    // Snapshots
    // =========================================================================

    uint32 MemoryTracker::TakeSnapshot()
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        uint32 snapshotId = m_nextSnapshotId++;

        Snapshot snapshot;
        snapshot.allocationIndex = m_nextAllocationIndex;

        for (const auto& [ptr, info] : m_allocations)
        {
            snapshot.activePointers.push_back(ptr);
        }

        m_snapshots[snapshotId] = std::move(snapshot);

        return snapshotId;
    }

    std::vector<AllocationInfo> MemoryTracker::GetAllocationsSinceSnapshot(uint32 snapshotId) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);

        std::vector<AllocationInfo> result;

        auto it = m_snapshots.find(snapshotId);
        if (it == m_snapshots.end())
        {
            return result;
        }

        const Snapshot& snapshot = it->second;

        for (const auto& [ptr, info] : m_allocations)
        {
            if (info.allocationIndex >= snapshot.allocationIndex)
            {
                result.push_back(info);
            }
        }

        return result;
    }

    void MemoryTracker::ClearSnapshot(uint32 snapshotId)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_snapshots.erase(snapshotId);
    }

} // namespace RVX
