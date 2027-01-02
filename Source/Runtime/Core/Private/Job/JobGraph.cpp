/**
 * @file JobGraph.cpp
 * @brief JobGraph implementation
 */

#include "Core/Job/JobGraph.h"
#include <algorithm>
#include <condition_variable>
#include <stdexcept>
#include <thread>
#include <utility>

namespace RVX
{

// ============================================================================
// JobNode
// ============================================================================

JobNode::JobNode(const std::string& name)
    : m_name(name)
{
}

JobNode::JobNode(WorkFunction work, const std::string& name)
    : m_name(name)
    , m_work(std::move(work))
{
}

void JobNode::DependsOn(JobNode::Ptr dependency)
{
    if (!dependency) return;

    m_dependencies.push_back(dependency);
    dependency->m_successors.push_back(this);
}

void JobNode::DependsOn(const std::vector<JobNode::Ptr>& dependencies)
{
    for (const auto& dep : dependencies)
    {
        DependsOn(dep);
    }
}

void JobNode::Then(JobNode::Ptr successor)
{
    if (!successor) return;

    successor->m_dependencies.push_back(
        std::static_pointer_cast<JobNode>(shared_from_this()));
    m_successors.push_back(successor.get());
}

bool JobNode::IsReady() const
{
    return m_pendingDependencies.load() == 0 && GetStatus() == JobNodeStatus::Pending;
}

void JobNode::Reset()
{
    m_pendingDependencies.store(static_cast<int>(m_dependencies.size()));
    m_status.store(JobNodeStatus::Pending);
}

std::exception_ptr JobNode::Execute() noexcept
{
    try
    {
        if (m_work)
        {
            m_work();
        }
        return {};
    }
    catch (...)
    {
        return std::current_exception();
    }
}

// ============================================================================
// JobGraph
// ============================================================================

JobNode::Ptr JobGraph::AddJob(const std::string& name, JobNode::WorkFunction work)
{
    auto node = JobNode::Create(std::move(work), name);
    AddJob(node);
    return node;
}

void JobGraph::AddJob(JobNode::Ptr node)
{
    if (!node) return;

    m_jobs.push_back(node);
    if (!node->GetName().empty())
    {
        m_jobLookup[node->GetName()] = node;
    }
}

JobNode::Ptr JobGraph::FindJob(const std::string& name) const
{
    auto it = m_jobLookup.find(name);
    return (it != m_jobLookup.end()) ? it->second : nullptr;
}

// A graph publishes one run at a time. Workers and waiters retain that run directly.
// The graph mutex protects publication. A run never takes the graph mutex.
struct JobGraph::Run : std::enable_shared_from_this<Run>
{
    explicit Run(const std::vector<JobNode::Ptr>& jobs)
        : m_jobs(jobs), m_successors(jobs.size()), m_errors(jobs.size()), m_firstError(jobs.size())
    {
        // Validate with Kahn's algorithm before claiming nodes or submitting any work.
        // Rebuild edges from owning dependencies, not possibly stale successor pointers.
        std::unordered_map<JobNode*, size_t> indices;
        indices.reserve(jobs.size());
        m_ready.reserve(jobs.size());
        std::vector<size_t> pending(jobs.size());
        for (size_t i = 0; i < jobs.size(); ++i)
        {
            if (!indices.emplace(jobs[i].get(), i).second)
                throw std::invalid_argument("Duplicate node in JobGraph");
            pending[i] = jobs[i]->GetDependencies().size();
            if (pending[i] == 0)
                m_ready.push_back(i);
        }
        for (size_t i = 0; i < jobs.size(); ++i)
        {
            for (const auto& dependency : jobs[i]->GetDependencies())
            {
                auto it = indices.find(dependency.get());
                if (it == indices.end())
                    throw std::invalid_argument("Dependency outside JobGraph");
                m_successors[it->second].push_back(i);
            }
        }
        const size_t roots = m_ready.size();
        for (size_t i = 0; i < m_ready.size(); ++i)
        {
            for (size_t successor : m_successors[m_ready[i]])
            {
                if (--pending[successor] == 0)
                    m_ready.push_back(successor);
            }
        }
        if (m_ready.size() != jobs.size())
            throw std::invalid_argument("Cycle in JobGraph");
        m_ready.resize(roots);
    }

    bool IsComplete() const
    {
        std::lock_guard lock(m_mutex);
        return m_completedCount == m_jobs.size();
    }

    void Wait(bool destroying)
    {
        std::unique_lock lock(m_mutex);
        if (m_completedCount != m_jobs.size() &&
            (m_inlineExecutor == std::this_thread::get_id() || JobSystem::Get().IsCurrentThreadWorker()))
        {
            if (destroying)
                return;
            throw std::logic_error("A JobGraph executor cannot block on its own scheduler");
        }
        m_completion.wait(lock, [this]() { return m_completedCount == m_jobs.size(); });
        lock.unlock();
        if (!destroying && m_firstError < m_errors.size())
            std::rethrow_exception(m_errors[m_firstError]);
    }

    void Finish(size_t index, JobNodeStatus status, std::exception_ptr error = {})
    {
        // Retain errors until run destruction so no exception destructor runs under the lock.
        if (error)
        {
            m_errors[index] = std::move(error);
            m_firstError = std::min(m_firstError, index);
        }
        m_jobs[index]->m_status.store(status);
        ++m_completedCount;
        for (size_t successor : m_successors[index])
        {
            if (m_jobs[successor]->m_pendingDependencies.fetch_sub(1) == 1)
                m_ready.push_back(successor);
        }
    }

    void Schedule(std::unique_lock<std::mutex>& lock)
    {
        // Each node enters the reserved queue once. Inline work runs outside the lock.
        while (m_nextReady < m_ready.size())
        {
            const size_t index = m_ready[m_nextReady++];
            const auto& dependencies = m_jobs[index]->GetDependencies();
            if (std::any_of(dependencies.begin(), dependencies.end(), [](const auto& dependency) {
                    return dependency->GetStatus() != JobNodeStatus::Succeeded;
                }))
            {
                Finish(index, JobNodeStatus::Cancelled);
                continue;
            }

            m_jobs[index]->m_status.store(JobNodeStatus::Running);
            if (m_inlineExecutor != std::thread::id{})
            {
                lock.unlock();
                auto error = m_jobs[index]->Execute();
                lock.lock();
                Finish(index, error ? JobNodeStatus::Failed : JobNodeStatus::Succeeded, error);
                continue;
            }

            try
            {
                JobSystem::Get().SubmitWithResult([run = shared_from_this(), index]() {
                    auto error = run->m_jobs[index]->Execute();
                    std::unique_lock completionLock(run->m_mutex);
                    run->Finish(index, error ? JobNodeStatus::Failed : JobNodeStatus::Succeeded, error);
                    run->Schedule(completionLock);
                });
            }
            catch (...)
            {
                Finish(index, JobNodeStatus::Failed, std::current_exception());
            }
        }

        if (m_completedCount == m_jobs.size())
        {
            Release(m_jobs);
            m_completion.notify_all();
        }
    }

    const std::vector<JobNode::Ptr> m_jobs;
    std::vector<std::vector<size_t>> m_successors;
    std::vector<std::exception_ptr> m_errors;
    size_t m_firstError;
    std::vector<size_t> m_ready;
    size_t m_nextReady = 0;
    size_t m_completedCount = 0;
    std::thread::id m_inlineExecutor;
    mutable std::mutex m_mutex;
    std::condition_variable m_completion;
};

void JobGraph::ClaimAndReset(const std::vector<JobNode::Ptr>& jobs)
{
    // Never wait for a second graph. Roll back partial claims before touching status.
    for (size_t i = 0; i < jobs.size(); ++i)
    {
        if (jobs[i]->m_inUse.exchange(true))
        {
            for (size_t j = 0; j < i; ++j)
                jobs[j]->m_inUse.store(false);
            throw std::logic_error("JobNode already in use");
        }
    }
    for (const auto& job : jobs)
        job->Reset();
}

void JobGraph::Release(const std::vector<JobNode::Ptr>& jobs)
{
    for (const auto& job : jobs)
        job->m_inUse.store(false);
}

JobGraph::~JobGraph()
{
    if (m_run)
        m_run->Wait(true);
}

void JobGraph::Clear()
{
    std::unique_lock lock(m_mutex);
    if (m_run && !m_run->IsComplete())
        throw std::logic_error("Cannot clear a running JobGraph");

    auto previous = std::move(m_run);
    auto jobs = std::move(m_jobs);
    auto lookup = std::move(m_jobLookup);
    lock.unlock();
}

void JobGraph::Execute()
{
    std::unique_lock lock(m_mutex);
    if (m_jobs.empty() || (m_run && !m_run->IsComplete()))
        return;

    auto run = std::make_shared<Run>(m_jobs);
    auto& jobs = JobSystem::Get();
    if (jobs.GetWorkerCount() == 0 || jobs.IsCurrentThreadWorker())
        run->m_inlineExecutor = std::this_thread::get_id();
    ClaimAndReset(m_jobs);
    auto previous = std::exchange(m_run, run);
    lock.unlock();

    std::unique_lock runLock(run->m_mutex);
    run->Schedule(runLock);
}

void JobGraph::Wait()
{
    std::unique_lock lock(m_mutex);
    auto run = m_run;
    if (!run && !m_jobs.empty())
        throw std::logic_error("JobGraph has not been executed");
    lock.unlock();
    if (run)
        run->Wait(false);
}

bool JobGraph::IsComplete() const
{
    std::lock_guard lock(m_mutex);
    return m_jobs.empty() || (m_run && m_run->m_jobs.size() == m_jobs.size() && m_run->IsComplete());
}

void JobGraph::Reset()
{
    std::unique_lock lock(m_mutex);
    if (m_run && !m_run->IsComplete())
        throw std::logic_error("Cannot reset a running JobGraph");
    ClaimAndReset(m_jobs);
    Release(m_jobs);
    auto previous = std::move(m_run);
    lock.unlock();
}

bool JobGraph::Validate() const
{
    std::lock_guard lock(m_mutex);
    try
    {
        Run check(m_jobs);
        return true;
    }
    catch (const std::invalid_argument&)
    {
        return false;
    }
}

size_t JobGraph::GetCompletedJobCount() const
{
    std::lock_guard lock(m_mutex);
    if (!m_run)
        return 0;
    std::lock_guard runLock(m_run->m_mutex);
    return m_run->m_completedCount;
}

} // namespace RVX
