#include "Core/Job/JobGraph.h"
#include "Core/Job/JobSystem.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace RVX;

namespace
{
    class ScopedJobSystemShutdown
    {
    public:
        ScopedJobSystemShutdown()
        {
            JobSystem::Get().Shutdown();
        }

        ~ScopedJobSystemShutdown()
        {
            JobSystem::Get().Shutdown();
        }
    };
} // namespace

TEST(JobGraphValidation, JobHandleTracksCategoryAndTimeoutWait)
{
    ScopedJobSystemShutdown shutdown;
    JobSystem::Get().Initialize(1);

    std::promise<void> releasePromise;
    std::shared_future<void> releaseFuture = releasePromise.get_future().share();

    JobSubmissionDesc desc;
    desc.category = "Resource.Load";
    desc.priority = JobPriority::High;

    JobHandle handle = JobSystem::Get().Submit([releaseFuture]() {
        releaseFuture.wait();
    }, desc);

    EXPECT_EQ(handle.GetCategory(), "Resource.Load");
    EXPECT_EQ(handle.GetPriority(), JobPriority::High);
    EXPECT_FALSE(handle.WaitFor(5));

    releasePromise.set_value();
    EXPECT_TRUE(handle.WaitFor(1000));
    EXPECT_TRUE(handle.IsComplete());
}

TEST(JobGraphValidation, MainThreadCompletionRunsOnlyWhenPumped)
{
    ScopedJobSystemShutdown shutdown;
    JobSystem::Get().Initialize(1);

    const std::thread::id pumpThreadId = std::this_thread::get_id();
    std::thread::id callbackThreadId;
    std::atomic<bool> jobRan{false};
    bool callbackCalled = false;

    JobSubmissionDesc desc;
    desc.category = "Resource.Load";
    desc.completionDispatch = JobCompletionDispatch::MainThread;
    desc.continuation = [&]() {
        callbackThreadId = std::this_thread::get_id();
        callbackCalled = true;
    };

    JobHandle handle = JobSystem::Get().Submit([&jobRan]() {
        jobRan.store(true, std::memory_order_release);
    }, desc);

    handle.Wait();
    EXPECT_TRUE(jobRan.load(std::memory_order_acquire));
    EXPECT_FALSE(callbackCalled);
    EXPECT_EQ(JobSystem::Get().GetPendingMainThreadCompletionCount(), 1u);

    EXPECT_EQ(JobSystem::Get().ProcessMainThreadCompletions(), 1u);
    EXPECT_TRUE(callbackCalled);
    EXPECT_EQ(callbackThreadId, pumpThreadId);
    EXPECT_EQ(JobSystem::Get().GetPendingMainThreadCompletionCount(), 0u);
}

TEST(JobGraphValidation, ResultJobQueuesMainThreadContinuationAfterResultReady)
{
    ScopedJobSystemShutdown shutdown;
    JobSystem::Get().Initialize(1);

    bool continuationCalled = false;

    JobSubmissionDesc desc;
    desc.category = "Resource.Load";
    desc.completionDispatch = JobCompletionDispatch::MainThread;
    desc.continuation = [&continuationCalled]() {
        continuationCalled = true;
    };

    std::future<int> future = JobSystem::Get().SubmitWithResult([]() {
        return 42;
    }, desc);

    ASSERT_EQ(future.wait_for(std::chrono::seconds(1)), std::future_status::ready);
    EXPECT_EQ(future.get(), 42);
    EXPECT_FALSE(continuationCalled);

    EXPECT_EQ(JobSystem::Get().ProcessMainThreadCompletions(), 1u);
    EXPECT_TRUE(continuationCalled);
}

TEST(JobGraphValidation, R09ParallelForPropagatesFailureInlineAndOnWorkers)
{
    for (size_t workers : {0u, 1u, 3u})
    {
        SCOPED_TRACE(workers);
        auto work = [](size_t index) {
            if (index == 0)
            {
                throw std::runtime_error("first batch failed");
            }
        };
        ScopedJobSystemShutdown shutdown;
        auto& jobs = JobSystem::Get();
        if (workers != 0)
        {
            jobs.Initialize(workers);
        }
        EXPECT_THROW(jobs.ParallelFor(0, 4, work, 2), std::runtime_error);
    }
}

TEST(JobGraphValidation, R09ParallelForDrainsAllBatchesBeforeRethrowingInBatchOrder)
{
    for (size_t workers : {1u, 3u})
    {
        SCOPED_TRACE(workers);
        std::atomic<size_t> finished{0};
        auto work = [&finished](size_t index) {
            if (index == 0)
            {
                throw std::logic_error("first batch failed");
            }
            if (index == 1)
            {
                throw std::runtime_error("second batch failed");
            }
            ++finished;
        };
        // Keep the borrowed callable alive through shutdown even if a broken join returns early.
        ScopedJobSystemShutdown shutdown;
        auto& jobs = JobSystem::Get();
        jobs.Initialize(workers);
        constexpr size_t RVX_BATCH_COUNT = 64;
        try
        {
            jobs.ParallelFor(0, RVX_BATCH_COUNT, work, 1);
            ADD_FAILURE() << "ParallelFor swallowed both batch failures";
        }
        catch (const std::logic_error& error)
        {
            EXPECT_EQ(finished.load(), RVX_BATCH_COUNT - 2);
            EXPECT_STREQ(error.what(), "first batch failed");
        }
    }
}

TEST(JobGraphValidation, R09ParallelForRunsNestedBatchesOnCallingWorker)
{
    ScopedJobSystemShutdown shutdown;
    auto& jobs = JobSystem::Get();
    // Leave a spare worker so a regression that queues nested work fails without deadlocking.
    jobs.Initialize(2);
    auto outer = jobs.SubmitWithResult([&jobs]() {
        const auto caller = std::this_thread::get_id();
        std::atomic<size_t> localCalls{0};
        jobs.ParallelFor(0, 4, [&](size_t) {
            if (std::this_thread::get_id() == caller)
            {
                ++localCalls;
            }
        }, 1);
        return localCalls.load();
    });
    EXPECT_EQ(outer.get(), 4u);
}

TEST(JobGraphValidation, R09ParallelForClampsLastBatchNearIndexLimit)
{
    ScopedJobSystemShutdown shutdown;
    auto& jobs = JobSystem::Get();
    jobs.Initialize(1);
    constexpr size_t RVX_END = std::numeric_limits<size_t>::max();
    std::vector<size_t> visited;
    jobs.ParallelFor(RVX_END - 2, RVX_END, [&](size_t index) { visited.push_back(index); }, RVX_END);
    EXPECT_EQ(visited, (std::vector<size_t>{RVX_END - 2, RVX_END - 1}));
}

TEST(JobGraphValidation, R09GraphFailureCancelsDescendantsAndDrainsIndependentBranch)
{
    for (size_t workers : {0u, 1u, 3u})
    {
        SCOPED_TRACE(workers);
        ScopedJobSystemShutdown shutdown;
        auto& jobs = JobSystem::Get();
        if (workers != 0)
        {
            jobs.Initialize(workers);
        }

        std::atomic<size_t> dependentCalls{0};
        std::atomic<size_t> independentCalls{0};
        JobGraph graph;
        auto failed = graph.AddJob("Failed", []() { throw std::runtime_error("node failed"); });
        auto child = graph.AddJob("Child", [&]() { ++dependentCalls; });
        auto independent = graph.AddJob("Independent", [&]() { ++independentCalls; });
        auto join = graph.AddJob("Join", [&]() { ++dependentCalls; });
        child->DependsOn(failed);
        join->DependsOn(child);
        join->DependsOn(independent);

        EXPECT_NO_THROW(graph.Execute());
        // A missing failure transition must fail the assertion instead of hanging in Wait().
        jobs.WaitAllPending();
        EXPECT_TRUE(graph.IsComplete());
        if (graph.IsComplete())
        {
            EXPECT_THROW(graph.Wait(), std::runtime_error);
        }
        EXPECT_EQ(dependentCalls.load(), 0u);
        EXPECT_EQ(independentCalls.load(), 1u);
        EXPECT_EQ(failed->GetStatus(), JobNodeStatus::Failed);
        EXPECT_EQ(child->GetStatus(), JobNodeStatus::Cancelled);
        EXPECT_EQ(join->GetStatus(), JobNodeStatus::Cancelled);
        EXPECT_EQ(independent->GetStatus(), JobNodeStatus::Succeeded);
        EXPECT_EQ(graph.GetCompletedJobCount(), 4u);
    }
}

TEST(JobGraphValidation, R09GraphReportsFirstFailureInNodeOrderAndClearsOnReuse)
{
    ScopedJobSystemShutdown shutdown;
    auto& jobs = JobSystem::Get();
    jobs.Initialize(2);
    JobGraph graph;
    auto first = graph.AddJob("First", []() { throw std::logic_error("first"); });
    auto second = graph.AddJob("Second", []() { throw std::runtime_error("second"); });
    auto prerequisite = graph.AddJob("Prerequisite", []() {});
    first->DependsOn(prerequisite);
    graph.Execute();
    jobs.WaitAllPending();
    ASSERT_TRUE(graph.IsComplete());
    EXPECT_THROW(graph.Wait(), std::logic_error);
    EXPECT_THROW(graph.Wait(), std::logic_error);
    EXPECT_EQ(second->GetStatus(), JobNodeStatus::Failed);

    first->SetWork([]() {});
    graph.Execute();
    jobs.WaitAllPending();
    ASSERT_TRUE(graph.IsComplete());
    EXPECT_THROW(graph.Wait(), std::runtime_error);
    EXPECT_EQ(first->GetStatus(), JobNodeStatus::Succeeded);

    graph.Reset();
    EXPECT_EQ(graph.GetCompletedJobCount(), 0u);
    EXPECT_EQ(second->GetStatus(), JobNodeStatus::Pending);
    second->SetWork([]() {});
    graph.Execute();
    jobs.WaitAllPending();
    ASSERT_TRUE(graph.IsComplete());
    EXPECT_NO_THROW(graph.Wait());
}

TEST(JobGraphValidation, R09LifetimeSharedNodeRetainsEachGraphsResultAcrossReuse)
{
    for (size_t workers : {0u, 1u, 3u})
    {
        SCOPED_TRACE(workers);
        ScopedJobSystemShutdown shutdown;
        auto& jobs = JobSystem::Get();
        if (workers != 0)
            jobs.Initialize(workers);

        JobGraph first;
        JobGraph second;
        auto shared = first.AddJob("Shared", []() { throw std::runtime_error("first run"); });
        second.AddJob(shared);
        first.Execute();
        jobs.WaitAllPending();
        ASSERT_TRUE(first.IsComplete());
        EXPECT_THROW(first.Wait(), std::runtime_error);

        // The node is reused only after the previous graph is completely idle.
        shared->SetWork([]() {});
        second.Execute();
        jobs.WaitAllPending();
        ASSERT_TRUE(second.IsComplete());
        EXPECT_NO_THROW(second.Wait());
        EXPECT_THROW(first.Wait(), std::runtime_error);

        first.Execute();
        jobs.WaitAllPending();
        ASSERT_TRUE(first.IsComplete());
        EXPECT_NO_THROW(first.Wait());
        shared->SetWork([]() { throw std::logic_error("second graph rerun"); });
        second.Execute();
        jobs.WaitAllPending();
        ASSERT_TRUE(second.IsComplete());
        EXPECT_THROW(second.Wait(), std::logic_error);
        EXPECT_NO_THROW(first.Wait());
        first.Reset();
        EXPECT_THROW(second.Wait(), std::logic_error);
    }
}

TEST(JobGraphValidation, R09LifetimeRejectsSimultaneousNodeUseAndRollsBackClaims)
{
    ScopedJobSystemShutdown shutdown;
    auto& jobs = JobSystem::Get();
    jobs.Initialize(1);
    std::promise<void> release;
    auto gate = release.get_future().share();
    JobGraph first;
    JobGraph second;
    auto shared = first.AddJob("Shared", [gate]() {
        if (gate.wait_for(std::chrono::seconds(2)) != std::future_status::ready)
            throw std::runtime_error("test gate expired");
    });
    auto other = second.AddJob("Other", []() {});
    second.AddJob(shared);
    first.Execute();
    EXPECT_THROW(second.Execute(), std::logic_error);
    EXPECT_THROW(second.Reset(), std::logic_error);
    release.set_value();
    EXPECT_NO_THROW(first.Wait());
    EXPECT_NO_THROW(second.Execute());
    EXPECT_NO_THROW(second.Wait());
    EXPECT_EQ(other->GetStatus(), JobNodeStatus::Succeeded);
}

TEST(JobGraphValidation, R09LifetimeRejectsInvalidTopologyBeforeDispatch)
{
    ScopedJobSystemShutdown shutdown;
    JobGraph graph;
    int calls = 0;
    auto child = graph.AddJob("Child", [&]() { ++calls; });
    auto parent = JobNode::Create("Parent");
    child->DependsOn(parent);
    EXPECT_FALSE(graph.Validate());
    EXPECT_THROW(graph.Execute(), std::invalid_argument);
    graph.AddJob(parent);
    EXPECT_TRUE(graph.Validate());
    graph.AddJob(child);
    EXPECT_FALSE(graph.Validate());
    EXPECT_THROW(graph.Execute(), std::invalid_argument);
    EXPECT_EQ(calls, 0);
}

#if GTEST_HAS_DEATH_TEST
TEST(JobGraphValidation, R09LifetimeLastGraphOwnerCanReleaseOnItsOnlyWorker)
{
    // A broken destructor can block the only worker. Bound the wait in a child
    // process and bypass singleton shutdown on failure so the parent stays usable.
    EXPECT_EXIT(
        {
            auto& jobs = JobSystem::Get();
            jobs.Initialize(1);
            std::promise<std::unique_ptr<JobGraph>> transfer;
            std::promise<void> started;
            std::promise<void> completed;
            auto startedFuture = started.get_future();
            auto completedFuture = completed.get_future();
            auto owner = jobs.SubmitWithResult([&]() {
                started.set_value();
                auto graph = transfer.get_future().get();
                graph.reset();
            });
            if (startedFuture.wait_for(std::chrono::seconds(2)) != std::future_status::ready)
                std::_Exit(2);
            auto graph = std::make_unique<JobGraph>();
            graph->AddJob("Queued", [&]() { completed.set_value(); });
            graph->Execute();
            transfer.set_value(std::move(graph));
            if (owner.wait_for(std::chrono::seconds(2)) != std::future_status::ready)
                std::_Exit(3);
            owner.get();
            if (completedFuture.wait_for(std::chrono::seconds(2)) != std::future_status::ready)
                std::_Exit(4);
            jobs.Shutdown();
            std::_Exit(0);
        },
        ::testing::ExitedWithCode(0), "");
}
#endif

TEST(JobGraphValidation, R09GraphNestedExecutionFinishesInlineOnWorker)
{
    ScopedJobSystemShutdown shutdown;
    auto& jobs = JobSystem::Get();
    jobs.Initialize(2);
    auto result = jobs.SubmitWithResult([]() {
        JobGraph graph;
        auto previous = graph.AddJob("Root", []() {});
        for (size_t i = 0; i < 1024; ++i)
        {
            auto next = graph.AddJob("", []() {});
            next->DependsOn(previous);
            previous = next;
        }
        graph.Execute();
        const bool completedInline = graph.IsComplete();
        graph.Wait();
        return completedInline && previous->GetStatus() == JobNodeStatus::Succeeded;
    });
    EXPECT_TRUE(result.get());
}

TEST(JobGraphValidation, R09GraphWaitAloneSynchronizesFailureAndImmediateDestruction)
{
    ScopedJobSystemShutdown shutdown;
    JobSystem::Get().Initialize(3);
    for (size_t run = 0; run < 32; ++run)
    {
        std::atomic<size_t> completed{0};
        JobGraph graph;
        graph.AddJob("Failure", []() { throw std::runtime_error("failed"); });
        for (size_t i = 0; i < 16; ++i)
            graph.AddJob("", [&]() { ++completed; });
        graph.Execute();
        EXPECT_THROW(graph.Wait(), std::runtime_error);
        EXPECT_EQ(completed.load(), 16u);
    }
}

TEST(JobGraphValidation, ExecuteRunsDependencyChainWhenJobSystemFallsBackInline)
{
    ScopedJobSystemShutdown shutdown;

    JobGraph graph;
    std::vector<int> order;

    auto load = graph.AddJob("Load", [&order]() { order.push_back(1); });
    auto build = graph.AddJob("Build", [&order]() { order.push_back(2); });
    auto publish = graph.AddJob("Publish", [&order]() { order.push_back(3); });

    build->DependsOn(load);
    publish->DependsOn(build);

    graph.Execute();
    graph.Wait();

    EXPECT_TRUE(graph.IsComplete());
    EXPECT_EQ(3u, graph.GetCompletedJobCount());
    EXPECT_EQ((std::vector<int>{1, 2, 3}), order);
}

TEST(JobGraphValidation, WaitReturnsAfterWorkerJobSignalsCompletion)
{
    ScopedJobSystemShutdown shutdown;
    JobSystem::Get().Initialize(1);

    JobGraph graph;
    std::atomic<bool> finished{false};

    graph.AddJob("Delayed", [&finished]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        finished.store(true);
    });

    graph.Execute();
    graph.Wait();

    EXPECT_TRUE(finished.load());
    EXPECT_TRUE(graph.IsComplete());
}

TEST(JobGraphValidation, WorkerExecutionPreservesDependencyOrder)
{
    ScopedJobSystemShutdown shutdown;
    JobSystem::Get().Initialize(2);

    JobGraph graph;
    std::mutex orderMutex;
    std::vector<int> order;

    auto record = [&orderMutex, &order](int value) {
        std::lock_guard<std::mutex> lock(orderMutex);
        order.push_back(value);
    };

    auto prepare = graph.AddJob("Prepare", [&record]() { record(1); });
    auto upload = graph.AddJob("Upload", [&record]() { record(2); });
    auto publish = graph.AddJob("Publish", [&record]() { record(3); });

    upload->DependsOn(prepare);
    publish->DependsOn(upload);

    graph.Execute();
    graph.Wait();

    EXPECT_EQ((std::vector<int>{1, 2, 3}), order);
    EXPECT_EQ(3u, graph.GetCompletedJobCount());
}

TEST(JobGraphValidation, CompletedGraphCanExecuteAgainWithoutExplicitWait)
{
    ScopedJobSystemShutdown shutdown;

    JobGraph graph;
    int runCount = 0;
    graph.AddJob("Run", [&runCount]() { ++runCount; });

    graph.Execute();
    ASSERT_TRUE(graph.IsComplete());

    graph.Execute();
    graph.Wait();

    EXPECT_EQ(2, runCount);
    EXPECT_TRUE(graph.IsComplete());
}
