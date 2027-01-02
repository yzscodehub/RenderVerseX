#include "ModelTextureStreamingService.h"

#include "Core/Job/JobSystem.h"
#include "Core/Log.h"

#include <algorithm>
#include <exception>
#include <utility>

namespace RVX::Resource
{
namespace
{
    RenderWorkBytes DecodeCost(const ModelTextureStreamingSource& source)
    {
        // Count the captured source delivered to this decoder, not filesystem
        // traffic or an estimate of driver memory. Unknown external IO is zero.
        return {.io = static_cast<uint64>(source.reference.GetCapturedPayload().size()),
                .decoded = source.estimatedDecodedBytes};
    }

    constexpr const char* RVX_STALE_DECODE = "Model texture work budget epoch expired";
    constexpr const char* RVX_OVERSIZED_DECODE = "Model texture exceeds shared IO or decoded-byte budget";

    uint64 NextTexturePublicationId() noexcept
    {
        // Old callbacks can outlive a manager shutdown and a subsequent Open.
        static std::atomic<uint64> s_nextRequest{1};
        auto value = s_nextRequest.load(std::memory_order_relaxed);
        while (value && !s_nextRequest.compare_exchange_weak(value, value + 1, std::memory_order_relaxed))
        {
        }
        return value; // Never recycle a request ID after exhaustion.
    }
}

ModelTextureStreamingService::ModelTextureStreamingService(
    uint64 decodedByteBudget,
    uint32 maxConcurrentDecodes,
    std::unique_ptr<ITextureSourceDecoder> sourceDecoder,
    std::shared_ptr<RenderWorkBudget> budget)
    : m_sourceDecoder(std::move(sourceDecoder)), m_budget(std::move(budget))
{
    m_stats.decodedByteBudget = decodedByteBudget;
    const size_t workerCount = JobSystem::Get().GetWorkerCount();
    const uint32 workerLimit = workerCount == 0
                                   ? 1u
                                   : static_cast<uint32>(workerCount);
    m_stats.maxConcurrentDecodes =
        std::max(1u, std::min({4u, maxConcurrentDecodes, workerLimit}));
}

ModelTextureStreamingService::~ModelTextureStreamingService()
{
    Stop();
}

bool ModelTextureStreamingService::SetRenderWorkBudget(std::shared_ptr<RenderWorkBudget> budget)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stopping || (m_started && budget != m_budget))
        return false;
    if (budget != m_budget)
        m_budget = std::move(budget);
    return true;
}

bool ModelTextureStreamingService::Start(
    ResourceHandle<ModelResource> model)
{
    if (!model)
        return false;

    std::vector<ModelTextureStreamingSource> sources =
        model->BeginTextureStreaming();
    const ModelTextureStreamingSnapshot snapshot =
        model->GetTextureStreamingSnapshot();
    if (sources.empty())
        return snapshot.stage == ModelTextureStreamingStage::Uploading ||
               snapshot.stage == ModelTextureStreamingStage::FullyResident ||
               snapshot.stage == ModelTextureStreamingStage::None;

    const auto shared = m_budget ? m_budget->GetSnapshot() : RenderWorkBudgetSnapshot{};
    for (const ModelTextureStreamingSource& source : sources)
    {
        if (!source.texture || source.estimatedDecodedBytes == 0 ||
            source.estimatedDecodedBytes > m_stats.decodedByteBudget)
        {
            const std::string reason = !source.preflightError.empty()
                ? source.preflightError
                : "Model texture exceeds the configured decoded-byte budget";
            model->MarkTextureStreamingFailed(reason);
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_stats.failedDecodes;
            return false;
        }
        const auto cost = DecodeCost(source);
        if (!shared.epoch || cost.io > shared.limits.io || cost.decoded > shared.limits.decoded)
        {
            model->MarkTextureStreamingFailed(shared.epoch ? RVX_OVERSIZED_DECODE : RVX_STALE_DECODE);
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_stats.failedDecodes;
            return false;
        }
    }

    const std::shared_ptr<std::atomic_bool> cancellationToken =
        std::make_shared<std::atomic_bool>(false);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping)
        {
            model->CancelTextureStreaming();
            return false;
        }
        m_started = true;
        m_liveModels[model.GetId()] = model;
        m_cancellationTokens[model.GetId()] = cancellationToken;
        for (ModelTextureStreamingSource& source : sources)
            m_pending.push_back(
                {model, std::move(source), cancellationToken, shared.epoch, {}});
        m_stats.queuedDecodes = static_cast<uint32>(m_pending.size());
    }
    Pump();
    return true;
}

bool ModelTextureStreamingService::ScheduledInput::Skip() noexcept
{
    auto expected = Phase::Queued;
    if (!phase.compare_exchange_strong(expected, Phase::Skipped))
        return false;
    owner = nullptr;
    task = {};
    return true;
}

void ModelTextureStreamingService::ScheduledInput::Run(uint64 reservation)
{
    auto expected = Phase::Queued;
    if (!phase.compare_exchange_strong(expected, Phase::Running))
        return;
    std::exchange(owner, nullptr)->Execute(std::move(task), reservation);
}

void ModelTextureStreamingService::Pump()
{
    for (;;)
    {
        DecodeTask task;
        uint64 reservation = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_stopping ||
                m_stats.activeDecodes >= m_stats.maxConcurrentDecodes)
            {
                return;
            }

            const size_t beforePrune = m_pending.size();
            std::erase_if(
                m_pending,
                [](const DecodeTask& value)
                {
                    return !value.model ||
                           !value.cancellationToken ||
                           value.cancellationToken->load(
                               std::memory_order_acquire) ||
                           value.model->GetTextureStreamingSnapshot().stage !=
                               ModelTextureStreamingStage::Decoding;
                });
            m_stats.cancelledDecodes += beforePrune - m_pending.size();

            // A busy shared queue must not consume the request or block a
            // smaller job which fits both the local and shared limits.
            auto selected = m_pending.begin();
            const char* failure = nullptr;
            for (; selected != m_pending.end(); ++selected)
            {
                const auto cost = DecodeCost(selected->source);
                if (m_budget && m_budget->GetSnapshot().epoch != selected->epoch)
                {
                    failure = RVX_STALE_DECODE;
                    break;
                }
                if (cost.decoded > m_stats.decodedByteBudget - m_stats.reservedDecodedBytes)
                    continue;
                if (!m_budget)
                    break;
                const auto admission = m_budget->TryAcquire(
                    RenderWorkClass::Texture, cost, selected->lease);
                if (admission == RenderBudgetResult::Busy)
                    continue;
                if (admission == RenderBudgetResult::TooLarge)
                    failure = RVX_OVERSIZED_DECODE;
                else if (admission != RenderBudgetResult::Accepted ||
                         m_budget->GetSnapshot().epoch != selected->epoch)
                    failure = RVX_STALE_DECODE;
                break;
            }
            if (failure)
            {
                selected->cancellationToken->store(true, std::memory_order_release);
                selected->model->MarkTextureStreamingFailed(failure);
                ++m_stats.failedDecodes;
                m_pending.erase(selected);
                continue;
            }
            if (selected == m_pending.end())
            {
                m_stats.queuedDecodes =
                    static_cast<uint32>(m_pending.size());
                return;
            }

            reservation = selected->source.estimatedDecodedBytes;
            task = std::move(*selected);
            m_pending.erase(selected);
            m_stats.reservedDecodedBytes += reservation;
            m_stats.peakReservedDecodedBytes =
                std::max(m_stats.peakReservedDecodedBytes,
                         m_stats.reservedDecodedBytes);
            ++m_stats.activeDecodes;
            if (task.model)
            {
                ++m_activeDecodesByModel[task.model.GetId()];
            }
            m_stats.peakActiveDecodes =
                std::max(m_stats.peakActiveDecodes,
                         m_stats.activeDecodes);
            m_stats.queuedDecodes =
                static_cast<uint32>(m_pending.size());
        }

        JobSubmissionDesc desc;
        desc.category = "Resource.ModelTextureDecode";
        desc.priority = JobPriority::Normal;
        const ResourceHandle<ModelResource> failureModel = task.model;
        const ResourceHandle<TextureResource> failureTexture =
            task.source.texture;
        const std::shared_ptr<std::atomic_bool> failureToken =
            task.cancellationToken;
        ScheduledDecode scheduled;
        try
        {
            // Allocate before submission so Stop can always find a running job.
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_jobs.reserve(m_jobs.size() + 1);
            }
            scheduled.modelId = failureModel.GetId();
            scheduled.cancellationToken = failureToken;
            scheduled.reservedBytes = reservation;
            scheduled.input = std::make_shared<ScheduledInput>();
            scheduled.input->owner = this;
            scheduled.input->task = std::move(task);
            scheduled.job = JobSystem::Get().Submit(
                [input = scheduled.input, reservation]()
                {
                    input->Run(reservation);
                },
                desc);
        }
        catch (const std::exception& exception)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            DecodeCompletion completion;
            completion.model = failureModel;
            completion.texture = failureTexture;
            completion.reservedBytes = reservation;
            completion.cancellationToken = failureToken;
            completion.error =
                std::string("Model texture job submission failed: ") +
                exception.what();
            m_completions.push_back(std::move(completion));
            return;
        }
        catch (...)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            DecodeCompletion completion;
            completion.model = failureModel;
            completion.texture = failureTexture;
            completion.reservedBytes = reservation;
            completion.cancellationToken = failureToken;
            completion.error =
                "Model texture job submission failed with an unknown exception";
            m_completions.push_back(std::move(completion));
            return;
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_jobs.push_back(std::move(scheduled));
    }
}

void ModelTextureStreamingService::Execute(
    DecodeTask task,
    uint64 reservedBytes)
{
    DecodeCompletion completion;
    completion.model = task.model;
    completion.texture = task.source.texture;
    completion.reservedBytes = reservedBytes;
    completion.epoch = m_budget ? task.epoch : 0;
    completion.cancellationToken = task.cancellationToken;
    completion.lease = std::move(task.lease);
    try
    {
        if (!task.model || !task.cancellationToken ||
            task.cancellationToken->load(std::memory_order_acquire) ||
            task.model->GetTextureStreamingSnapshot().stage !=
                ModelTextureStreamingStage::Decoding)
        {
            completion.cancelled = true;
        }
        else if (m_budget && !completion.lease.IsValid())
        {
            completion.error = RVX_STALE_DECODE;
        }
        else
        {
            if (!m_sourceDecoder ||
                !m_sourceDecoder->Decode(
                    task.source.reference,
                    task.source.sourceModelPath,
                    task.source.traceContext,
                    completion.data,
                    completion.error,
                    [&task]()
                    {
                        return !task.cancellationToken ||
                               task.cancellationToken->load(
                                   std::memory_order_acquire);
                    }))
            {
                if (task.cancellationToken->load(std::memory_order_acquire))
                {
                    completion.error.clear();
                    completion.cancelled = true;
                }
                else if (completion.error.empty())
                {
                    completion.error = m_sourceDecoder
                        ? "Model texture decode failed"
                        : "Model texture source decoder is unavailable";
                }
            }
            else if (task.cancellationToken->load(std::memory_order_acquire))
            {
                completion.data = {};
                completion.cancelled = true;
            }
            else if (!completion.data.IsValid())
            {
                completion.error = "Model texture decode produced invalid data";
            }
            else if (completion.data.bytes->size() > reservedBytes)
            {
                completion.data = {};
                completion.error =
                    "Decoded texture exceeded its header-derived budget reservation";
            }
            else if (m_budget)
            {
                const auto decoded = static_cast<uint64>(completion.data.bytes->size());
                if (completion.lease.TryResize({.decoded = decoded}) != RenderBudgetResult::Accepted)
                    completion.error = RVX_STALE_DECODE;
                else
                    completion.reservedBytes = decoded;
            }
        }
    }
    catch (const std::exception& exception)
    {
        completion.data = {};
        completion.error =
            std::string("Model texture decode raised an exception: ") +
            exception.what();
    }
    catch (...)
    {
        completion.data = {};
        completion.error =
            "Model texture decode raised an unknown exception";
    }

    if (completion.cancelled || !completion.error.empty())
    {
        completion.data = {};
        completion.lease.Reset();
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_stats.reservedDecodedBytes -= reservedBytes - completion.reservedBytes;
    m_completions.push_back(std::move(completion));
}

void ModelTextureStreamingService::FinishActive(ResourceId modelId)
{
    if (m_stats.activeDecodes != 0)
        --m_stats.activeDecodes;
    const auto active = m_activeDecodesByModel.find(modelId);
    if (active != m_activeDecodesByModel.end() && --active->second == 0)
        m_activeDecodesByModel.erase(active);
}

void ModelTextureStreamingService::DrainCompletions(
    const std::function<bool(TextureResource*)>& publishReplacement)
{
    std::vector<DecodeCompletion> completions;
    std::vector<ModelTexturePublication> stale;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        completions.swap(m_completions);
        if (m_budget)
        {
            for (const auto& [id, publication] : m_pendingPublications)
            {
                if (!publication.lease.IsValid())
                    stale.push_back(publication.ticket);
            }
        }
    }
    for (const auto& ticket : stale)
        CompletePublication(ticket, false, RVX_STALE_DECODE);

    for (DecodeCompletion& completion : completions)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            FinishActive(completion.model.GetId());
        }

        const auto releaseReservation = [this, &completion]()
        {
            completion.data = {};
            completion.lease.Reset();
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stats.reservedDecodedBytes -=
                std::min(m_stats.reservedDecodedBytes,
                         completion.reservedBytes);
        };

        if (completion.cancelled || !completion.model ||
            !completion.cancellationToken ||
            completion.cancellationToken->load(std::memory_order_acquire) ||
            completion.model->GetTextureStreamingSnapshot().stage !=
                ModelTextureStreamingStage::Decoding)
        {
            releaseReservation();
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_stats.cancelledDecodes;
            continue;
        }
        if (completion.error.empty() && m_budget && !completion.lease.IsValid())
            completion.error = RVX_STALE_DECODE;
        if (!completion.error.empty() || !completion.data.IsValid() ||
            !completion.texture)
        {
            completion.cancellationToken->store(true, std::memory_order_release);
            completion.model->MarkTextureStreamingFailed(
                completion.error.empty()
                    ? "Model texture decode produced invalid data"
                    : completion.error);
            releaseReservation();
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_stats.failedDecodes;
            continue;
        }

        // Install the ticket before announcing a replacement. A duplicate
        // must not overwrite or release the earlier ticket's CPU storage.
        const ModelTexturePublication ticket{completion.texture, completion.epoch, NextTexturePublicationId()};
        bool publicationInserted = false;
        if (ticket.requestId)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto [entry, inserted] = m_pendingPublications.try_emplace(completion.texture.GetId());
            if (inserted)
            {
                completion.texture->SetDataStorage(completion.data.bytes, completion.data.metadata);
                entry->second = {completion.model, ticket, completion.reservedBytes,
                                 std::move(completion.lease), completion.cancellationToken};
                publicationInserted = true;
            }
        }
        if (!publicationInserted)
        {
            completion.cancellationToken->store(true, std::memory_order_release);
            completion.model->MarkTextureStreamingFailed(
                ticket.requestId ? "A model texture already has a pending GPU publication"
                                 : "Model texture publication IDs exhausted");
            releaseReservation();
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_stats.failedDecodes;
            continue;
        }
        if ((m_budget && m_budget->GetSnapshot().epoch != ticket.epoch) ||
            !publishReplacement || !publishReplacement(completion.texture.Get()))
        {
            completion.data = {};
            CompletePublication(ticket, false, "Decoded texture could not be published for GPU replacement");
            std::lock_guard<std::mutex> lock(m_mutex);
            ++m_stats.failedDecodes;
            continue;
        }
        completion.model->MarkTextureDecodeComplete(
            static_cast<uint64>(completion.data.bytes->size()));
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_stats.completedDecodes;
        m_stats.completedDecodedBytes += completion.data.bytes->size();
    }

    PruneCompletedJobs();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::erase_if(
            m_liveModels,
            [](const auto& entry)
            {
                if (!entry.second)
                    return true;
                const ModelTextureStreamingStage stage =
                    entry.second->GetTextureStreamingSnapshot().stage;
                return stage == ModelTextureStreamingStage::FullyResident ||
                       stage == ModelTextureStreamingStage::Failed ||
                       stage == ModelTextureStreamingStage::Cancelled ||
                       stage == ModelTextureStreamingStage::None;
            });
        std::erase_if(
            m_cancellationTokens,
            [this](const auto& entry)
            {
                return !m_liveModels.contains(entry.first);
            });
    }
    Pump();
}

std::vector<ResourceHandle<TextureResource>>
ModelTextureStreamingService::GetPendingPublications() const
{
    std::vector<ResourceHandle<TextureResource>> result;
    for (auto& ticket : GetPendingPublicationTickets())
        result.push_back(std::move(ticket.texture));
    return result;
}

std::vector<ModelTexturePublication>
ModelTextureStreamingService::GetPendingPublicationTickets() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<ModelTexturePublication> result;
    result.reserve(m_pendingPublications.size());
    for (const auto& [id, publication] : m_pendingPublications)
    {
        (void)id;
        if (publication.ticket.texture && (!m_budget || publication.lease.IsValid()))
            result.push_back(publication.ticket);
    }
    return result;
}

bool ModelTextureStreamingService::CompletePublication(
    ResourceId textureId,
    bool succeeded,
    std::string error)
{
    ModelTexturePublication ticket;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_pendingPublications.find(textureId);
        if (m_budget || found == m_pendingPublications.end())
            return false;
        ticket = found->second.ticket;
    }
    return CompletePublication(ticket, succeeded, std::move(error));
}

bool ModelTextureStreamingService::CompletePublication(
    const ModelTexturePublication& ticket,
    bool succeeded,
    std::string error)
{
    if (!ticket.texture || !ticket.requestId)
        return false;
    const auto textureId = ticket.texture.GetId();
    PendingPublication publication;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_pendingPublications.find(textureId);
        if (found == m_pendingPublications.end() || found->second.ticket != ticket)
            return false;
        publication = std::move(found->second);
        m_pendingPublications.erase(found);
        m_stats.reservedDecodedBytes -=
            std::min(m_stats.reservedDecodedBytes,
                     publication.reservedBytes);
    }

    const bool stale = m_budget && !publication.lease.IsValid();
    if (stale)
    {
        succeeded = false;
        error = RVX_STALE_DECODE;
    }
    if (publication.ticket.texture)
    {
        if (succeeded)
            publication.ticket.texture->MarkStreamingPlaceholder(false);
        publication.ticket.texture->ReleaseCPUData();
    }
    if (publication.model)
    {
        if (succeeded)
        {
            publication.model->MarkTexturePublicationComplete(textureId);
        }
        else
        {
            publication.cancellationToken->store(true, std::memory_order_release);
            publication.model->MarkTextureStreamingFailed(
                error.empty()
                    ? "A streamed texture GPU publication failed"
                    : std::move(error));
        }

        const ModelTextureStreamingStage stage =
            publication.model->GetTextureStreamingSnapshot().stage;
        if (stage == ModelTextureStreamingStage::FullyResident ||
            stage == ModelTextureStreamingStage::Failed ||
            stage == ModelTextureStreamingStage::Cancelled)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_liveModels.erase(publication.model.GetId());
            m_cancellationTokens.erase(publication.model.GetId());
        }
    }

    publication.lease.Reset();
    Pump();
    return !stale;
}

ModelTextureStreamingCancellationResult
ModelTextureStreamingService::CancelModel(ResourceId modelId)
{
    ModelTextureStreamingCancellationResult result;
    ResourceHandle<ModelResource> model;
    std::vector<PendingPublication> cancelled;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto live = m_liveModels.find(modelId);
        if (live != m_liveModels.end())
        {
            model = live->second;
            m_liveModels.erase(live);
            result.modelFound = true;
        }

        const auto token = m_cancellationTokens.find(modelId);
        if (token != m_cancellationTokens.end())
        {
            token->second->store(true, std::memory_order_release);
            m_cancellationTokens.erase(token);
            result.modelFound = true;
        }

        const size_t before = m_pending.size();
        std::erase_if(
            m_pending,
            [modelId](const DecodeTask& task)
            {
                return task.model && task.model.GetId() == modelId;
            });
        result.cancelledQueuedDecodes = before - m_pending.size();
        m_stats.cancelledDecodes += result.cancelledQueuedDecodes;
        m_stats.queuedDecodes = static_cast<uint32>(m_pending.size());

        const auto active = m_activeDecodesByModel.find(modelId);
        if (active != m_activeDecodesByModel.end())
        {
            result.cancellationRequestedForActiveDecodes = active->second;
            result.modelFound = true;
        }

        for (auto& scheduled : m_jobs)
        {
            if (scheduled.modelId == modelId && scheduled.RequestCancellation())
            {
                m_stats.reservedDecodedBytes -= scheduled.reservedBytes;
                result.releasedReservedBytes += scheduled.reservedBytes;
                ++m_stats.cancelledDecodes;
            }
        }

        for (auto it = m_pendingPublications.begin();
             it != m_pendingPublications.end();)
        {
            if (it->second.model && it->second.model.GetId() == modelId)
            {
                const uint64 released = std::min(
                    m_stats.reservedDecodedBytes,
                    it->second.reservedBytes);
                m_stats.reservedDecodedBytes -= released;
                result.releasedReservedBytes += released;
                cancelled.push_back(std::move(it->second));
                it = m_pendingPublications.erase(it);
                ++result.cancelledPendingPublications;
                result.modelFound = true;
            }
            else
            {
                ++it;
            }
        }
    }

    for (auto& publication : cancelled)
    {
        if (publication.ticket.texture)
            publication.ticket.texture->ReleaseCPUData();
        publication.lease.Reset();
    }
    Pump();
    return result;
}

void ModelTextureStreamingService::PruneCompletedJobs()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::erase_if(m_jobs, [this](const ScheduledDecode& item)
    {
        if (item.cancellationToken->load(std::memory_order_acquire) && item.input->Skip())
        {
            m_stats.reservedDecodedBytes -= item.reservedBytes;
            ++m_stats.cancelledDecodes;
        }
        if (!item.job.IsComplete())
            return false;
        // A skipped callback never posts a decode completion. Keep its slot
        // occupied until Core dequeues it to bound repeated submit/cancel.
        if (item.input->phase.load() == ScheduledInput::Phase::Skipped)
            FinishActive(item.modelId);
        return true;
    });
}

void ModelTextureStreamingService::Stop()
{
    std::vector<ScheduledDecode> jobs;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping && m_jobs.empty())
            return;
        m_stopping = true;
        for (auto& [id, model] : m_liveModels)
        {
            (void)id;
            if (model)
                model->CancelTextureStreaming();
        }
        for (const auto& [id, token] : m_cancellationTokens)
        {
            (void)id;
            if (token)
            {
                token->store(true, std::memory_order_release);
            }
        }
        m_stats.cancelledDecodes += m_pending.size();
        m_pending.clear();
        jobs.swap(m_jobs);
        for (auto& item : jobs)
        {
            if (item.RequestCancellation())
                ++m_stats.cancelledDecodes;
        }
    }
    for (const auto& item : jobs)
    {
        if (item.input->phase.load() != ScheduledInput::Phase::Skipped)
            item.job.Wait();
    }

    std::lock_guard<std::mutex> lock(m_mutex);

    // Jobs are joined before this point, so every admitted active task has
    // either left a completion record or failed before it could publish one.
    // Stop deliberately discards those records instead of calling the
    // owner-thread publication callback; account for that cancellation here
    // rather than silently zeroing activeDecodes below. A completion that was
    // already a real decode failure remains a failure, while a valid but
    // un-published decode is cancelled by this shutdown boundary.
    uint64 cancelledCompletions = 0;
    uint64 failedCompletions = 0;
    for (const DecodeCompletion& completion : m_completions)
    {
        if (completion.cancelled || completion.data.IsValid())
        {
            ++cancelledCompletions;
        }
        else
        {
            ++failedCompletions;
        }
    }
    m_stats.cancelledDecodes += cancelledCompletions;
    m_stats.failedDecodes += failedCompletions;
    m_completions.clear();
    for (const auto& [id, publication] : m_pendingPublications)
    {
        (void)id;
        if (publication.ticket.texture)
            publication.ticket.texture->ReleaseCPUData();
    }
    m_pendingPublications.clear();
    m_liveModels.clear();
    m_activeDecodesByModel.clear();
    m_cancellationTokens.clear();
    m_stats.activeDecodes = 0;
    m_stats.queuedDecodes = 0;
    m_stats.reservedDecodedBytes = 0;
}

ModelTextureStreamingStats ModelTextureStreamingService::GetStats() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    ModelTextureStreamingStats result = m_stats;
    result.queuedDecodes = static_cast<uint32>(m_pending.size());
    result.pendingPublications =
        static_cast<uint32>(m_pendingPublications.size());
    return result;
}
} // namespace RVX::Resource
