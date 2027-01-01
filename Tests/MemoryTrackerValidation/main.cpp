#include "Core/Log.h"
#ifndef RVX_TRACK_MEMORY
#define RVX_TRACK_MEMORY
#endif
#include "Debug/MemoryTracker.h"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace
{
    using namespace RVX;
    using namespace std::chrono_literals;

    class MemoryTrackerValidation : public ::testing::Test
    {
    protected:
        static void SetUpTestSuite() { Log::Initialize(); }
        static void TearDownTestSuite() { Log::Shutdown(); }

        void SetUp() override
        {
            tracker.Initialize();
            tracker.SetEnabled(true);
        }

        void TearDown() override { tracker.Shutdown(); }

        MemoryTracker& tracker = MemoryTracker::Get();
    };

    TEST_F(MemoryTrackerValidation, CategorySentinelDoesNotAddressAStatisticsSlot)
    {
        int value = 0;
        const auto before = tracker.GetCategoryStats(MemoryCategory::General);
        tracker.TrackAllocation(&value, sizeof(value), nullptr, 0, MemoryCategory::Count);
        const auto saved = tracker.GetAllocationInfo(&value);
        ASSERT_TRUE(saved);
        EXPECT_EQ(saved->category, MemoryCategory::General);
        EXPECT_EQ(tracker.GetCategoryStats(MemoryCategory::General).currentBytes,
                  before.currentBytes + sizeof(value));
        EXPECT_EQ(tracker.GetCategoryStats(MemoryCategory::Count).currentBytes, 0u);
        EXPECT_TRUE(tracker.TrackDeallocation(&value));
        EXPECT_EQ(tracker.GetCategoryStats(MemoryCategory::General).currentBytes,
                  before.currentBytes);
    }

    TEST_F(MemoryTrackerValidation, CallbacksCanQueryAndTrackReentrantly)
    {
        for (const bool allocation : {true, false})
        {
            SCOPED_TRACE(allocation);
            int tracked = 0;
            int nested = 0;
            if (!allocation)
                tracker.TrackAllocation(&tracked, sizeof(tracked));

            const auto before = tracker.GetSummary();
            std::promise<void> entered;
            auto started = entered.get_future();
            std::promise<MemorySummary> sampled;
            auto summary = sampled.get_future();
            std::jthread reader([&]
            {
                if (started.wait_for(2s) == std::future_status::ready)
                    sampled.set_value(tracker.GetSummary());
            });

            bool enteredWithUnlockedTracker = false;
            bool calledTail = false;
            tracker.RegisterCallback([&](const AllocationInfo& info, bool isAllocation)
            {
                EXPECT_EQ(info.address, &tracked);
                EXPECT_EQ(isAllocation, allocation);
                entered.set_value();
                // Keep the pre-fix deadlock bounded before attempting direct
                // reentry. The observer always joins after the notification.
                enteredWithUnlockedTracker = summary.wait_for(500ms) == std::future_status::ready;
                if (!enteredWithUnlockedTracker)
                    return;

                const auto visible = summary.get();
                EXPECT_EQ(visible.activeAllocations, allocation
                    ? before.activeAllocations + 1 : before.activeAllocations - 1);
                EXPECT_EQ(visible.totalCurrentBytes, allocation
                    ? before.totalCurrentBytes + sizeof(tracked)
                    : before.totalCurrentBytes - sizeof(tracked));
                EXPECT_EQ(static_cast<bool>(tracker.GetAllocationInfo(&tracked)), allocation);
                tracker.ClearCallbacks();
                tracker.TrackAllocation(&nested, sizeof(nested));
                EXPECT_TRUE(tracker.TrackDeallocation(&nested));
            });
            tracker.RegisterCallback([&](const AllocationInfo& info, bool)
            {
                EXPECT_EQ(info.address, &tracked);
                calledTail = true;
            });

            if (allocation)
                tracker.TrackAllocation(&tracked, sizeof(tracked));
            else
                EXPECT_TRUE(tracker.TrackDeallocation(&tracked));

            reader.join();
            tracker.ClearCallbacks();
            EXPECT_TRUE(enteredWithUnlockedTracker);
            EXPECT_TRUE(calledTail);
            if (allocation)
                EXPECT_TRUE(tracker.TrackDeallocation(&tracked));
        }
    }

    TEST_F(MemoryTrackerValidation, QueryOwnsAllocationAndSourceMetadata)
    {
        int tracked = 0;
        char file[] = "snapshot.cpp";
        char function[] = "BuildAllocation";
        tracker.SetFrameIndex(123u);
        tracker.TrackAllocation(&tracked, sizeof(tracked), file, 321,
                                MemoryCategory::Resource, function);
        const auto saved = tracker.GetAllocationInfo(&tracked);
        ASSERT_TRUE(saved);
        file[0] = 'X';
        function[0] = 'X';
        EXPECT_EQ(std::string_view(saved->file), "snapshot.cpp");
        EXPECT_EQ(std::string_view(saved->function), "BuildAllocation");

        const bool ownsValue = !std::is_pointer_v<decltype(saved)>;
        bool removed = false;
        std::jthread remove([&] { removed = tracker.TrackDeallocation(&tracked); });
        remove.join();
        ASSERT_TRUE(removed);
        EXPECT_FALSE(tracker.GetAllocationInfo(&tracked));
        // A pointer returned by the original API is already invalid here.
        ASSERT_TRUE(ownsValue);
        EXPECT_EQ(saved->address, &tracked);
        EXPECT_EQ(saved->size, sizeof(tracked));
        EXPECT_EQ(saved->line, 321);
        EXPECT_EQ(saved->category, MemoryCategory::Resource);
        EXPECT_EQ(saved->frameIndex, 123u);
        EXPECT_EQ(std::string_view(saved->file), "snapshot.cpp");
        EXPECT_EQ(std::string_view(saved->function), "BuildAllocation");
    }

    TEST_F(MemoryTrackerValidation, ThrowingOrEmptyCallbacksCannotSkipTailOrDelete)
    {
        struct Object
        {
            bool& destroyed;
            ~Object() { destroyed = true; }
        };

        int throwingCalls = 0;
        std::vector<bool> tail;
        tracker.RegisterCallback([&](const AllocationInfo&, bool)
        {
            ++throwingCalls;
            throw std::runtime_error("injected callback error");
        });
        tracker.RegisterCallback({});
        tracker.RegisterCallback([&](const AllocationInfo&, bool allocation)
        {
            tail.push_back(allocation);
        });

        bool destroyed = false;
        auto* object = new Object{destroyed};
        EXPECT_NO_THROW(tracker.TrackAllocation(object, sizeof(Object)));
        EXPECT_NO_THROW(RVX_TRACKED_DELETE(object));
        EXPECT_TRUE(destroyed);
        EXPECT_EQ(throwingCalls, 2);
        EXPECT_EQ(tail, (std::vector<bool>{true, false}));

        tracker.ClearCallbacks();
        if (!destroyed)
        {
            // Keep the red test from leaking its own heap allocation.
            tracker.TrackDeallocation(object);
            delete object;
        }
    }

    TEST_F(MemoryTrackerValidation, AddressReuseAndShutdownKeepPriorQueryCopiesIndependent)
    {
        int address = 0;
        tracker.TrackAllocation(&address, 12u, "first.cpp", 1,
                                MemoryCategory::Render, "First");
        const auto first = tracker.GetAllocationInfo(&address);
        ASSERT_TRUE(first);
        // Pre-fix lookups return a borrowed pointer. Never dereference it
        // after removal while running the negative control.
        ASSERT_FALSE((std::is_pointer_v<decltype(first)>));
        const auto snapshot = tracker.TakeSnapshot();
        ASSERT_TRUE(tracker.TrackDeallocation(&address));

        tracker.TrackAllocation(&address, 24u, "second.cpp", 2,
                                MemoryCategory::Render, "Second");
        const auto second = tracker.GetAllocationInfo(&address);
        ASSERT_TRUE(second);
        EXPECT_LT(first->allocationIndex, second->allocationIndex);
        EXPECT_EQ(first->address, second->address);
        EXPECT_EQ(first->size, 12u);
        EXPECT_EQ(second->size, 24u);
        EXPECT_EQ(std::string_view(first->file), "first.cpp");
        EXPECT_EQ(std::string_view(second->file), "second.cpp");
        const auto diff = tracker.GetAllocationsSinceSnapshot(snapshot);
        ASSERT_EQ(diff.size(), 1u);
        EXPECT_EQ(diff.front().allocationIndex, second->allocationIndex);

        tracker.Shutdown();
        EXPECT_FALSE(tracker.GetAllocationInfo(&address));
        EXPECT_EQ(tracker.GetSummary().activeAllocations, 0u);
        EXPECT_EQ(tracker.GetTotalAllocatedBytes(), 0u);
        EXPECT_EQ(tracker.GetCategoryStats(MemoryCategory::Render).currentBytes, 0u);

        tracker.Initialize();
        tracker.TrackAllocation(&address, 36u, "third.cpp", 3);
        EXPECT_TRUE(tracker.GetAllocationsSinceSnapshot(snapshot).empty());
        const auto third = tracker.GetAllocationInfo(&address);
        ASSERT_TRUE(third);
        EXPECT_LT(second->allocationIndex, third->allocationIndex);
        EXPECT_EQ(std::string_view(first->function), "First");
        EXPECT_EQ(std::string_view(second->function), "Second");
        EXPECT_EQ(std::string_view(diff.front().file), "second.cpp");
        EXPECT_EQ(third->size, 36u);
        EXPECT_TRUE(tracker.TrackDeallocation(&address));
    }

    TEST_F(MemoryTrackerValidation, FailedNonzeroReallocationKeepsOriginalRecord)
    {
        int original = 0;
        int replacement = 0;
        tracker.TrackAllocation(&original, 12u, "original.cpp", 17);
        const auto initial = tracker.GetAllocationInfo(&original);
        ASSERT_TRUE(initial);
        const uint64 initialIndex = initial->allocationIndex;

        tracker.TrackReallocation(&original, nullptr, 24u);
        const auto afterFailure = tracker.GetAllocationInfo(&original);
        ASSERT_TRUE(afterFailure);
        EXPECT_EQ(afterFailure->allocationIndex, initialIndex);
        EXPECT_EQ(afterFailure->size, 12u);
        EXPECT_EQ(tracker.GetTotalAllocatedBytes(), 12u);

        tracker.TrackReallocation(&original, &replacement, 24u);
        EXPECT_FALSE(tracker.GetAllocationInfo(&original));
        EXPECT_EQ(tracker.GetTotalAllocatedBytes(), 24u);
        tracker.TrackReallocation(&replacement, nullptr, 0u);
        EXPECT_FALSE(tracker.GetAllocationInfo(&replacement));
        EXPECT_EQ(tracker.GetTotalAllocatedBytes(), 0u);
    }

    TEST_F(MemoryTrackerValidation, DisabledTrackingStillRetiresKnownAllocations)
    {
        int tracked = 0;
        int ignored = 0;
        tracker.TrackAllocation(&tracked, 12u, nullptr, 0, MemoryCategory::Audio);
        const auto before = tracker.GetCategoryStats(MemoryCategory::Audio);
        std::vector<bool> events;
        tracker.RegisterCallback([&](const AllocationInfo& info, bool allocation)
        {
            EXPECT_EQ(info.address, &tracked);
            events.push_back(allocation);
        });

        tracker.SetEnabled(false);
        tracker.TrackAllocation(&ignored, 48u);
        EXPECT_FALSE(tracker.GetAllocationInfo(&ignored));
        EXPECT_TRUE(tracker.TrackDeallocation(&tracked));

        tracker.SetEnabled(true);
        EXPECT_FALSE(tracker.GetAllocationInfo(&tracked));
        EXPECT_EQ(tracker.GetTotalAllocatedBytes(), 0u);
        EXPECT_EQ(tracker.GetActiveAllocationCount(), 0u);
        const auto after = tracker.GetCategoryStats(MemoryCategory::Audio);
        EXPECT_EQ(after.currentBytes, 0u);
        EXPECT_EQ(after.freeCount, before.freeCount + 1u);
        EXPECT_EQ(after.totalFreed, before.totalFreed + 12u);
        EXPECT_EQ(events, (std::vector<bool>{false}));
        tracker.ClearCallbacks();
    }

    TEST_F(MemoryTrackerValidation, CallbackStateIsPreservedAcrossNotifications)
    {
        int tracked = 0;
        std::vector<int> calls;
        tracker.RegisterCallback([&calls, count = 0](const AllocationInfo&, bool) mutable
        {
            calls.push_back(++count);
        });
        tracker.TrackAllocation(&tracked, sizeof(tracked));
        EXPECT_TRUE(tracker.TrackDeallocation(&tracked));
        EXPECT_EQ(calls, (std::vector<int>{1, 2}));
        tracker.ClearCallbacks();
    }
}
