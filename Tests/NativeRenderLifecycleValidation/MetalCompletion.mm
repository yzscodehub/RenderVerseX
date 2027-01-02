#include "Common/GpuTestUtils.h"
#include "MetalCommandContext.h"
#include "MetalDevice.h"
#include "MetalSynchronization.h"

#include <array>
#include <chrono>
#include <future>
#include <thread>

// Exercise the actual completion handler without asking a GPU to execute an
// invalid command buffer. Only the three selectors used by the observer are
// implemented. The next test separately exercises an actual queued buffer.
@interface RVXControlledMetalCompletion : NSObject
@property(nonatomic, copy) MTLCommandBufferHandler completion;
@end

@implementation RVXControlledMetalCompletion
- (void)addCompletedHandler:(MTLCommandBufferHandler)handler { self.completion = handler; }
- (MTLCommandBufferStatus)status { return MTLCommandBufferStatusError; }
- (NSError*)error { return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:17 userInfo:nil]; }
@end

namespace
{
    using namespace RVX;
    using namespace std::chrono_literals;

    TEST(MetalSubmissionValidation, AsyncCompletionFaultInterruptsAnExistingWait)
    {
        auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Metal, {});
        RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Metal);
        auto fence = device->CreateFence(0);
        ASSERT_NE(fence.Get(), nullptr);
        auto* nativeFence = static_cast<MetalFence*>(fence.Get());
        auto* nativeDevice = static_cast<MetalDevice*>(device.get());
        RVXControlledMetalCompletion* source = [RVXControlledMetalCompletion new];
        nativeDevice->ObserveCommandBuffer((id<MTLCommandBuffer>)source,
                                           RHIDeviceFaultOperation::CommandSubmission);
        auto waiter = std::async(std::launch::async, [&] { fence->Wait(1, 5'000'000'000ULL); });
        const auto end = std::chrono::steady_clock::now() + 1s;
        while (!nativeFence->HasActiveWait() && std::chrono::steady_clock::now() < end)
        {
            std::this_thread::yield();
        }
        EXPECT_TRUE(nativeFence->HasActiveWait());
        auto completion = std::async(std::launch::async, [source] {
            @autoreleasepool
            {
                source.completion((id<MTLCommandBuffer>)source);
            }
        });
        completion.get();
        EXPECT_EQ(waiter.wait_for(1s), std::future_status::ready);
        waiter.get();
        device->WaitIdle();
        EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::DeviceLost);
        EXPECT_EQ(device->GetLastDeviceFault().nativeError, 17u);
        EXPECT_EQ(fence->GetCompletedValue(), 0u);
    }

    TEST(MetalSubmissionValidation, InvalidTailLeavesValidPrefixUnsubmitted)
    {
        auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Metal, {});
        RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Metal);
        auto prefix = device->CreateCommandContext(RHICommandQueueType::Graphics);
        auto invalid = device->CreateCommandContext(RHICommandQueueType::Graphics);
        auto fence = device->CreateFence(0);
        ASSERT_TRUE(prefix && invalid && fence);
        prefix->Begin();
        prefix->End();
        auto buffer = static_cast<MetalCommandContext*>(prefix.Get())->GetCommandBuffer();
        ASSERT_TRUE(buffer != nil);
        ASSERT_EQ(buffer.status, MTLCommandBufferStatusNotEnqueued);
        std::array<RHICommandContext*, 2> batch{prefix.Get(), invalid.Get()};
        EXPECT_EQ(device->SubmitCommandContexts(batch, fence.Get()), 0u);
        EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::FatalError);
        EXPECT_EQ(buffer.status, MTLCommandBufferStatusNotEnqueued);
        EXPECT_EQ(static_cast<MetalFence*>(fence.Get())->GetPendingValue(), 0u);
    }

    TEST(MetalSubmissionValidation, InvalidFirstBufferDoesNotRetireAnOlderSubmission)
    {
        auto device = RVX::Test::CreateNativeValidationDevice(RHIBackendType::Metal, {});
        RVX_GTEST_REQUIRE_GPU_DEVICE(device, RHIBackendType::Metal);
        auto earlier = device->CreateCommandContext(RHICommandQueueType::Graphics);
        auto invalid = device->CreateCommandContext(RHICommandQueueType::Graphics);
        auto tail = device->CreateCommandContext(RHICommandQueueType::Graphics);
        auto gate = device->CreateFence(0);
        auto done = device->CreateFence(0);
        auto rejected = device->CreateFence(0);
        ASSERT_TRUE(earlier && invalid && tail && gate && done && rejected);
        earlier->Begin();
        auto buffer = static_cast<MetalCommandContext*>(earlier.Get())->GetCommandBuffer();
        auto event = static_cast<MetalFence*>(gate.Get())->GetMTLSharedEvent();
        ASSERT_TRUE(buffer != nil && event != nil);
        [buffer encodeWaitForEvent:event value:1];
        earlier->End();
        tail->Begin();
        tail->End();
        const auto value = device->SubmitCommandContext(earlier.Get(), done.Get());
        EXPECT_NE(value, 0u);
        std::array<RHICommandContext*, 2> batch{invalid.Get(), tail.Get()};
        EXPECT_EQ(device->SubmitCommandContexts(batch, rejected.Get()), 0u);
        EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::FatalError);
        auto idle = std::async(std::launch::async, [&] { device->WaitIdle(); });
        EXPECT_EQ(idle.wait_for(20ms), std::future_status::timeout);
        gate->Signal(1);
        idle.get();
        EXPECT_EQ(done->GetCompletedValue(), value);
        EXPECT_EQ(rejected->GetCompletedValue(), 0u);
        EXPECT_EQ(static_cast<MetalFence*>(rejected.Get())->GetPendingValue(), 0u);
    }
}
