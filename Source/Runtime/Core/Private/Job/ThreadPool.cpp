/**
 * @file ThreadPool.cpp
 * @brief ThreadPool implementation
 */

#include "Core/Job/ThreadPool.h"

namespace RVX
{
namespace
{
    thread_local const ThreadPool* s_workerPool = nullptr;
}

bool ThreadPool::IsCurrentThreadWorker() const
{
    return s_workerPool == this;
}

ThreadPool::ThreadPool(size_t numThreads)
{
    if (numThreads == 0)
    {
        numThreads = std::thread::hardware_concurrency();
        if (numThreads == 0)
        {
            numThreads = 4;  // Fallback
        }
    }

    m_threads.reserve(numThreads);
    try
    {
        for (size_t i = 0; i < numThreads; ++i)
        {
            m_threads.emplace_back(&ThreadPool::WorkerLoop, this);
        }
    }
    catch (...)
    {
        StopAndJoin();
        throw;
    }
}

ThreadPool::~ThreadPool()
{
    StopAndJoin();
}

void ThreadPool::StopAndJoin()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopping = true;
    }

    m_condition.notify_all();

    for (auto& thread : m_threads)
    {
        if (thread.joinable())
        {
            thread.join();
        }
    }
}

void ThreadPool::SubmitDetached(std::function<void()> task)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping)
        {
            return;
        }
        m_tasks.emplace(Task{std::move(task), 0});
    }
    m_condition.notify_one();
}

void ThreadPool::WaitAll()
{
    if (IsCurrentThreadWorker())
    {
        throw std::logic_error("A worker cannot wait for its own pool to become idle");
    }
    std::unique_lock<std::mutex> lock(m_mutex);
    m_completionCondition.wait(lock, [this]() {
        return m_tasks.empty() && m_activeTasks == 0;
    });
}

size_t ThreadPool::GetPendingCount() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_tasks.size() + m_activeTasks;
}

void ThreadPool::WorkerLoop()
{
    s_workerPool = this;
    while (true)
    {
        Task taskWrapper;

        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_condition.wait(lock, [this]() {
                return m_stopping || !m_tasks.empty();
            });

            if (m_stopping && m_tasks.empty())
            {
                s_workerPool = nullptr;
                return;
            }

            // priority_queue uses top() instead of front()
            taskWrapper = std::move(const_cast<Task&>(m_tasks.top()));
            m_tasks.pop();
            ++m_activeTasks;
        }

        // Execute the task
        if (taskWrapper.func)
        {
            taskWrapper.func();
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            --m_activeTasks;
        }
        m_completionCondition.notify_all();
    }
}

} // namespace RVX
