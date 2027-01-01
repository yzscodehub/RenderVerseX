#include "ShaderCompiler/ShaderCompileService.h"
#include "Core/Log.h"
#include <algorithm>
#include <exception>
#include <optional>

namespace RVX
{
    ShaderCompileService::ShaderCompileService()
        : ShaderCompileService(Config{})
    {
    }

    ShaderCompileService::ShaderCompileService(const Config& config)
        : ShaderCompileService(CreateShaderCompiler(), config)
    {
    }

    ShaderCompileService::ShaderCompileService(std::unique_ptr<IShaderCompiler> compiler)
        : ShaderCompileService(std::move(compiler), Config{})
    {
    }

    ShaderCompileService::ShaderCompileService(std::unique_ptr<IShaderCompiler> compiler, const Config& config)
        : m_config(config)
        , m_compiler(std::move(compiler))
    {
        // Start worker threads
        uint32 workerCount = std::max(1u, config.maxConcurrentCompiles);
        m_workers.reserve(workerCount);
        for (uint32 i = 0; i < workerCount; ++i)
        {
            m_workers.emplace_back(&ShaderCompileService::WorkerThread, this);
        }

        RVX_CORE_INFO("ShaderCompileService: Started with {} worker threads", workerCount);
    }

    ShaderCompileService::~ShaderCompileService()
    {
        Shutdown();
    }

    void ShaderCompileService::Shutdown()
    {
        {
            // Use the same mutex as the condition-variable predicate so a
            // worker cannot go to sleep after the final notification.
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (m_shutdown.exchange(true))
            {
                return;
            }
        }
        m_queueCV.notify_all();
        CancelAll();

        // Wait for all workers to finish
        for (auto& worker : m_workers)
        {
            if (worker.joinable())
            {
                worker.join();
            }
        }

        RVX_CORE_INFO("ShaderCompileService: Shutdown complete");
    }

    ShaderCompileResult ShaderCompileService::CompileSync(const ShaderCompileOptions& options)
    {
        if (!m_compiler)
        {
            ShaderCompileResult result;
            result.errorMessage = "ShaderCompileService: Compiler not initialized";
            return result;
        }

        // Compile directly on current thread
        auto start = std::chrono::steady_clock::now();
        ShaderCompileResult result = m_compiler->Compile(options);
        auto end = std::chrono::steady_clock::now();

        // Update statistics
        if (m_config.enableStatistics)
        {
            auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end - start);
            UpdateStatistics(result, duration.count());
        }

        return result;
    }

    CompileHandle ShaderCompileService::CompileAsync(
        const ShaderCompileOptions& options,
        CompileCallback onComplete,
        CompilePriority priority)
    {
        const CompileHandle handle = GenerateHandle();
        CompileRequest request;
        request.options.Assign(options);
        request.callback = std::move(onComplete);
        request.priority = priority;
        request.handle = handle;

        CompileTask task;
        task.handle = handle;
        task.submitTime = std::chrono::steady_clock::now();
        {
            // Cancellation takes the queue mutex before the task mutex. A
            // worker must never see the request without its task record.
            std::lock_guard<std::mutex> queueLock(m_queueMutex);
            if (m_shutdown.load())
            {
                return RVX_INVALID_COMPILE_HANDLE;
            }
            std::lock_guard<std::mutex> taskLock(m_tasksMutex);

            const auto queuePosition = std::lower_bound(
                m_pendingQueue.begin(),
                m_pendingQueue.end(),
                request,
                [](const CompileRequest& a, const CompileRequest& b)
                {
                    return static_cast<uint8>(a.priority) > static_cast<uint8>(b.priority);
                });
            const auto [taskPosition, inserted] = m_tasks.emplace(handle, std::move(task));
            if (!inserted)
            {
                return RVX_INVALID_COMPILE_HANDLE;
            }

            try
            {
                m_pendingQueue.insert(queuePosition, std::move(request));
            }
            catch (...)
            {
                m_tasks.erase(taskPosition);
                throw;
            }
        }

        m_queueCV.notify_one();
        return handle;
    }

    std::vector<CompileHandle> ShaderCompileService::CompileBatch(
        const std::vector<ShaderCompileOptions>& batch,
        CompilePriority priority)
    {
        std::vector<CompileHandle> handles;
        handles.reserve(batch.size());

        for (const auto& options : batch)
        {
            handles.push_back(CompileAsync(options, nullptr, priority));
        }

        return handles;
    }

    ShaderCompileResult ShaderCompileService::Wait(CompileHandle handle)
    {
        std::unique_lock<std::mutex> lock(m_tasksMutex);

        while (true)
        {
            auto it = m_tasks.find(handle);
            if (it == m_tasks.end())
            {
                // Task doesn't exist
                ShaderCompileResult result;
                result.errorMessage = "Invalid compile handle";
                return result;
            }

            if (it->second.status == CompileStatus::Completed ||
                it->second.status == CompileStatus::Failed ||
                it->second.status == CompileStatus::Cancelled)
            {
                if (it->second.status == CompileStatus::Cancelled)
                {
                    ShaderCompileResult result;
                    result.errorMessage = "Shader compilation was cancelled";
                    return result;
                }

                if (it->second.resultCollected)
                {
                    ShaderCompileResult result;
                    result.errorMessage = "Shader compilation result was already collected";
                    return result;
                }

                it->second.resultCollected = true;
                return std::exchange(it->second.result, {});
            }

            // Wait for task completion notification
            m_tasksCV.wait(lock);
        }
    }

    std::vector<ShaderCompileResult> ShaderCompileService::WaitAll(
        const std::vector<CompileHandle>& handles)
    {
        std::vector<ShaderCompileResult> results;
        results.reserve(handles.size());

        for (const auto& handle : handles)
        {
            results.push_back(Wait(handle));
        }

        return results;
    }

    bool ShaderCompileService::IsComplete(CompileHandle handle) const
    {
        std::lock_guard<std::mutex> lock(m_tasksMutex);
        auto it = m_tasks.find(handle);
        if (it != m_tasks.end())
        {
            return it->second.status == CompileStatus::Completed ||
                   it->second.status == CompileStatus::Failed ||
                   it->second.status == CompileStatus::Cancelled;
        }
        return true; // Non-existent task is considered complete
    }

    CompileStatus ShaderCompileService::GetStatus(CompileHandle handle) const
    {
        std::lock_guard<std::mutex> lock(m_tasksMutex);
        auto it = m_tasks.find(handle);
        if (it != m_tasks.end())
        {
            return it->second.status;
        }
        return CompileStatus::Completed; // Non-existent task
    }

    bool ShaderCompileService::Cancel(CompileHandle handle)
    {
        // The callback can own objects with reentrant destructors.
        CompileCallback retiredCallback;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            auto it = std::find_if(
                m_pendingQueue.begin(),
                m_pendingQueue.end(),
                [handle](const CompileRequest& req) { return req.handle == handle; });

            if (it == m_pendingQueue.end())
            {
                return false; // Already compiling or completed
            }

            retiredCallback.swap(it->callback);
            m_pendingQueue.erase(it);

            std::lock_guard<std::mutex> taskLock(m_tasksMutex);
            auto taskIt = m_tasks.find(handle);
            if (taskIt != m_tasks.end())
            {
                taskIt->second.status = CompileStatus::Cancelled;
                taskIt->second.completeTime = std::chrono::steady_clock::now();

                if (m_config.enableStatistics)
                {
                    std::lock_guard<std::mutex> statsLock(m_statsMutex);
                    m_stats.cancelledCount++;
                }
            }
        }
        m_tasksCV.notify_all();
        return true;
    }

    void ShaderCompileService::CancelAll()
    {
        // Destroy queued callbacks after releasing the queue and task locks.
        std::vector<CompileRequest> retiredRequests;
        {
            std::lock_guard<std::mutex> queueLock(m_queueMutex);
            std::lock_guard<std::mutex> taskLock(m_tasksMutex);
            retiredRequests.swap(m_pendingQueue);
            for (const auto& req : retiredRequests)
            {
                auto it = m_tasks.find(req.handle);
                if (it != m_tasks.end())
                {
                    it->second.status = CompileStatus::Cancelled;
                    it->second.completeTime = std::chrono::steady_clock::now();
                }
            }

            if (m_config.enableStatistics)
            {
                std::lock_guard<std::mutex> statsLock(m_statsMutex);
                m_stats.cancelledCount += static_cast<uint32>(retiredRequests.size());
            }
        }
        m_tasksCV.notify_all();
    }

    void ShaderCompileService::Flush()
    {
        std::unique_lock<std::mutex> lock(m_tasksMutex);

        while (true)
        {
            bool allComplete = true;
            for (const auto& [handle, task] : m_tasks)
            {
                if (task.status == CompileStatus::Pending ||
                    task.status == CompileStatus::Compiling)
                {
                    allComplete = false;
                    break;
                }
            }

            if (allComplete)
            {
                break;
            }

            m_tasksCV.wait(lock);
        }
    }

    void ShaderCompileService::SetMaxConcurrentCompiles(uint32 count)
    {
        // Note: Dynamic thread pool resizing is complex
        // For now, just update the config for future reference
        m_config.maxConcurrentCompiles = count;
        RVX_CORE_WARN("ShaderCompileService: SetMaxConcurrentCompiles requires restart to take effect");
    }

    uint32 ShaderCompileService::GetPendingCount() const
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        return static_cast<uint32>(m_pendingQueue.size());
    }

    uint32 ShaderCompileService::GetActiveCount() const
    {
        return m_activeCount.load();
    }

    CompileHandle ShaderCompileService::GenerateHandle()
    {
        return m_nextHandle.fetch_add(1);
    }

    ShaderCompileService::Statistics ShaderCompileService::GetStatistics() const
    {
        std::lock_guard<std::mutex> lock(m_statsMutex);
        return m_stats;
    }

    void ShaderCompileService::ResetStatistics()
    {
        std::lock_guard<std::mutex> lock(m_statsMutex);
        m_stats.Reset();
    }

    void ShaderCompileService::WorkerThread()
    {
        while (!m_shutdown.load())
        {
            CompileRequest request;

            // Get task from queue
            {
                std::unique_lock<std::mutex> lock(m_queueMutex);
                m_queueCV.wait(lock, [this]
                {
                    return m_shutdown.load() || !m_pendingQueue.empty();
                });

                if (m_shutdown.load())
                {
                    break;
                }

                if (m_pendingQueue.empty())
                {
                    continue;
                }

                // Get highest priority task (at the front due to sorting)
                request = std::move(m_pendingQueue.front());
                m_pendingQueue.erase(m_pendingQueue.begin());
            }

            m_activeCount++;

            // Update status to compiling
            {
                std::lock_guard<std::mutex> lock(m_tasksMutex);
                auto it = m_tasks.find(request.handle);
                if (it != m_tasks.end())
                {
                    it->second.status = CompileStatus::Compiling;
                }
            }

            const auto start = std::chrono::steady_clock::now();
            ShaderCompileResult result;
            try
            {
                if (m_compiler)
                {
                    result = m_compiler->Compile(request.options.Get());
                }
                else
                {
                    result.errorMessage = "Compiler not available";
                }
            }
            catch (const std::exception& error)
            {
                result.errorMessage = error.what();
            }
            catch (...)
            {
                result.errorMessage = "Compiler threw an unknown exception";
            }

            const auto end = std::chrono::steady_clock::now();
            const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end - start);

            // Copy only when a callback needs its own result. Wait may take the
            // task's payload as soon as its terminal state is visible.
            std::optional<ShaderCompileResult> callbackResult;
            if (request.callback)
            {
                try
                {
                    callbackResult.emplace(result);
                }
                catch (...)
                {
                    result = {};
                    result.errorMessage = "Could not copy shader compilation result for callback";
                }
            }

            const bool callbackCopyFailed = request.callback && !callbackResult;
            if (m_config.enableStatistics)
            {
                UpdateStatistics(result, duration.count());
            }

            {
                std::lock_guard<std::mutex> lock(m_tasksMutex);
                auto it = m_tasks.find(request.handle);
                if (it != m_tasks.end())
                {
                    it->second.status = result.success ? CompileStatus::Completed : CompileStatus::Failed;
                    it->second.result = std::move(result);
                    it->second.completeTime = end;
                }
            }

            // Wake waiters before entering external code. Callers may hold a
            // different mutex needed by the callback while they wait for us.
            m_tasksCV.notify_all();

            if (request.callback)
            {
                try
                {
                    if (callbackCopyFailed)
                    {
                        ShaderCompileResult failure;
                        failure.errorMessage = "Could not copy shader compilation result for callback";
                        request.callback(failure);
                    }
                    else
                    {
                        request.callback(*callbackResult);
                    }
                }
                catch (...)
                {
                    try
                    {
                        RVX_CORE_ERROR("ShaderCompileService: Completion callback for {} threw", request.handle);
                    }
                    catch (...)
                    {
                        // A diagnostic failure must not interrupt worker bookkeeping.
                    }
                }
            }

            m_activeCount--;
            m_tasksCV.notify_all();
        }
    }

    void ShaderCompileService::UpdateStatistics(const ShaderCompileResult& result, uint64 durationMs)
    {
        std::lock_guard<std::mutex> lock(m_statsMutex);
        m_stats.totalCompiles++;
        m_stats.totalCompileTimeMs += durationMs;
        m_stats.averageCompileTimeMs = m_stats.totalCompileTimeMs / m_stats.totalCompiles;

        if (result.success)
        {
            m_stats.successCount++;
        }
        else
        {
            m_stats.failureCount++;
        }
    }

} // namespace RVX
