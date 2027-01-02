#include "Common/GpuTestUtils.h"

#include <array>
#include <chrono>
#include <future>

namespace
{
    using namespace RVX;

    TEST(MetalSubmissionValidation, EmptyFramesCannotExhaustTheFrameSlots)
    {
        auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Metal, {});
        RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Metal);
        for (int iteration = 0; iteration < 16; ++iteration)
        {
            device->BeginFrame();
            device->EndFrame();
            ASSERT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
        }
        auto commands = device->CreateCommandContext(RHICommandQueueType::Graphics);
        auto fence = device->CreateFence(0);
        ASSERT_NE(commands.Get(), nullptr);
        ASSERT_NE(fence.Get(), nullptr);
        device->BeginFrame();
        commands->Begin();
        commands->End();
        const auto value = device->SubmitCommandContext(commands.Get(), fence.Get());
        device->EndFrame();
        ASSERT_NE(value, 0u);
        device->WaitIdle();
        EXPECT_GE(fence->GetCompletedValue(), value);
    }

    TEST(MetalSubmissionValidation, MissingNativeCommandBufferRejectsWholeBatch)
    {
        auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Metal, {});
        RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Metal);
        auto first = device->CreateCommandContext(RHICommandQueueType::Graphics);
        auto invalid = device->CreateCommandContext(RHICommandQueueType::Graphics);
        auto fence = device->CreateFence(0);
        ASSERT_NE(first.Get(), nullptr);
        ASSERT_NE(invalid.Get(), nullptr);
        ASSERT_NE(fence.Get(), nullptr);
        device->BeginFrame();
        first->Begin();
        first->End();
        // No Begin on the second context. No command in the batch may run.
        using namespace std::chrono_literals;
        std::promise<void> waiting;
        auto entered = waiting.get_future();
        auto blocked = std::async(std::launch::async, [&]
        {
            waiting.set_value();
            fence->Wait(1u, 5'000'000'000ULL);
        });
        EXPECT_EQ(entered.wait_for(1s), std::future_status::ready);
        EXPECT_EQ(blocked.wait_for(20ms), std::future_status::timeout);
        std::array<RHICommandContext*, 2> commands{first.Get(), invalid.Get()};
        EXPECT_EQ(device->SubmitCommandContexts(commands, fence.Get()), 0u);
        device->EndFrame();
        EXPECT_EQ(blocked.wait_for(1s), std::future_status::ready);
        blocked.get();
        EXPECT_EQ(fence->GetCompletedValue(), 0u);
        EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::FatalError);
    }
}
