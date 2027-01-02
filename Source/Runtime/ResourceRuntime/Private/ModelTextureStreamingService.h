#pragma once

#include "RenderContracts/RenderWorkBudget.h"
#include "Resource/ResourceManager.h"
#include "Resource/Types/ModelResource.h"
#include "ResourceRuntime/TextureSourceDecode.h"

#include <deque>
#include <atomic>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace RVX::Resource
{
    /** @brief Budgeted worker decode queue; owner-thread publication remains external. */
    class ModelTextureStreamingService final
    {
    public:
        ModelTextureStreamingService(
            uint64 decodedByteBudget,
            uint32 maxConcurrentDecodes,
            std::unique_ptr<ITextureSourceDecoder> sourceDecoder,
            std::shared_ptr<RenderWorkBudget> budget = {});
        ~ModelTextureStreamingService();

        ModelTextureStreamingService(const ModelTextureStreamingService&) = delete;
        ModelTextureStreamingService& operator=(
            const ModelTextureStreamingService&) = delete;

        [[nodiscard]] bool SetRenderWorkBudget(std::shared_ptr<RenderWorkBudget> budget);
        bool Start(ResourceHandle<ModelResource> model);
        void DrainCompletions(
            const std::function<bool(TextureResource*)>& publishReplacement);
        [[nodiscard]] std::vector<ResourceHandle<TextureResource>>
            GetPendingPublications() const;
        [[nodiscard]] std::vector<ModelTexturePublication>
            GetPendingPublicationTickets() const;
        bool CompletePublication(const ModelTexturePublication& ticket,
                                 bool succeeded,
                                 std::string error = {});
        bool CompletePublication(ResourceId textureId,
                                 bool succeeded,
                                 std::string error = {});
        [[nodiscard]] ModelTextureStreamingCancellationResult
            CancelModel(ResourceId modelId);
        void Stop();

        [[nodiscard]] ModelTextureStreamingStats GetStats() const;

    private:
        struct DecodeTask
        {
            ResourceHandle<ModelResource> model;
            ModelTextureStreamingSource source;
            std::shared_ptr<std::atomic_bool> cancellationToken;
            uint64 epoch = 0;
            RenderWorkLease lease;
        };

        struct DecodeCompletion
        {
            ResourceHandle<ModelResource> model;
            ResourceHandle<TextureResource> texture;
            RenderWorkLease lease;
            DecodedTextureData data;
            uint64 epoch = 0;
            std::string error;
            uint64 reservedBytes = 0;
            bool cancelled = false;
            std::shared_ptr<std::atomic_bool> cancellationToken;
        };

        // Core cannot remove a queued callback. Either a worker claims its
        // inputs or the owner detaches them before cancelling the job.
        struct ScheduledInput
        {
            enum class Phase : uint8 { Queued, Running, Skipped };
            std::atomic<Phase> phase{Phase::Queued};
            ModelTextureStreamingService* owner = nullptr;
            DecodeTask task;

            bool Skip() noexcept;
            void Run(uint64 reservation);
        };

        struct ScheduledDecode
        {
            std::shared_ptr<ScheduledInput> input;
            // The worker moves the task out of input. Keep cancellation
            // reachable even after the model has left the live registry.
            std::shared_ptr<std::atomic_bool> cancellationToken;
            JobHandle job;
            ResourceId modelId = InvalidResourceId;
            uint64 reservedBytes = 0;

            bool RequestCancellation() noexcept
            {
                cancellationToken->store(true, std::memory_order_release);
                return input->Skip();
            }
        };

        struct PendingPublication
        {
            ResourceHandle<ModelResource> model;
            ModelTexturePublication ticket;
            uint64 reservedBytes = 0;
            RenderWorkLease lease;
            std::shared_ptr<std::atomic_bool> cancellationToken;
        };

        void Pump();
        void Execute(DecodeTask task, uint64 reservedBytes);
        void FinishActive(ResourceId modelId);
        void PruneCompletedJobs();

        mutable std::mutex m_mutex;
        std::deque<DecodeTask> m_pending;
        std::vector<DecodeCompletion> m_completions;
        std::vector<ScheduledDecode> m_jobs;
        std::unordered_map<ResourceId, ResourceHandle<ModelResource>>
            m_liveModels;
        std::unordered_map<ResourceId, uint32> m_activeDecodesByModel;
        std::unordered_map<ResourceId, std::shared_ptr<std::atomic_bool>>
            m_cancellationTokens;
        std::unordered_map<ResourceId, PendingPublication>
            m_pendingPublications;
        std::unique_ptr<ITextureSourceDecoder> m_sourceDecoder;
        std::shared_ptr<RenderWorkBudget> m_budget;
        ModelTextureStreamingStats m_stats;
        bool m_started = false;
        bool m_stopping = false;
    };
} // namespace RVX::Resource
