#include "MetalFrameSlots.h"

#include <gtest/gtest.h>

#include <atomic>
#include <thread>

namespace
{
    using RVX::MetalFrameSlot;

    TEST(MetalFrameSlotsValidation, EndsWithoutSubmissionOrAfterEarlyCompletion)
    {
        MetalFrameSlot aborted;
        EXPECT_TRUE(aborted.EndFrame());
        MetalFrameSlot frame;
        frame.TrackSubmission();
        EXPECT_FALSE(frame.CompleteSubmission());
        frame.TrackSubmission();
        EXPECT_FALSE(frame.CompleteSubmission());
        EXPECT_TRUE(frame.EndFrame());
    }

    TEST(MetalFrameSlotsValidation, ReturnsOnlyAfterLastCompletion)
    {
        MetalFrameSlot frame;
        frame.TrackSubmission();
        frame.TrackSubmission();
        EXPECT_FALSE(frame.EndFrame());
        EXPECT_FALSE(frame.CompleteSubmission());
        EXPECT_TRUE(frame.CompleteSubmission());
    }

    TEST(MetalFrameSlotsValidation, ConcurrentEndAndCompletionReturnExactlyOnce)
    {
        for (int round = 0; round < 32; ++round)
        {
            MetalFrameSlot frame;
            std::atomic<unsigned> returned{0};
            frame.TrackSubmission();
            frame.TrackSubmission();
            const auto completion = [&] { returned += frame.CompleteSubmission() ? 1u : 0u; };
            std::thread a(completion);
            std::thread b(completion);
            returned += frame.EndFrame() ? 1u : 0u;
            a.join();
            b.join();
            EXPECT_EQ(returned.load(), 1u);
        }
    }
}
