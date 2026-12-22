/**
 * @file JobGraph.h
 * @brief Job dependency graph for complex task scheduling
 * 
 * Provides a dependency-based job scheduling system where jobs
 * can declare dependencies on other jobs.
 */

#pragma once

#include "Core/Job/JobSystem.h"
#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace RVX
{
    class JobGraph;

    enum class JobNodeStatus : uint8
    {
        Pending,
        Running,
        Succeeded,
        Failed,
        Cancelled
    };

    /**
     * @brief A node in the job dependency graph
     */
    class JobNode : public std::enable_shared_from_this<JobNode>
    {
    public:
        using Ptr = std::shared_ptr<JobNode>;
        using WorkFunction = std::function<void()>;

        // =========================================================================
        // Construction
        // =========================================================================

        JobNode() = default;
        explicit JobNode(const std::string& name);
        explicit JobNode(WorkFunction work, const std::string& name = "");

        static Ptr Create(const std::string& name = "")
        {
            return std::make_shared<JobNode>(name);
        }

        static Ptr Create(WorkFunction work, const std::string& name = "")
        {
            return std::make_shared<JobNode>(std::move(work), name);
        }

        // =========================================================================
        // Configuration
        // =========================================================================

        /// Set the work function
        void SetWork(WorkFunction work) { m_work = std::move(work); }

        /// Get the name
        const std::string& GetName() const { return m_name; }

        /// Set priority
        void SetPriority(JobPriority priority) { m_priority = priority; }
        JobPriority GetPriority() const { return m_priority; }

        // =========================================================================
        // Dependencies
        // =========================================================================

        /**
         * @brief Add a dependency (this job runs after the dependency)
         */
        void DependsOn(JobNode::Ptr dependency);

        /**
         * @brief Add multiple dependencies
         */
        void DependsOn(const std::vector<JobNode::Ptr>& dependencies);

        /**
         * @brief Make another job depend on this one
         */
        void Then(JobNode::Ptr successor);

        /**
         * @brief Get all dependencies
         */
        const std::vector<JobNode::Ptr>& GetDependencies() const { return m_dependencies; }

        /**
         * @brief Get all successors
         */
        const std::vector<JobNode*>& GetSuccessors() const { return m_successors; }

        // =========================================================================
        // State
        // =========================================================================

        /// Check if ready to execute (all dependencies complete)
        bool IsReady() const;

        /// Status of the most recent use of this node, even across different graphs.
        JobNodeStatus GetStatus() const { return m_status.load(); }

        /// All terminal outcomes count as complete, including cancellation.
        bool IsComplete() const
        {
            const auto status = GetStatus();
            return status != JobNodeStatus::Pending && status != JobNodeStatus::Running;
        }

        /// Get remaining dependency count
        int GetPendingDependencies() const { return m_pendingDependencies.load(); }

    private:
        friend class JobGraph;

        void Reset();
        std::exception_ptr Execute() noexcept;

        std::string m_name;
        WorkFunction m_work;
        JobPriority m_priority = JobPriority::Normal;

        std::vector<JobNode::Ptr> m_dependencies;
        std::vector<JobNode*> m_successors;

        std::atomic<int> m_pendingDependencies{0};
        std::atomic<JobNodeStatus> m_status{JobNodeStatus::Pending};
        std::atomic<bool> m_inUse{false};
    };

    /**
     * @brief Job graph for dependency-based scheduling
     * 
     * Manages a set of jobs with dependencies and executes them
     * in the correct order using the JobSystem.
     * 
     * Usage:
     * @code
     * JobGraph graph;
     * 
     * auto loadMesh = graph.AddJob("LoadMesh", []() { LoadMeshFromDisk(); });
     * auto loadTextures = graph.AddJob("LoadTextures", []() { LoadTexturesFromDisk(); });
     * auto createBuffers = graph.AddJob("CreateBuffers", []() { CreateGPUBuffers(); });
     * 
     * createBuffers->DependsOn({loadMesh, loadTextures});
     * 
     * graph.Execute();  // Runs in parallel, respecting dependencies
     * graph.Wait();
     * @endcode
     */
    class JobGraph
    {
    public:
        JobGraph() = default;
        /// Drains work except on the executing pool or inline executor. On those threads
        /// the run outlives the graph, so callbacks must own the data they access.
        ~JobGraph();

        // Non-copyable
        JobGraph(const JobGraph&) = delete;
        JobGraph& operator=(const JobGraph&) = delete;

        // Movable
        JobGraph(JobGraph&&) = default;
        JobGraph& operator=(JobGraph&&) = default;

        // =========================================================================
        // Building
        // =========================================================================

        /**
         * @brief Add a job to the graph
         * @param name Job name for debugging
         * @param work Work function
         * @return The created job node
         */
        JobNode::Ptr AddJob(const std::string& name, JobNode::WorkFunction work);

        /**
         * @brief Add an existing job node
         */
        void AddJob(JobNode::Ptr node);

        /**
         * @brief Find a job by name
         */
        JobNode::Ptr FindJob(const std::string& name) const;

        /**
         * @brief Get all jobs
         */
        const std::vector<JobNode::Ptr>& GetJobs() const { return m_jobs; }

        /**
         * @brief Clear all jobs
         */
        void Clear();

        // =========================================================================
        // Execution
        // =========================================================================

        /**
         * @brief Execute the job graph
         * 
         * Use a closed, acyclic graph. Keep nodes and edges unchanged during execution.
         * Invalid topology or concurrent use of a node by another graph throws logic_error.
         * Runs inline without a pool or when called by a worker of the same pool.
         * Otherwise submits asynchronously. A completed graph can be executed again.
         */
        void Execute();

        /**
         * @brief Wait for the run observed on entry, then rethrow its first failure in insertion order.
         * Waiting on an unfinished graph from its pool or inline executor throws logic_error.
         */
        void Wait();

        /**
         * @brief Check if all jobs are complete
         */
        bool IsComplete() const;

        /**
         * @brief Reset the graph for re-execution
         */
        void Reset();

        // =========================================================================
        // Debugging
        // =========================================================================

        /**
         * @brief Check for duplicate nodes, missing dependencies and cycles.
         */
        bool Validate() const;

        /**
         * @brief Get job count
         */
        size_t GetJobCount() const { return m_jobs.size(); }

        /**
         * @brief Get completed job count
         */
        size_t GetCompletedJobCount() const;

    private:
        struct Run;
        static void ClaimAndReset(const std::vector<JobNode::Ptr>& jobs);
        static void Release(const std::vector<JobNode::Ptr>& jobs);

        std::vector<JobNode::Ptr> m_jobs;
        std::unordered_map<std::string, JobNode::Ptr> m_jobLookup;

        mutable std::mutex m_mutex;
        std::shared_ptr<Run> m_run;
    };

    /**
     * @brief Builder for creating job graphs with fluent API
     */
    class JobGraphBuilder
    {
    public:
        explicit JobGraphBuilder(JobGraph& graph) : m_graph(graph) {}

        /**
         * @brief Add a job
         */
        JobGraphBuilder& Job(const std::string& name, JobNode::WorkFunction work)
        {
            m_lastJob = m_graph.AddJob(name, std::move(work));
            return *this;
        }

        /**
         * @brief Make the last job depend on another
         */
        JobGraphBuilder& DependsOn(const std::string& name)
        {
            if (m_lastJob)
            {
                auto dep = m_graph.FindJob(name);
                if (dep) m_lastJob->DependsOn(dep);
            }
            return *this;
        }

        /**
         * @brief Get the last created job
         */
        JobNode::Ptr GetLastJob() const { return m_lastJob; }

    private:
        JobGraph& m_graph;
        JobNode::Ptr m_lastJob;
    };

} // namespace RVX
