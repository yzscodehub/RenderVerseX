#include "Core/Log.h"

#ifndef RVX_TRACK_MEMORY
#define RVX_TRACK_MEMORY
#endif

#include "Core/Memory/Allocators.h"
#include "Debug/MemoryTracker.h"

#include <gtest/gtest.h>

TEST(MemoryTrackerLinkValidation, DeveloperMemoryTrackerComposition)
{
    RVX::Log::Initialize();
    auto& debug = RVX::MemoryTracker::Get();
    debug.Initialize();

    // The macros call the tracked Core allocator. The Debug singleton below
    // also needs its own object file and must see an independent allocation.
    auto& core = RVX::CoreAllocationTracker::Get();
    const auto before = core.GetTotalAllocated();
    const auto count = core.GetAllocationCount();
    auto* value = RVX_NEW(int, 42);
    EXPECT_EQ(core.GetTotalAllocated(), before + sizeof(int));
    EXPECT_EQ(core.GetAllocationCount(), count + 1u);
    EXPECT_GE(core.GetPeakAllocated(), before + sizeof(int));
    EXPECT_EQ(debug.GetActiveAllocationCount(), 0u);
    debug.TrackAllocation(value, sizeof(*value));
    EXPECT_EQ(debug.GetActiveAllocationCount(), 1u);
    EXPECT_EQ(*value, 42);
    EXPECT_TRUE(debug.TrackDeallocation(value));
    RVX_DELETE(value);
    EXPECT_EQ(core.GetTotalAllocated(), before);

    debug.Shutdown();
    RVX::Log::Shutdown();
}
