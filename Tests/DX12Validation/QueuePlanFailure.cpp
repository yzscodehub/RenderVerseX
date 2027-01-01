#include "Common/GpuTestUtils.h"
#include "DX12CommandContext.h"
#include "DX12Device.h"
#include "DX12Resources.h"
#include "Resources/RenderRetirementQueue.h"
#include "Resources/RenderSubmissionTracker.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <utility>
#include <vector>

using namespace RVX;

namespace
{
    constexpr uint32 RepairQueueInitialMarker = 0x13579BDFu;
    constexpr uint32 RepairQueueExecutedMarker = 0xACED4271u;

    enum class RepairQueueSubmitMode : uint8 { Single, Array, Plan };

    // Keep native resources and the allocator for each copy alive even when an
    // earlier implementation detaches its command-context allocator too soon.
    // The context retains its own allocator for the allocator-signal path.
    struct RepairQueueCopy
    {
        RHIBufferRef upload;
        RHIBufferRef readback;
        RHICommandContextRef context;
        ComPtr<ID3D12CommandAllocator> allocator;

        bool Initialize(DX12Device& device, RHICommandQueueType queue,
                        bool recordOnContext = false)
        {
            upload = device.CreateBuffer(
                {2 * sizeof(uint32), RHIBufferUsage::CopySrc, RHIMemoryType::Upload});
            readback = device.CreateBuffer(
                {sizeof(uint32), RHIBufferUsage::CopyDst, RHIMemoryType::Readback});
            context = device.CreateCommandContext(queue);
            if (!upload || !readback || !context)
            {
                return false;
            }
            const std::array values{RepairQueueInitialMarker, RepairQueueExecutedMarker};
            if (!upload->Upload(values.data(), values.size()))
            {
                return false;
            }
            auto* nativeContext = static_cast<DX12CommandContext*>(context.Get());
            auto* list = nativeContext->GetCommandList();
            if (recordOnContext && list)
            {
                context->Begin();
                CopyMarker(*list, sizeof(uint32));
                context->End();
                return true;
            }
            if (!list || FAILED(device.GetD3DDevice()->CreateCommandAllocator(
                    nativeContext->GetD3DListType(), IID_PPV_ARGS(&allocator))))
            {
                return false;
            }
            context->Begin();
            context->End();
            if (FAILED(list->Reset(allocator.Get(), nullptr)))
            {
                return false;
            }
            CopyMarker(*list, sizeof(uint32));
            return SUCCEEDED(list->Close());
        }

        void CopyMarker(ID3D12GraphicsCommandList& list, uint64 sourceOffset) const
        {
            list.CopyBufferRegion(
                static_cast<DX12Buffer*>(readback.Get())->GetResource(), 0,
                static_cast<DX12Buffer*>(upload.Get())->GetResource(), sourceOffset,
                sizeof(uint32));
        }

        ID3D12CommandList* GetList() const
        {
            return static_cast<DX12CommandContext*>(context.Get())->GetCommandList();
        }

        std::optional<uint32> ReadMarker() const
        {
            // RHI mapping is correctly disabled after a terminal error. Probe
            // the test-owned native readback only after independent completion.
            auto* resource = static_cast<DX12Buffer*>(readback.Get())->GetResource();
            const D3D12_RANGE readRange{0, sizeof(uint32)};
            void* mapped = nullptr;
            if (!resource || FAILED(resource->Map(0, &readRange, &mapped)) || !mapped)
            {
                return std::nullopt;
            }
            uint32 marker = 0;
            std::memcpy(&marker, mapped, sizeof(marker));
            const D3D12_RANGE noWrites{0, 0};
            resource->Unmap(0, &noWrites);
            return marker;
        }
    };

    bool WaitForRepairQueueFence(ID3D12Fence& fence)
    {
        using namespace std::chrono_literals;
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        for (;;)
        {
            const uint64 completed = fence.GetCompletedValue();
            if (completed == std::numeric_limits<uint64>::max())
            {
                return false;
            }
            if (completed >= 1)
            {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline)
            {
                return false;
            }
            std::this_thread::sleep_for(1ms);
        }
    }

    bool PrimeRepairQueueCopies(DX12Device& device, std::span<RepairQueueCopy*> copies)
    {
        auto* nativeDevice = device.GetD3DDevice();
        auto* queue = device.GetCopyQueue();
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Fence> done;
        if (FAILED(nativeDevice->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&allocator))) ||
            FAILED(nativeDevice->CreateCommandList(
                0, D3D12_COMMAND_LIST_TYPE_COPY, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
            FAILED(nativeDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done))))
        {
            return false;
        }
        for (const auto* copy : copies)
        {
            copy->CopyMarker(*list.Get(), 0);
        }
        if (FAILED(list->Close()))
        {
            return false;
        }
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        return SUCCEEDED(queue->Signal(done.Get(), 1)) && WaitForRepairQueueFence(*done.Get());
    }

    struct RepairQueueBlocker
    {
        ComPtr<ID3D12Fence> fence;
        bool queued = false;
        bool open = false;

        bool Enqueue(ID3D12Device& device, ID3D12CommandQueue& queue)
        {
            queued = SUCCEEDED(device.CreateFence(
                0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) &&
                SUCCEEDED(queue.Wait(fence.Get(), 1));
            return queued;
        }

        HRESULT Open()
        {
            if (!queued || open)
            {
                return S_OK;
            }
            const HRESULT result = fence->Signal(1);
            open = SUCCEEDED(result);
            return result;
        }

        ~RepairQueueBlocker() { static_cast<void>(Open()); }
    };

    struct RepairQueueFault
    {
        DX12QueueStep step = DX12QueueStep::TerminalSignal;
        uint32 failedDrainSignals = 0;
        ID3D12CommandQueue* prefixQueue = nullptr;
        ID3D12Fence* prefixDone = nullptr;
        std::atomic<bool> injected{false};
        std::atomic<HRESULT> witnessResult{E_PENDING};
        std::atomic<uint32> drainAttempts{0};

        static HRESULT Hook(void* user, DX12QueueStep step) noexcept
        {
            auto& state = *static_cast<RepairQueueFault*>(user);
            if (step == DX12QueueStep::FailureDrainSignal)
            {
                const uint32 attempt = state.drainAttempts.fetch_add(1);
                return attempt < state.failedDrainSignals ? E_FAIL : S_OK;
            }
            if (step != state.step || state.injected.load())
            {
                return S_OK;
            }
            // Place an independent completion marker after the accepted work,
            // directly on its native queue. The marker bypasses injection.
            state.witnessResult.store(state.prefixQueue->Signal(state.prefixDone, 1));
            state.injected.store(true, std::memory_order_release);
            return E_FAIL;
        }
    };

    void ValidateRepairQueueFailure(RepairQueueSubmitMode mode, DX12QueueStep step,
                                    bool blockOlderFrame = false,
                                    uint32 failedDrainSignals = 0)
    {
        using namespace std::chrono_literals;
        RHIDeviceDesc desc;
        auto rhi = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
        RVX_GTEST_REQUIRE_GPU_DEVICE(rhi, RHIBackendType::DX12);
        auto* device = dynamic_cast<DX12Device*>(rhi.get());
        ASSERT_NE(device, nullptr);
        auto* native = device->GetD3DDevice();
        auto* copy = device->GetCopyQueue();
        auto* graphics = device->GetGraphicsQueue();
        ASSERT_NE(native, nullptr);
        ASSERT_NE(copy, nullptr);
        ASSERT_NE(graphics, nullptr);
        ASSERT_NE(copy, graphics);

        const bool hasTail = mode != RepairQueueSubmitMode::Single;
        const bool dependencyFailure = step == DX12QueueStep::DependencyWait ||
                                       step == DX12QueueStep::DependencySignal;
        auto* prefixQueue = hasTail ? copy : graphics;
        auto* witnessQueue = hasTail && dependencyFailure ? copy : graphics;
        RepairQueueCopy prefix;
        RepairQueueCopy tail;
        RepairQueueCopy rejected;
        RepairQueueCopy older;
        ASSERT_TRUE(prefix.Initialize(*device, hasTail ? RHICommandQueueType::Copy
                                                       : RHICommandQueueType::Graphics));
        ASSERT_TRUE(rejected.Initialize(*device, RHICommandQueueType::Graphics));
        std::vector<RepairQueueCopy*> copies{&prefix, &rejected};
        if (hasTail)
        {
            ASSERT_TRUE(tail.Initialize(*device, RHICommandQueueType::Graphics));
            copies.push_back(&tail);
        }
        if (blockOlderFrame)
        {
            ASSERT_TRUE(older.Initialize(*device, RHICommandQueueType::Copy));
            copies.push_back(&older);
        }
        ASSERT_TRUE(PrimeRepairQueueCopies(*device, copies));

        ComPtr<ID3D12Fence> prefixDone;
        ComPtr<ID3D12Fence> oldDone;
        ComPtr<ID3D12Fence> cleanupCopy;
        ComPtr<ID3D12Fence> cleanupGraphics;
        ASSERT_TRUE(SUCCEEDED(native->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                 IID_PPV_ARGS(&prefixDone))));
        ASSERT_TRUE(SUCCEEDED(native->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                 IID_PPV_ARGS(&oldDone))));
        ASSERT_TRUE(SUCCEEDED(native->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                 IID_PPV_ARGS(&cleanupCopy))));
        ASSERT_TRUE(SUCCEEDED(native->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                                 IID_PPV_ARGS(&cleanupGraphics))));
        auto terminal = rhi->CreateFence(0);
        ASSERT_NE(terminal.Get(), nullptr);

        RHIQueueSubmissionPlan plan;
        std::array<RHICommandContext*, 2> batch{prefix.context.Get(), tail.context.Get()};
        if (mode == RepairQueueSubmitMode::Plan)
        {
            plan.batches = {
                {RHICommandQueueType::Copy, {batch[0]}, {}},
                {RHICommandQueueType::Graphics, {batch[1]}, {0}},
            };
            plan.terminalGraphicsBatchIndex = 1;
            ASSERT_TRUE(ValidateRHIQueueSubmissionPlan(plan));

            // A malformed join must be rejected without executing even the
            // first list, changing the terminal fence, or poisoning the device.
            auto invalid = plan;
            invalid.batches.back().prerequisiteBatchIndices.clear();
            ASSERT_FALSE(ValidateRHIQueueSubmissionPlan(invalid));
            ASSERT_EQ(rhi->SubmitQueuePlan(invalid, terminal.Get()), 0u);
            rhi->WaitIdle();
            ASSERT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
            ASSERT_EQ(terminal->GetCompletedValue(), 0u);
            ASSERT_EQ(prefix.ReadMarker(), RepairQueueInitialMarker);
            ASSERT_EQ(tail.ReadMarker(), RepairQueueInitialMarker);
        }

        RepairQueueBlocker heldPrefix;
        RepairQueueBlocker heldOlder;
        ASSERT_TRUE(heldPrefix.Enqueue(*native, *prefixQueue));
        if (blockOlderFrame)
        {
            ASSERT_TRUE(heldOlder.Enqueue(*native, *copy));
            // Establish an older frame on a different queue. Its native list
            // and resource references outlive the failing submission.
            ID3D12CommandList* lists[] = {older.GetList()};
            copy->ExecuteCommandLists(1, lists);
            ASSERT_TRUE(SUCCEEDED(copy->Signal(oldDone.Get(), 1)));
        }

        RepairQueueFault fault;
        fault.step = step;
        fault.failedDrainSignals = failedDrainSignals;
        fault.prefixQueue = witnessQueue;
        fault.prefixDone = prefixDone.Get();
        std::atomic<uint32> removalNotices{0};
        device->SetDeviceLostCallback([&](HRESULT) { ++removalNotices; });
        device->SetQueueStepHookForTesting(&fault, &RepairQueueFault::Hook);

        struct Result
        {
            uint64 submission = 0;
            uint64 prefixAtReturn = 0;
            uint64 olderAtReturn = 0;
        };
        auto submitted = std::async(std::launch::async, [&]
        {
            uint64 value = 0;
            switch (mode)
            {
                case RepairQueueSubmitMode::Single:
                    value = rhi->SubmitCommandContext(prefix.context.Get(), terminal.Get());
                    break;
                case RepairQueueSubmitMode::Array:
                    value = rhi->SubmitCommandContexts(batch, terminal.Get());
                    break;
                case RepairQueueSubmitMode::Plan:
                    value = rhi->SubmitQueuePlan(plan, terminal.Get());
                    break;
            }
            return Result{value, prefixDone->GetCompletedValue(), oldDone->GetCompletedValue()};
        });
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!fault.injected.load(std::memory_order_acquire) &&
               std::chrono::steady_clock::now() < deadline &&
               submitted.wait_for(1ms) != std::future_status::ready)
        {
        }
        EXPECT_TRUE(fault.injected.load(std::memory_order_acquire));
        EXPECT_EQ(fault.witnessResult.load(), S_OK);
        EXPECT_EQ(prefixDone->GetCompletedValue(), 0u);
        EXPECT_EQ(submitted.wait_for(100ms), std::future_status::timeout);
        EXPECT_EQ(device->GetDeviceRemovedReason(), S_OK);
        EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);

        // Release CPU gates on every assertion path. Even the old early
        // return can then finish with the test-owned copies still alive.
        EXPECT_TRUE(SUCCEEDED(heldPrefix.Open()));
        if (blockOlderFrame)
        {
            EXPECT_TRUE(WaitForRepairQueueFence(*prefixDone.Get()));
            EXPECT_EQ(oldDone->GetCompletedValue(), 0u);
            EXPECT_EQ(submitted.wait_for(100ms), std::future_status::timeout);
            EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
        }
        EXPECT_TRUE(SUCCEEDED(heldOlder.Open()));
        EXPECT_EQ(submitted.wait_for(5s), std::future_status::ready);
        const Result result = submitted.get();
        device->SetQueueStepHookForTesting(nullptr, nullptr);
        device->SetDeviceLostCallback({});
        EXPECT_EQ(removalNotices.load(), 0u);
        EXPECT_FALSE(device->IsDeviceLost());

        EXPECT_EQ(result.submission, 0u);
        EXPECT_EQ(result.prefixAtReturn, 1u);
        if (blockOlderFrame)
        {
            EXPECT_EQ(result.olderAtReturn, 1u);
        }
        EXPECT_EQ(device->GetDeviceRemovedReason(), S_OK);
        EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::FatalError);
        const RHIDeviceFault observed = device->GetLastDeviceFault();
        EXPECT_EQ(observed.operation, RHIDeviceFaultOperation::CommandSubmission);
        EXPECT_EQ(observed.nativeError, static_cast<uint32>(E_FAIL));
        EXPECT_EQ(observed.sequence, 1u);
        if (step != DX12QueueStep::AllocatorSignal)
        {
            EXPECT_EQ(terminal->GetCompletedValue(), 0u);
        }
        if (failedDrainSignals != 0)
        {
            EXPECT_GT(fault.drainAttempts.load(), failedDrainSignals);
        }
        EXPECT_EQ(rhi->SubmitCommandContext(rejected.context.Get(), terminal.Get()), 0u);

        // Independently retire test-owned resources in the early-return
        // control. RHI WaitIdle may short-circuit after a reported loss.
        const HRESULT copyCleanup = copy->Signal(cleanupCopy.Get(), 1);
        const HRESULT graphicsCleanup = graphics->Signal(cleanupGraphics.Get(), 1);
        ASSERT_TRUE(SUCCEEDED(copyCleanup));
        ASSERT_TRUE(SUCCEEDED(graphicsCleanup));
        ASSERT_TRUE(WaitForRepairQueueFence(*cleanupCopy.Get()));
        ASSERT_TRUE(WaitForRepairQueueFence(*cleanupGraphics.Get()));
        EXPECT_EQ(prefix.ReadMarker(), RepairQueueExecutedMarker);
        EXPECT_EQ(rejected.ReadMarker(), RepairQueueInitialMarker);
        if (hasTail)
        {
            EXPECT_EQ(tail.ReadMarker(), dependencyFailure ? RepairQueueInitialMarker
                                                          : RepairQueueExecutedMarker);
        }
        if (blockOlderFrame)
        {
            EXPECT_EQ(older.ReadMarker(), RepairQueueExecutedMarker);
        }
    }
}

TEST(DX12Validation, RepairQueuePlanWaitFailureStillRetiresCopyPrefix)
{
    ValidateRepairQueueFailure(RepairQueueSubmitMode::Plan, DX12QueueStep::DependencyWait);
}

TEST(DX12Validation, RepairQueuePlanPrefixSignalFailureStillRetiresCopyPrefix)
{
    ValidateRepairQueueFailure(RepairQueueSubmitMode::Plan, DX12QueueStep::DependencySignal);
}

TEST(DX12Validation, RepairQueueArrayTerminalSignalFailureDrainsAllAcceptedLists)
{
    ValidateRepairQueueFailure(RepairQueueSubmitMode::Array, DX12QueueStep::TerminalSignal);
}

TEST(DX12Validation, RepairQueueSingleTerminalSignalFailureAlsoDrainsAnOlderFrame)
{
    ValidateRepairQueueFailure(RepairQueueSubmitMode::Single, DX12QueueStep::TerminalSignal, true);
}

TEST(DX12Validation, RepairQueuePlanTerminalSignalFailureDrainsBothQueues)
{
    ValidateRepairQueueFailure(RepairQueueSubmitMode::Plan, DX12QueueStep::TerminalSignal);
}

TEST(DX12Validation, RepairQueueArrayWaitFailureDrainsOnlyExecutedPrefix)
{
    ValidateRepairQueueFailure(RepairQueueSubmitMode::Array, DX12QueueStep::DependencyWait);
}

TEST(DX12Validation, RepairQueuePlanAllocatorFailureRetainsExecutedWork)
{
    ValidateRepairQueueFailure(RepairQueueSubmitMode::Plan, DX12QueueStep::AllocatorSignal);
}

TEST(DX12Validation, RepairQueueAllocatorSignalFailureRetriesFailedDrainSignal)
{
    ValidateRepairQueueFailure(RepairQueueSubmitMode::Single, DX12QueueStep::AllocatorSignal, false, 2u);
}

namespace
{
    struct RepairRetirementState
    {
        ComPtr<ID3D12Fence> done;
        uint32 destroyed = 0;
        uint64 completedAtRelease = 0;
    };

    class RepairRetirementOwner final : public RefCounted
    {
    public:
        RepairRetirementOwner(RHIBufferRef payload, std::shared_ptr<RepairRetirementState> state)
            : m_payload(std::move(payload)), m_state(std::move(state))
        {
        }

        ~RepairRetirementOwner() override
        {
            m_state->completedAtRelease = m_state->done->GetCompletedValue();
            ++m_state->destroyed;
        }

    private:
        RHIBufferRef m_payload;
        std::shared_ptr<RepairRetirementState> m_state;
    };
}

TEST(DX12Validation, RepairQueueRetainsProductionAllocatorsAndRenderRetirement)
{
    using namespace std::chrono_literals;
    RHIDeviceDesc desc;
    desc.enableDebugLayer = true;
    auto rhi = RVX::Test::CreateNativeValidationDevice(RHIBackendType::DX12, desc);
    RVX_GTEST_REQUIRE_GPU_DEVICE(rhi, RHIBackendType::DX12);
    auto* device = static_cast<DX12Device*>(rhi.get());
    auto* native = device->GetD3DDevice();
    auto* graphics = device->GetGraphicsQueue();
    auto* copy = device->GetCopyQueue();
    ASSERT_TRUE(native && graphics && copy && copy != graphics);
    ComPtr<ID3D12InfoQueue> messages;
    ASSERT_TRUE(SUCCEEDED(native->QueryInterface(IID_PPV_ARGS(&messages))));
    messages->ClearStoredMessages();

    RenderSubmissionTracker tracker;
    ASSERT_TRUE(tracker.Initialize(device));
    RenderRetirementQueue retirement;
    ASSERT_TRUE(retirement.Initialize(&tracker));
    auto state = std::make_shared<RepairRetirementState>();
    ComPtr<ID3D12Fence> failureDone;
    ASSERT_TRUE(SUCCEEDED(native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->done))));
    ASSERT_TRUE(SUCCEEDED(native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&failureDone))));
    auto terminal = device->CreateFence(0);
    auto lateSignal = device->CreateFence(0);
    ASSERT_TRUE(terminal && lateSignal);

    // Both command lists are recorded on their production context allocators.
    // No external allocator or extra reference protects either submission.
    RepairQueueCopy earlier;
    RepairQueueCopy failing;
    ASSERT_TRUE(earlier.Initialize(*device, RHICommandQueueType::Copy, true));
    ASSERT_TRUE(failing.Initialize(*device, RHICommandQueueType::Graphics, true));
    ASSERT_FALSE(earlier.allocator || failing.allocator);
    RepairQueueBlocker heldCopy;
    RepairQueueBlocker heldGraphics;
    ASSERT_TRUE(heldCopy.Enqueue(*native, *copy));
    ASSERT_TRUE(heldGraphics.Enqueue(*native, *graphics));
    const auto point = tracker.Submit(earlier.context.Get());
    ASSERT_NE(point.value, 0u);
    ASSERT_TRUE(SUCCEEDED(copy->Signal(state->done.Get(), 1)));
    RenderRetirementEntry entry;
    ASSERT_TRUE(InsertGPUCompletionPoint(entry.completion, point));
    entry.object = Ref<RefCounted>(new RepairRetirementOwner(std::move(earlier.upload), state));
    ASSERT_TRUE(retirement.Enqueue(std::move(entry)));
    EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Pending);

    RepairQueueFault fault;
    fault.step = DX12QueueStep::AllocatorSignal;
    fault.prefixQueue = graphics;
    fault.prefixDone = failureDone.Get();
    device->SetQueueStepHookForTesting(&fault, &RepairQueueFault::Hook);
    auto result = std::async(std::launch::async, [&] {
        return device->SubmitCommandContext(failing.context.Get(), terminal.Get());
    });
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!fault.drainAttempts.load() && std::chrono::steady_clock::now() < deadline &&
           result.wait_for(1ms) != std::future_status::ready)
    {
    }
    EXPECT_TRUE(fault.injected.load());
    EXPECT_GT(fault.drainAttempts.load(), 0u);
    const auto first = device->GetFirstQueueFailure();
    EXPECT_EQ(first.reason, E_FAIL);
    EXPECT_EQ(first.operation, RHIDeviceFaultOperation::CommandSubmission);
    auto late = std::async(std::launch::async, [&] {
        lateSignal->SignalOnQueue(23, RHICommandQueueType::Graphics);
    });
    EXPECT_EQ(result.wait_for(50ms), std::future_status::timeout);
    EXPECT_EQ(late.wait_for(20ms), std::future_status::timeout);
    EXPECT_TRUE(SUCCEEDED(heldGraphics.Open()));
    EXPECT_TRUE(WaitForRepairQueueFence(*failureDone.Get()));
    EXPECT_EQ(result.wait_for(50ms), std::future_status::timeout);
    EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::Ready);
    EXPECT_EQ(state->done->GetCompletedValue(), 0u);
    EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Pending);
    EXPECT_EQ(state->destroyed, 0u);
    EXPECT_TRUE(SUCCEEDED(heldCopy.Open()));
    EXPECT_EQ(result.get(), 0u);
    late.get();
    device->SetQueueStepHookForTesting(nullptr, nullptr);
    EXPECT_EQ(device->QueryRuntimeStatus(), RHIDeviceRuntimeStatus::FatalError);
    EXPECT_EQ(state->done->GetCompletedValue(), 1u);
    EXPECT_EQ(retirement.Poll(), GPUCompletionStatus::Lost);
    EXPECT_EQ(state->destroyed, 0u);
    EXPECT_EQ(retirement.ForceDeviceLostTeardown(), GPUCompletionStatus::Lost);
    EXPECT_EQ(state->destroyed, 1u);
    EXPECT_EQ(state->completedAtRelease, 1u);
    EXPECT_EQ(earlier.ReadMarker(), RepairQueueExecutedMarker);
    EXPECT_EQ(failing.ReadMarker(), RepairQueueExecutedMarker);
    lateSignal->Signal(24);
    failing.context->SignalFence(lateSignal.Get(), 25);
    // The independent native marker must overtake no pending RHI signal.
    ComPtr<ID3D12Fence> verification;
    ASSERT_TRUE(SUCCEEDED(native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&verification))));
    ASSERT_TRUE(SUCCEEDED(graphics->Signal(verification.Get(), 1)));
    ASSERT_TRUE(WaitForRepairQueueFence(*verification.Get()));
    EXPECT_EQ(lateSignal->GetCompletedValue(), 0u);
    tracker.Shutdown();
    const auto diagnostics = device->GetNativeValidationDiagnostics();
    ASSERT_TRUE(diagnostics.enabled && diagnostics.available && diagnostics.readComplete);
    EXPECT_EQ(diagnostics.corruptionCount, 0u);
    EXPECT_EQ(diagnostics.errorCount, 0u);
    EXPECT_EQ(diagnostics.warningCount, 0u);
}
